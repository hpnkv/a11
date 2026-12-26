# Copyright 2026 The A11 Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Running a compiled Flow program on A11.

The runtime is native (`cpp/a11/flow/runtime.{h,cc}`): a flow becomes one
action, each `call` in it becomes a nested action on the same session, and each
pipe becomes a fiber copying one node into another as values arrive. What lives
here is the way a Python caller *starts* one and reads it back --
[start][a11.flow.runtime.start] for the streaming path,
[invoke][a11.flow.runtime.invoke] for the convenience of collecting the lot at
the end -- and nothing about the language itself.

The engine provides three behaviours required by streaming compositions:

* **Every output is drained.** An output port of a called action that the flow
  does not read is read and discarded anyway, because an unread output stalls
  the action producing it.
* **A `run` step keeps its nodes off the wire.** A step that runs in this
  process is bound to no stream unless it asks for `tee`, so the intermediate
  streams between two steps of a composition are never replicated to the peer
  that dispatched it. A `nodes` block goes further and keeps them out of the
  session's node map entirely. A `call` step, by contrast, is exactly a step put
  on the stream this flow is attached to.
* **Inputs are closed.** A port the flow feeds is closed when its last writer
  finishes, and one it never feeds is closed immediately, so a callee waiting
  for end-of-input is never left waiting on a port the composition was never
  going to write.
"""

from __future__ import annotations

import asyncio
from collections.abc import Callable, Iterable, Mapping
from typing import Any

from a11 import timing
from a11._asyncio import _NativeFuture
from a11._native import flow as _flow
from a11.actions.action import Action
from a11.data import types
from a11.data.serialization import (
    _NEEDS_THREAD,
    SerializationRegistry,
    get_global_serialization_registry,
)
from a11.flow.plan import FlowPlan
from a11.nodes.async_node import AsyncNode
from a11.status import Status, StatusCode

_INFINITE_DURATION = timing.infinite_duration()
_native_next_logical_fragments_fast = AsyncNode._next_logical_fragments_fast
_native_put_chunks_and_finalize = AsyncNode._put_chunks_and_finalize


def _fail(message: str, code: StatusCode = StatusCode.INVALID_ARGUMENT):
    return Status(code=code, message=message).to_exception()


def _header_bytes(value: Any) -> bytes:
    """A header value as the bytes it goes on the wire as.

    Rendered by the language rather than by ``str()``: a header a flow
    *computes* with ``with "x": expr`` is rendered by the runtime the same way,
    and a value that arrived here instead should not read differently for it.
    """
    if isinstance(value, bytes):
        return value
    return _flow.strformat("%s", [value]).encode()


def make_handler(
    flow: FlowPlan,
    dispatch_stream: Any = None,
    *,
    frame_cache_bytes: int = 256 * 1024,
    frame_budget_bytes: int | None = None,
) -> Callable:
    """The action handler that runs ``flow``.

    Registering this makes the composition an action like any other: a peer can
    dispatch it, another flow can call it, and an LLM can be offered it as a
    tool, without any of them knowing it is a composition.

    ``dispatch_stream`` is only for a flow a client runs itself over a session
    it already holds; [invoke][a11.flow.runtime.invoke] passes it, and nothing
    that registers a flow as an action needs it.

    ``frame_cache_bytes=0`` disables frame reuse. ``frame_budget_bytes`` bounds
    reserved frame capacity, including local Flow calls; payloads, fiber stacks,
    and ordinary containers are outside that budget.
    """
    return flow.make_handler(
        dispatch_stream,
        frame_cache_bytes=frame_cache_bytes,
        frame_budget_bytes=frame_budget_bytes,
    )


class Running:
    """A flow that has been started, and the port nodes it is moving values on.

    A flow's ports are [AsyncNode][a11.nodes.async_node.AsyncNode] values like
    any other action's. Read an output node to receive values as the flow
    produces them.
    [invoke][a11.flow.runtime.invoke]'s dict of lists is a convenience on top
    of this for the callers that want the lot at the end (a tool call, a test,
    a script), not the other way round.

    Inputs work the same way round when they are asked for: a port named in
    [start][a11.flow.runtime.start]'s ``open_inputs`` is handed back on
    ``inputs`` for whoever wants to fill it while the flow runs.
    """

    __slots__ = (
        "action",
        "outputs",
        "inputs",
        "flow",
        "_timeout",
        "_output_unary",
    )

    def __init__(
        self,
        flow: FlowPlan,
        action: Action,
        outputs: Mapping[str, AsyncNode],
        timeout: timing.Duration | None,
        inputs: Mapping[str, AsyncNode] | None = None,
        *,
        _output_unary: dict[str, bool] | None = None,
    ) -> None:
        self.flow = flow
        #: The action the flow is running as.
        self.action = action
        #: Every declared output port, by name, live.
        self.outputs = dict(outputs)
        #: Every input port ``open_inputs`` left open, by name, live. Writing
        #: one feeds the flow as it runs; closing one is the caller's job, and a
        #: flow reading a port nobody closes waits for it.
        self.inputs = dict(inputs or {})
        self._timeout = timeout
        self._output_unary = _output_unary

    def __getitem__(self, name: str) -> AsyncNode:
        return self.outputs[name]

    async def wait(self) -> None:
        """Wait for the flow to finish, raising whatever it finished with."""
        await self.action.wait(self._timeout)

    def publish(self, stream: Any, names: Iterable[str] | None = None) -> dict:
        """Mirror the named outputs to ``stream``, and say where they landed.

        Returns the node id of each published port, which is what a peer needs
        to read it: `NodeMap.get(id)` on the other side of the stream is the
        same node. The action is not bound to the stream, preventing local
        action completion from closing the session transport.
        """
        published: dict[str, str] = {}
        for name in self.outputs if names is None else names:
            node = self.outputs[name]
            node.attach_stream(stream)
            published[name] = node.get_id()
        return published

    async def collect(self) -> dict[str, Any]:
        """Wait for the flow, and gather every output port into a dict.

        One value for a `one` port, a list for a `many` one. Reading starts
        before the wait, because an output nobody reads stalls the flow filling
        it -- the same rule that applies to any action's ports.
        """
        output_unary = self._output_unary
        if output_unary is None:
            declared = self.flow.outputs
            output_unary = {name: declared[name].unary for name in declared}
            self._output_unary = output_unary
        if len(self.outputs) == 1 and self.action.is_done():
            await self.wait()
            name, node = next(iter(self.outputs.items()))
            values = await _collect(node)
            return {
                name: (
                    (values[0] if values else None)
                    if output_unary[name]
                    else values
                )
            }
        loop = asyncio.get_running_loop()
        collectors = {
            name: loop.create_task(_collect(node))
            for name, node in self.outputs.items()
        }
        try:
            await self.wait()
        except BaseException:
            for collector in collectors.values():
                collector.cancel()
            raise
        gathered: dict[str, Any] = {}
        for name, collector in collectors.items():
            values = await collector
            gathered[name] = (
                (values[0] if values else None)
                if output_unary[name]
                else values
            )
        return gathered


async def start(
    flow: FlowPlan,
    inputs: Mapping[str, Any] | None = None,
    *,
    registry: Any = None,
    session: Any = None,
    node_map: Any = None,
    stream: Any = None,
    dispatch_stream: Any = None,
    headers: Mapping[str, Any] | None = None,
    timeout: timing.Duration | None = None,
    frame_cache_bytes: int = 256 * 1024,
    frame_budget_bytes: int | None = None,
    action_id: str | None = None,
    open_inputs: Iterable[str] = (),
    publish_to: Any = None,
    **keyword_inputs: Any,
) -> Running:
    """Start ``flow`` and return its live input and output ports.

    Provided inputs are written and closed before this returns. Read outputs
    from ``Running.outputs``, then await
    [Running.wait][a11.flow.runtime.Running.wait] for the final status.

    Ports named by ``open_inputs`` remain available through ``Running.inputs``;
    their writer must close them. Their node ids are ``<action_id>#<port>``, so
    a peer can stream chunks with their original media types into the flow.

    ``publish_to`` attaches an output stream before execution, ensuring it sees
    values produced immediately after startup. Use ``action_id`` when peers
    need deterministic port node ids.

    ``frame_cache_bytes`` caps cached frames per runner; zero disables reuse.
    ``frame_budget_bytes`` bounds frame capacity across local Flow calls,
    excluding payloads, fiber stacks, and ordinary containers.

    See [invoke][a11.flow.runtime.invoke] for ``stream`` against
    ``dispatch_stream``.
    """
    inputs = {**(inputs or {}), **keyword_inputs}
    schema = flow.schema
    action = Action(
        schema,
        handler=make_handler(
            flow,
            dispatch_stream=dispatch_stream,
            frame_cache_bytes=frame_cache_bytes,
            frame_budget_bytes=frame_budget_bytes,
        ),
        registry=registry,
        session=session,
        node_map=node_map,
        stream=stream,
    )
    if action_id is not None:
        action.set_id(action_id)
    for name, value in (headers or {}).items():
        action.set_header(name, _header_bytes(value))

    declared_inputs = schema.inputs
    declared_outputs = schema.outputs
    left_open = frozenset(open_inputs)
    for name in (*inputs, *sorted(left_open)):
        if name not in declared_inputs:
            known = ", ".join(sorted(declared_inputs)) or "none"
            raise _fail(
                f"{flow.name} has no input port {name!r} (declared: {known})."
            )
    both = sorted(left_open.intersection(inputs))
    if both:
        raise _fail(
            f"{flow.name}'s input port {both[0]!r} was given a value and left"
            " open. A port is filled one way or the other: with a value here,"
            " or by whoever holds the node."
        )

    # Create outputs before execution so later readers see the full stream.
    outputs: dict[str, AsyncNode] = {}
    output_unary: dict[str, bool] = {}
    for name in declared_outputs:
        outputs[name] = action.get_output(name, bind_stream=False)
        output_unary[name] = declared_outputs[name].unary
    # Create open inputs before execution so early writes are retained.
    opened = {
        name: action.get_input(name, bind_stream=False)
        for name in sorted(left_open)
    }
    running = Running(
        flow,
        action,
        outputs,
        timeout,
        inputs=opened,
        _output_unary=output_unary,
    )
    if publish_to is not None:
        # Attach before execution so the stream receives every output.
        running.publish(publish_to)

    action.run()
    for name, value in inputs.items():
        node = action.get_input(name, bind_stream=False)
        items = value if isinstance(value, (list, tuple)) else (value,)
        if (
            len(items) == 1
            and items[0] is not None
            and not isinstance(items[0], (types.NodeFragment, types.NodeRef))
        ):
            await node.finalize(items[0], wait=True)
            continue
        if len(items) > 1:
            registry = node.__dict__.get("_serialization_registry")
            if registry is None:
                registry = get_global_serialization_registry()
            if type(registry) is SerializationRegistry:
                chunks: list[types.Chunk] = []
                fast_ok = True
                for one in items:
                    otype = type(one)
                    if otype is types.Chunk:
                        chunks.append(one)
                    elif otype is types.NodeFragment or otype is types.NodeRef:
                        fast_ok = False
                        break
                    else:
                        encoded = registry._to_local_chunk_fast(one, "")
                        if encoded is _NEEDS_THREAD:
                            fast_ok = False
                            break
                        chunks.append(encoded)
                if fast_ok:
                    res = _native_put_chunks_and_finalize(node, chunks)
                    if type(res) is not tuple:
                        await res
                        continue
                    pending_idx, pending_fut = res
                    await pending_fut
                    confirmations = [
                        await node.put_chunk(c)
                        for c in chunks[pending_idx + 1 :]
                    ]
                    for confirmation in confirmations:
                        await confirmation
                    await node.finalize()
                    continue
        confirmations = [await node.put(one) for one in items]
        for confirmation in confirmations:
            await confirmation
        await node.finalize()
    for name in declared_inputs:
        if name not in inputs and name not in left_open:
            node = action.get_input(name, bind_stream=False)
            await node.finalize()
    return running


async def invoke(
    flow: FlowPlan,
    inputs: Mapping[str, Any] | None = None,
    *,
    registry: Any = None,
    session: Any = None,
    node_map: Any = None,
    stream: Any = None,
    dispatch_stream: Any = None,
    headers: Mapping[str, Any] | None = None,
    timeout: timing.Duration | None = None,
    frame_cache_bytes: int = 256 * 1024,
    frame_budget_bytes: int | None = None,
    **keyword_inputs: Any,
) -> dict[str, Any]:
    """Run ``flow`` and return its output values keyed by port name.

    A `one` port returns one value; a `many` port returns a list. Inputs may
    be keyword arguments or a mapping for names that collide with options.
    ``registry``, ``session`` and ``node_map`` place the flow in an existing
    runtime. Use [start][a11.flow.runtime.start] to read live output nodes.

    ``frame_cache_bytes`` and ``frame_budget_bytes`` configure frame storage as
    described by [start][a11.flow.runtime.start].

    Use one stream argument: ``stream`` mirrors the flow's own ports to a peer
    for server dispatch; ``dispatch_stream`` sends only the flow's peer calls
    while keeping its ports local. A client with its own session uses
    ``dispatch_stream`` so completing the flow leaves the session stream open.
    """
    running = await start(
        flow,
        inputs,
        registry=registry,
        session=session,
        node_map=node_map,
        stream=stream,
        dispatch_stream=dispatch_stream,
        headers=headers,
        timeout=timeout,
        frame_cache_bytes=frame_cache_bytes,
        frame_budget_bytes=frame_budget_bytes,
        **keyword_inputs,
    )
    return await running.collect()


async def _collect(node: AsyncNode) -> list[Any]:
    # Drain directly in batches of 64 without an async-generator frame per item.
    state = node.__dict__
    registry = state.get("_serialization_registry")
    if registry is None:
        registry = get_global_serialization_registry()
    patterns = state.get("_expected_mimetype_patterns", "")
    expected_type = state.get("_expected_obj_type")
    is_std_registry = type(registry) is SerializationRegistry
    gathered: list[Any] = []
    append = gathered.append
    while True:
        if expected_type is types.NodeFragment:
            batch = await node.next_fragments(64)
        else:
            batch = _native_next_logical_fragments_fast(
                node, 64, _INFINITE_DURATION
            )
            if type(batch) is _NativeFuture:
                batch = await batch
        for fragment in batch:
            if fragment is None:
                return gathered
            if expected_type is types.NodeFragment:
                append(fragment)
                continue
            chunk = fragment.get_chunk()
            if chunk.is_null():
                if not fragment.continued:
                    return gathered
                continue
            if expected_type is types.Chunk:
                append(chunk)
            elif is_std_registry:
                fast = registry._from_chunk_fast(
                    chunk, patterns, expected_type
                )
                if fast is _NEEDS_THREAD:
                    append(
                        await registry.from_chunk_async(
                            chunk, patterns, expected_type
                        )
                    )
                else:
                    append(fast)
            else:
                append(
                    await registry.from_chunk_async(
                        chunk, patterns, expected_type
                    )
                )


__all__ = ["Running", "invoke", "make_handler", "start"]
