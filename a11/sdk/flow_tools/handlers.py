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

"""Run the Flow actions against a caller's registry and runtime.

Handlers compile submitted source and, for ``flow_run``, execute it as a
nested action. Before execution, they check every call against the caller's
``x-a11-allowed-llm-actions`` header and reject calls to the Flow tools. A
missing allow-list header places no restriction at this layer.

Handlers write narration to :meth:`a11.actions.action.Action.log`. The LLM
tool runner reads it separately from action outputs.
"""

from __future__ import annotations

from typing import Any

from absl import logging

import a11
from a11.actions import describe
from a11.flow import loads as compile_flows
from a11.flow.diagnostics import FlowSyntaxError
from a11.flow.plan import Program
from a11.flow.runtime import invoke as invoke_flow
from a11.flow.runtime import start as start_flow
from a11.sdk.flow_tools.schemas import FLOW_TOOL_NAMES
from a11.sdk.llm import (
    action_name_matches_allowed,
    get_allowed_llm_action_patterns,
)
from a11.status import Status, StatusCode, StatusException

#: What the submitted source is called in an error message.
SOURCE_NAME = "flow"

#: How many characters of a flow a run log quotes.
_SOURCE_LOG_LIMIT = 2000


def _fenced(source: str) -> str:
    """A flow, fenced for the run log and cut if it is very long."""
    text = source.strip()
    if len(text) > _SOURCE_LOG_LIMIT:
        text = text[:_SOURCE_LOG_LIMIT] + "\n..."
    return f"```\n{text}\n```"


def _compile(source: str) -> Program:
    """Compile submitted source, reporting a syntax error as a status.

    A [FlowSyntaxError][a11.flow.diagnostics.FlowSyntaxError] already carries
    the line and column and converts to the ``INVALID_ARGUMENT`` a caller should
    receive, which is exactly what a model needs to fix its own flow.
    """
    try:
        return compile_flows(source, SOURCE_NAME)
    except FlowSyntaxError as error:
        raise error.to_status().to_exception() from error


def verify_calls(program: Program, patterns: list[str]) -> None:
    """Check every call in ``program`` against what the caller may call.

    Raises:
        StatusException: ``PERMISSION_DENIED``, naming the first action the
            caller is not allowed to reach, before any of them is dispatched.
    """
    for name in program.external_actions():
        if name in FLOW_TOOL_NAMES:
            raise Status(
                code=StatusCode.PERMISSION_DENIED,
                message=(
                    f"A flow may not call {name!r}. Write what it would have"
                    " run as part of this flow instead."
                ),
            ).to_exception()
        if patterns and not action_name_matches_allowed(name, patterns):
            raise Status(
                code=StatusCode.PERMISSION_DENIED,
                message=(
                    f"This flow calls {name!r}, which is not an action you are"
                    " allowed to call. Call flow_actions for the ones you may"
                    " compose."
                ),
            ).to_exception()


def describe_composable_actions(
    registry: Any,
    patterns: list[str],
    *,
    names: list[str] | None = None,
    summary: bool = False,
    query: str = "",
) -> list[dict[str, Any]]:
    """The actions a flow may name, each with its ports and its verb.

    Projects [written schemas][a11.actions.describe] into Flow's action and
    stream terms, including output port names. ``runnable`` selects `run` for
    local handlers and `call` for peer schemas. Autofilled inputs and action
    logs are excluded. ``names`` selects exact permitted action names.
    """
    document = describe.registry_to_json(
        registry, {"names": list(patterns)} if patterns else None
    )
    described: list[dict[str, Any]] = []
    selected = None if names is None else set(names)
    for entry in describe.schemas_in_document(document):
        name = entry.get("name", "")
        # Exclude Flow tools to prevent recursive composition through
        # `flow_run`.
        if name in FLOW_TOOL_NAMES or (selected is not None and name not in selected):
            continue
        description = entry.get("description", "")
        if query and query.casefold() not in (name + " " + description).casefold():
            continue
        if summary:
            described.append(
                {
                    "action": name,
                    "description": description[:160],
                    "runnable": entry.get("runnable", False),
                }
            )
            continue
        described.append(
            {
                "action": name,
                "description": entry.get("description", ""),
                "runnable": entry.get("runnable", False),
                "inputs": [_describe_port(port) for port in entry.get("inputs", ())],
                "outputs": [_describe_port(port) for port in entry.get("outputs", ())],
            }
        )
    return described


def _describe_port(port: dict[str, Any]) -> dict[str, Any]:
    """One described port, in the terms a flow declares one in."""
    described: dict[str, Any] = {
        "port": port.get("name", ""),
        "type": port.get("type", ""),
    }
    if not port.get("unary", False):
        described["stream"] = True
    if port.get("required"):
        described["required"] = True
    if port.get("description"):
        described["description"] = port["description"]
    if "json_schema" in port:
        described["json_schema"] = port["json_schema"]
    return described


async def flow_actions(action: a11.Action) -> None:
    """Report the actions this caller may compose, and their ports."""
    names = await action["names"].consume(list, allow_none=True)
    summary = await action["summary"].consume(bool, allow_none=True) or False
    query = await action["query"].consume(str, allow_none=True) or ""
    if len(query) > 256:
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="Discovery query exceeds 256 characters.",
        ).to_exception()
    if names is not None and (
        len(names) > 12
        or any(not isinstance(name, str) for name in names)
        or len(set(names)) != len(names)
    ):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="names must contain at most 12 unique action-name strings.",
        ).to_exception()
    described = describe_composable_actions(
        action.get_registry(),
        get_allowed_llm_action_patterns(action),
        names=names,
        summary=summary,
        query=query,
    )
    if names is not None:
        missing = set(names) - {entry["action"] for entry in described}
        if missing:
            raise Status(
                code=StatusCode.NOT_FOUND,
                message="Actions unavailable for composition: "
                + ", ".join(sorted(missing)),
            ).to_exception()
    await action["actions"].finalize(described)
    names = ", ".join(one["action"] for one in described) or "none"
    await action.log(
        f"Listed {len(described)} action(s) a flow may call.\n\n{names}",
    )


async def flow_check(action: a11.Action) -> None:
    """Compile a flow and describe it, without dispatching anything."""
    deadline = a11.get_deadline(action)
    source = await _required_source(action, deadline)
    program = _compile(source)
    verify_calls(program, get_allowed_llm_action_patterns(action))
    described = program.describe()
    await action["plan"].finalize(described)
    flows = ", ".join(one["flow"] for one in described["flows"])
    await action.log(
        f"Compiled {len(described['flows'])} flow(s): {flows}."
        f"\n\n{_fenced(source)}",
    )


#: What these handlers name the action they run the composition as, relative to
#: their own id. Public because it is half of the contract in
#: [flow_output_node_id][a11.sdk.flow_tools.handlers.flow_output_node_id] and
#: [flow_input_node_id][a11.sdk.flow_tools.handlers.flow_input_node_id].
FLOW_ACTION_SUFFIX = "-flow"


def flow_output_node_id(call_id: str, port: str) -> str:
    """Where a flow's output port lands, for the caller that dispatched it.

    `flow_run` mirrors live outputs onto the caller's stream. Both ends derive
    the node ID from the call ID and port name:

    ```python
    call = a11.Action(FLOW_RUN_SCHEMA)...
    await call.call()
    replies = session.node_map.get(flow_output_node_id(call.get_id(), "reply"))
    async for token in replies:      # arrives as the model writes it
        ...
    ```

    The collected `result` arrives when the Flow completes.
    """
    return a11.Action.make_node_id(call_id + FLOW_ACTION_SUFFIX, port)


def flow_input_node_id(call_id: str, port: str) -> str:
    """Where a caller writes an input port it named on ``input_streams``.

    The input and output helpers derive the same ID for a port name. A Flow
    cannot declare input and output ports with the same name. Find the input
    in the session's node map and write values while the Flow runs:

    ```python
    call = a11.Action(FLOW_RUN_SCHEMA)...
    await call.call()
    await call["input_streams"].finalize(["words"])  # this port is mine
    words = session.node_map.get(flow_input_node_id(call.get_id(), "words"))
    words.attach_stream(stream)
    await (await words.put("one"))  # the flow reads it now, not later
    await words.finalize()          # and this is what ends the port
    ```

    A `stream` port accepts multiple values; a unary port accepts one. The
    caller must close every input it owns. Reads of open, empty ports wait
    until a value, close, or the call deadline arrives.
    """
    return a11.Action.make_node_id(call_id + FLOW_ACTION_SUFFIX, port)


async def flow_run(action: a11.Action) -> None:
    """Compile a flow, check what it calls, run it, and return its outputs.

    A port is filled one of two ways, and which one is the caller's to choose. A
    value in ``inputs`` is written and the port closed, which is all a model can
    express. A port named on ``input_streams`` is left open for the caller to
    write as a node while the flow runs -- which is how a value reaches a flow
    that has already started, and how a port carrying a real type is fed at all.
    Neither way looks at how many values the port carries.
    """
    deadline = a11.get_deadline(action)

    def remaining() -> a11.Duration:
        # Bounds each input read the way the shell tools do, so a caller that
        # neither supplies nor closes an optional input cannot hang the handler.
        return max(deadline - a11.now(), a11.zero_duration())

    source = await _required_source(action, deadline)
    inputs = await action["inputs"].consume(dict, timeout=remaining(), allow_none=True)
    open_inputs = _open_input_ports(
        await action["input_streams"].consume(
            list, timeout=remaining(), allow_none=True
        )
    )
    wanted = await action["flow"].consume(str, timeout=remaining(), allow_none=True)

    program = _compile(source)
    verify_calls(program, get_allowed_llm_action_patterns(action))
    plan = _chosen_flow(program, wanted)

    running = await start_flow(
        plan,
        inputs or {},
        registry=action.get_registry(),
        session=action.get_session(),
        # The map this call already uses, which is the session's. Saying so is
        # what lets a caller reach the flow's ports by id -- to read an output
        # as it fills, or to write an input while the flow runs. What keeps a
        # composition's *intermediate* values off the wire is not the map: it is
        # that the flow's action holds no stream and its `run` steps bind none,
        # so nothing between two steps is ever mirrored.
        node_map=action.get_node_map(),
        # `call` dispatches to the peer on the incoming stream and receives its
        # reply fragments there. `run` remains local.
        dispatch_stream=action.get_stream(),
        timeout=remaining(),
        # Use the node IDs exposed by `flow_output_node_id` and
        # `flow_input_node_id`; no separate announcement is required.
        action_id=action.get_id() + FLOW_ACTION_SUFFIX,
        # The caller's headers are the composition's: a flow declaring `header
        # "x-a11-llm-model" as model` is reading what was sent with this call,
        # and its steps forward them on with `with`. Submitted flows receive
        # values such as the model selection through these headers.
        headers=dict(action.headers),
        # Left for the caller to fill and to close. Which of them carry one
        # value and which carry many is the flow's business, not this
        # contract's: a port is a port.
        open_inputs=open_inputs,
        # A flow's outputs are nodes, so mirror them to the caller rather than
        # making it wait for the whole composition: a model's answer should
        # arrive as it is written. Attached here, before the flow starts,
        # because attaching a stream does not replay what a writer has already
        # flushed -- a value produced in between would reach `result` and
        # nothing else. `result` is the same values, collected, for callers that
        # only want the lot.
        publish_to=action.get_stream(),
    )

    outputs = await running.collect()
    await action["result"].finalize(outputs)
    ports = ", ".join(sorted(outputs)) or "no outputs"
    filled = ", ".join(sorted(running.inputs))
    fed = f" The caller filled {filled}." if filled else ""
    await action.log(
        f"Ran the flow `{plan.name}` ({ports}).{fed}\n\n{_fenced(source)}",
    )


async def _required_source(action: a11.Action, deadline: a11.Time) -> str:
    """The ``source`` input, which every one of these needs."""
    source = await action["source"].consume(
        str,
        timeout=max(deadline - a11.now(), a11.zero_duration()),
        allow_none=True,
    )
    if not source or not source.strip():
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="The 'source' input is required: pass the flow's text.",
        ).to_exception()
    return source


def _open_input_ports(named: list | None) -> tuple[str, ...]:
    """Validate the names of caller-owned input ports.

    [start][a11.flow.runtime.start] checks declarations and supplied values.
    """
    if not named:
        return ()
    for value in named:
        if not isinstance(value, str) or not value.strip():
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message=(
                    "'input_streams' is a list of the flow's input port names;"
                    f" got {value!r}."
                ),
            ).to_exception()
    ports = tuple(name.strip() for name in named)
    if len(set(ports)) != len(ports):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="'input_streams' names the same port twice.",
        ).to_exception()
    return ports


def _chosen_flow(program: Program, wanted: str | None):
    """The flow to run: the one asked for, or the first one declared."""
    if not wanted:
        return program.main
    try:
        return program[wanted]
    except KeyError as error:
        raise Status(
            code=StatusCode.NOT_FOUND, message=str(error.args[0])
        ).to_exception() from error


__all__ = [
    "SOURCE_NAME",
    "describe_composable_actions",
    "flow_actions",
    "flow_check",
    "flow_run",
    "verify_calls",
]
