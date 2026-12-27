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

"""The Python-facing async protocol for the native `AsyncNode`.

An `AsyncNode` is A11's unit of streaming state: a single, ordered
sequence of chunks that one side *writes* and another side *reads*, backed by a
[ChunkStore][a11.stores.chunk_store.ChunkStore] and optionally mirrored across a
[WireStream][a11.net.wire_stream.WireStream] to a remote peer. Nodes are how the
inputs and outputs of an [Action][a11.actions.action.Action] carry data, and how
an agent streams partial results (tokens, audio frames, tool calls) to its
caller before the work is finished.

The class exported here is the native ``a11._native.AsyncNode``; this module
attaches its Python protocol -- awaiting produced values, ``async for`` over the
stream, serializing arbitrary Python objects on the way in and deserializing
them on the way out -- via
[attach_protocol][a11._native_protocol.attach_protocol]. The
methods below run bound to native instances; the ``_AsyncNodeProtocol`` class is
only a readable description of them.
"""

from __future__ import annotations

import asyncio
import contextlib
import inspect
import json
from collections.abc import AsyncIterator, Iterator, Sequence
from typing import Any, TypeVar, cast

from a11 import _native, timing
from a11._asyncio import _NativeFuture, _flush_node_before_awaiting
from a11._native_protocol import attach_protocol
from a11.data import types
from a11.data.serialization import (
    BYTES_MIMETYPE,
    JSON_MIMETYPE,
    TEXT_MIMETYPE,
    _NEEDS_THREAD,
    _PLAIN_JSON_TYPES,
    SerializationRegistry,
    get_global_serialization_registry,
)
from a11.status import Status, StatusCode
from a11.stores.chunk_store import (
    ChunkStore,
    ChunkStoreFactory,
    native_chunk_store,
)
from a11.stores.chunk_store_reader import (
    ChunkStoreReader,
    ChunkStoreReaderOptions,
)
from a11.stores.chunk_store_writer import (
    ChunkStoreWriter,
    ChunkStoreWriterOptions,
)
from a11.stores.local_chunk_store import LocalChunkStore


def _mark_coroutine_function(fn: Any) -> Any:
    marker = getattr(inspect, "markcoroutinefunction", None)
    if marker is not None:
        return marker(fn)
    co_marker = getattr(getattr(asyncio, "coroutines", None), "_is_coroutine", None)
    if co_marker is not None:
        fn._is_coroutine = co_marker
    return fn

T = TypeVar("T")

from a11._native import AsyncNode
from a11._native import NodeMap

# Native descriptors captured before ``attach_protocol`` overwrites them. C++
# always calls the native implementation directly; these handles let the Python
# conveniences reach it too, without maintaining duplicate stream state.
_native_node_init = AsyncNode.__init__
_native_node_reader = AsyncNode.reader
_native_node_writer = AsyncNode.writer
_native_reader_options = AsyncNode.__dict__["reader_options"]
_native_writer_options = AsyncNode.__dict__["writer_options"]
_native_reset_reader = AsyncNode.reset_reader
_native_reader_is_ordered = AsyncNode._reader_is_ordered
_native_node_enqueue_chunk = AsyncNode._enqueue_chunk
_native_put_chunk_coro = AsyncNode._put_chunk_coro
_native_finalize = AsyncNode.finalize
_native_finalize_fast = AsyncNode._finalize_fast
_native_finalize_coro = AsyncNode._finalize_coro
_native_put_reference = AsyncNode.put_reference
_native_finalize_reference = AsyncNode.finalize_reference
_native_next_logical_fragment = AsyncNode.next_logical_fragment
_native_next_logical_fragment_fast = AsyncNode._next_logical_fragment_fast
_native_next_logical_decode_fast = AsyncNode._next_logical_decode_fast
_native_next_logical_fragments = AsyncNode.next_logical_fragments
_native_next_logical_fragments_fast = AsyncNode._next_logical_fragments_fast
_native_next_fragment = AsyncNode.next_fragment
_native_next_fragment_fast = AsyncNode._next_fragment_fast
_native_next_fragment_coro = AsyncNode._next_fragment_coro
_native_next_fragments_coro = AsyncNode._next_fragments_coro
_native_next_chunk = AsyncNode.next_chunk
_native_next_chunk_fast = AsyncNode._next_chunk_fast
_native_next_chunk_coro = AsyncNode._next_chunk_coro
_native_consume_logical_fast = AsyncNode._consume_logical_fast
_native_logical_saw_final = AsyncNode.logical_saw_final
_native_close = AsyncNode.close
_native_close_fast = AsyncNode._close_fast
_native_close_coro = AsyncNode._close_coro
_fast_coro_value = _native._fast_coro_value
_fast_coro_stop_async_iter = _native._fast_coro_stop_async_iter
_create_local_async_node = _native._create_local_async_node
_INFINITE_DURATION = timing.infinite_duration()
_FAST_JSON_LOADS = json.loads
_DECODE_FALLBACK = object()


def _decode_plain_bytes(
    mime: str, raw: bytes, obj_type: type | None
) -> Any:
    if mime == TEXT_MIMETYPE:
        if obj_type is None or obj_type is str:
            try:
                return raw.decode("utf-8")
            except UnicodeDecodeError:
                return _DECODE_FALLBACK
        return _DECODE_FALLBACK
    if mime == JSON_MIMETYPE:
        if obj_type is None:
            try:
                return _FAST_JSON_LOADS(raw)
            except (UnicodeDecodeError, json.JSONDecodeError, TypeError):
                return _DECODE_FALLBACK
        if obj_type in _PLAIN_JSON_TYPES or obj_type is str:
            try:
                decoded = _FAST_JSON_LOADS(raw)
            except (UnicodeDecodeError, json.JSONDecodeError, TypeError):
                return _DECODE_FALLBACK
            if type(decoded) is obj_type:
                return decoded
        return _DECODE_FALLBACK
    if mime == BYTES_MIMETYPE:
        if obj_type is None or obj_type is bytes:
            return raw
    return _DECODE_FALLBACK


async def _invalid_timeout_coro() -> Any:
    raise Status(
        code=StatusCode.INVALID_ARGUMENT,
        message="timeout must be a timing.Duration or None.",
    ).to_exception()


async def _raise_coro(exc: BaseException) -> Any:
    raise exc


async def _put_slow(
    node: AsyncNode,
    value: Any,
    seq: int | None,
    final: bool,
    mimetype: str,
) -> asyncio.Future[int]:
    if isinstance(value, types.NodeFragment):
        if seq is not None or final or mimetype:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message=(
                    "seq, final, and mimetype are carried by a "
                    "NodeFragment and cannot be supplied separately."
                ),
            ).to_exception()
        return await node.put_fragment(value)
    if isinstance(value, types.Chunk):
        if mimetype:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="mimetype cannot be supplied with a raw Chunk.",
            ).to_exception()
        return await node.put_chunk(value, seq=seq, final=final)
    if isinstance(value, types.NodeRef):
        if mimetype:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="mimetype cannot be supplied with a NodeRef.",
            ).to_exception()
        return cast(
            asyncio.Future[int],
            _native_put_reference(node, value, seq, final),
        )

    registry = _get_serialization_registry(node)
    chunk = await registry.to_local_chunk_async(value, mimetype)
    confirmation, admission = _native_node_enqueue_chunk(
        node, chunk, seq, final
    )
    _flush_node_before_awaiting(confirmation, node)
    if admission is not None:
        try:
            await admission
        except BaseException:
            confirmation.cancel()
            raise
    return cast(asyncio.Future[int], confirmation)


async def _finalize_slow(
    node: AsyncNode,
    value: Any,
    seq: int | None,
    mimetype: str,
    wait: bool,
    close: bool,
) -> None:
    chunk: types.Chunk | None
    if value is None:
        chunk = None
        if mimetype:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="mimetype cannot be supplied without a value.",
            ).to_exception()
    elif isinstance(value, types.NodeFragment):
        if seq is not None or mimetype:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message=(
                    "seq and mimetype are carried by a NodeFragment and "
                    "cannot be supplied separately."
                ),
            ).to_exception()
        if isinstance(value.data, types.NodeRef):
            await _native_finalize_reference(
                node, value.data, seq=value.seq, wait=wait, close=close
            )
            return
        chunk = value.data
        seq = value.seq
    elif isinstance(value, types.Chunk):
        if mimetype:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="mimetype cannot be supplied with a raw Chunk.",
            ).to_exception()
        chunk = value
    elif isinstance(value, types.NodeRef):
        if mimetype:
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="mimetype cannot be supplied with a NodeRef.",
            ).to_exception()
        await _native_finalize_reference(
            node, value, seq=seq, wait=wait, close=close
        )
        return
    else:
        registry = _get_serialization_registry(node)
        chunk = await registry.to_local_chunk_async(value, mimetype)
    pending = _native_finalize_fast(
        node, chunk, seq=seq, wait=wait, close=close
    )
    if pending is not None:
        await pending


async def _next_object_deserialize_slow(
    node: AsyncNode,
    fragment: types.NodeFragment,
    obj_type: type[T] | None,
    mimetype_patterns: str | Sequence[str],
) -> T | Any | None:
    mimetype_patterns, obj_type = _resolve_expected_types(
        node, mimetype_patterns, obj_type
    )
    return await _deserialize_fragment(
        node, fragment, mimetype_patterns, obj_type
    )


async def _next_object_pending(
    node: AsyncNode,
    pending: asyncio.Future[Any],
    obj_type: type[T] | None,
    converted: timing.Duration,
    started: timing.Time | None,
    mimetype_patterns: str | Sequence[str],
) -> T | Any | None:
    fragment = await pending
    while fragment is not None:
        if not fragment.get_chunk().is_null():
            break
        if not fragment.continued:
            return None
        fragment = await _next_value_fragment(node, converted, started)
    if fragment is None:
        return None
    mimetype_patterns, obj_type = _resolve_expected_types(
        node, mimetype_patterns, obj_type
    )
    return await _deserialize_fragment(
        node, fragment, mimetype_patterns, obj_type
    )


async def _next_object_slow(
    node: AsyncNode,
    obj_type: type[T] | None = None,
    timeout: timing.Duration | None = None,
    mimetype_patterns: str | Sequence[str] = "",
) -> T | Any | None:
    converted = _read_timeout(timeout)
    started = None if converted.is_infinite() else timing.now()
    fragment = await _next_value_fragment(node, converted, started)
    if fragment is None:
        return None
    mimetype_patterns, obj_type = _resolve_expected_types(
        node, mimetype_patterns, obj_type
    )
    return await _deserialize_fragment(
        node, fragment, mimetype_patterns, obj_type
    )


async def _consume_slow(
    node: AsyncNode,
    obj_type: type[T] | None = None,
    timeout: timing.Duration | None = None,
    mimetype_patterns: str | Sequence[str] = "",
    allow_none: bool = False,
) -> T | Any | None:
    mimetype_patterns, obj_type = _resolve_expected_types(
        node, mimetype_patterns, obj_type
    )
    fragment = (
        await node.consume_fragment(timeout, allow_none=allow_none)
        if obj_type is types.NodeFragment
        else await _consume_logical_fragment(node, timeout, allow_none)
    )
    if fragment is None:
        return None
    if obj_type is types.NodeFragment:
        return fragment
    if obj_type is types.Chunk:
        return fragment.get_chunk()
    return await _deserialize_fragment(
        node, fragment, mimetype_patterns, obj_type
    )


async def _anext_deserialize_slow(
    node: AsyncNode, fragment: types.NodeFragment
) -> Any:
    _ensure_python_state(node)
    state = node.__dict__
    return await _deserialize_fragment(
        node,
        fragment,
        state["_expected_mimetype_patterns"],
        state["_expected_obj_type"],
    )


async def _anext_pending(
    node: AsyncNode, pending: asyncio.Future[Any]
) -> Any:
    fragment = await pending
    while fragment is not None:
        if not fragment.get_chunk().is_null():
            break
        if not fragment.continued:
            raise StopAsyncIteration
        fragment = await _next_value_fragment(
            node, _INFINITE_DURATION, None
        )
    if fragment is None:
        raise StopAsyncIteration
    _ensure_python_state(node)
    state = node.__dict__
    return await _deserialize_fragment(
        node,
        fragment,
        state["_expected_mimetype_patterns"],
        state["_expected_obj_type"],
    )


async def _anext_slow(
    node: AsyncNode, timeout: timing.Duration | None = None
) -> Any:
    converted = _read_timeout(timeout)
    started = None if converted.is_infinite() else timing.now()
    fragment = await _next_value_fragment(node, converted, started)
    if fragment is None:
        raise StopAsyncIteration
    _ensure_python_state(node)
    state = node.__dict__
    return await _deserialize_fragment(
        node,
        fragment,
        state["_expected_mimetype_patterns"],
        state["_expected_obj_type"],
    )


async def _put_chunk_slow(
    node: AsyncNode,
    chunk: types.Chunk,
    seq: int | None,
    final: bool,
) -> asyncio.Future[int]:
    confirmation, admission = _native_node_enqueue_chunk(
        node, chunk, seq, final
    )
    _flush_node_before_awaiting(confirmation, node)
    if admission is not None:
        try:
            await admission
        except BaseException:
            confirmation.cancel()
            raise
    return cast(asyncio.Future[int], confirmation)


async def _await_admission_and_return(
    confirmation: asyncio.Future[int], admission: asyncio.Future[None]
) -> asyncio.Future[int]:
    try:
        await admission
    except BaseException:
        confirmation.cancel()
        raise
    return confirmation


async def _finish_consume_async(
    node: AsyncNode,
    converted: timing.Duration,
    started: timing.Time | None,
    allow_none: bool,
    first_fragment: types.NodeFragment | None,
    pending_future: asyncio.Future[Any],
    mimetype_patterns: str | Sequence[str],
    obj_type: type[T] | None,
) -> T | Any | None:
    if first_fragment is None:
        frag = await pending_future
        while frag is not None:
            if not frag.get_chunk().is_null():
                break
            if not frag.continued:
                frag = None
                break
            frag = await _next_value_fragment(node, converted, started)
        if frag is None:
            if allow_none:
                return None
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message="AsyncNode is empty at the current reader offset.",
            ).to_exception()
        first_fragment = frag
        second = await _next_value_fragment(node, converted, started)
    else:
        second = await pending_future
        while second is not None:
            if not second.get_chunk().is_null():
                break
            if not second.continued:
                second = None
                break
            second = await _next_value_fragment(node, converted, started)

    if second is not None:
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="A consumed node contains more than one logical value.",
        ).to_exception()
    if not _native_logical_saw_final(node):
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="A consumed node requires a final fragment.",
        ).to_exception()
    if obj_type is types.Chunk:
        return first_fragment.get_chunk()
    return await _deserialize_fragment(
        node, first_fragment, mimetype_patterns, obj_type
    )


class _ChunkAsyncIterator:
    """Zero-generator-frame async iterator for `AsyncNode.iter_chunks()`."""

    __slots__ = ("_node", "_timeout")

    def __init__(self, node: AsyncNode, timeout: timing.Duration) -> None:
        self._node = node
        self._timeout = timeout

    def __aiter__(self) -> _ChunkAsyncIterator:
        return self

    def __anext__(self):
        chunk = _native_next_chunk_fast(self._node, self._timeout)
        if type(chunk) is _NativeFuture:
            return self._await_pending(chunk)
        if chunk is None:
            return _fast_coro_stop_async_iter()
        return _fast_coro_value(chunk)

    async def _await_pending(self, pending: asyncio.Future[Any]):
        chunk = await pending
        if chunk is None:
            raise StopAsyncIteration
        return chunk


# --- Internal helpers (not part of the public class; never attached) ---------


def _reader_options(
    options: ChunkStoreReaderOptions | dict[str, Any] | None,
) -> ChunkStoreReaderOptions:
    if options is None:
        return ChunkStoreReaderOptions()
    if isinstance(options, ChunkStoreReaderOptions):
        return options.model_copy(deep=True)
    return ChunkStoreReaderOptions.model_validate(options)


def _writer_options(
    options: ChunkStoreWriterOptions | dict[str, Any] | None,
) -> ChunkStoreWriterOptions:
    if options is None:
        return ChunkStoreWriterOptions()
    if isinstance(options, ChunkStoreWriterOptions):
        return options.model_copy(deep=True)
    return ChunkStoreWriterOptions.model_validate(options)


def _read_timeout(timeout: timing.Duration | None) -> timing.Duration:
    if timeout is None:
        return _INFINITE_DURATION
    if not isinstance(timeout, timing.Duration):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="timeout must be a timing.Duration or None.",
        ).to_exception()
    return timeout


async def _next_value_fragment(
    node: AsyncNode,
    converted_timeout: timing.Duration,
    started_at: timing.Time | None,
    *,
    raw: bool = False,
) -> types.NodeFragment | None:
    """The next fragment carrying a value, or ``None`` once the node ends.

    A null chunk is a marker, not a value: a final one says the node is
    finished, and a non-final one says nothing at all. Neither is something a
    reader asked for, so both are skipped here rather than surfaced as a value
    or rejected — which is what lets a node be closed with nothing in it.
    """
    infinite = started_at is None
    while True:
        remaining = (
            converted_timeout
            if infinite
            else _remaining_timeout(converted_timeout, started_at)
        )
        fragment = (
            _native_next_fragment_fast(node, remaining)
            if raw
            else _native_next_logical_fragment_fast(node, remaining)
        )
        if type(fragment) is _NativeFuture:
            fragment = await fragment
        if fragment is None:
            return None
        if raw and isinstance(fragment.data, types.NodeRef):
            return fragment
        if not fragment.get_chunk().is_null():
            return fragment
        if not fragment.continued:
            return None


async def _consume_logical_fragment(
    node: AsyncNode,
    timeout: timing.Duration | None,
    allow_none: bool,
) -> types.NodeFragment | None:
    if not _reader_is_ordered(node):
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="consume() requires an ordered reader.",
        ).to_exception()
    converted = _read_timeout(timeout)
    started = None if converted.is_infinite() else timing.now()
    first = await _next_value_fragment(node, converted, started)
    if first is None:
        if allow_none:
            return None
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="AsyncNode is empty at the current reader offset.",
        ).to_exception()
    second = await _next_value_fragment(node, converted, started)
    if second is not None:
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="A consumed node contains more than one logical value.",
        ).to_exception()
    if not _native_logical_saw_final(node):
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="A consumed node requires a final fragment.",
        ).to_exception()
    return first


def _reader_is_ordered(node: AsyncNode) -> bool:
    """Whether ``node``'s reader is ordered, without copying its options."""
    return _native_reader_is_ordered(node)


def _ensure_python_state(node: AsyncNode) -> None:
    state = node.__dict__
    if "_serialization_registry" in state:
        return
    state["_serialization_registry"] = get_global_serialization_registry()
    state["_expected_mimetype_patterns"] = ""
    state["_expected_obj_type"] = None


def _get_serialization_registry(node: AsyncNode) -> SerializationRegistry:
    _ensure_python_state(node)
    return cast(SerializationRegistry, node.__dict__["_serialization_registry"])


def _set_serialization_registry(
    node: AsyncNode, registry: SerializationRegistry
) -> None:
    if not isinstance(registry, SerializationRegistry):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="registry must be a SerializationRegistry.",
        ).to_exception()
    _ensure_python_state(node)
    node.__dict__["_serialization_registry"] = registry


def _validate_expected_types(
    mimetype_patterns: str | Sequence[str], obj_type: type | None
) -> str | tuple[str, ...]:
    if isinstance(mimetype_patterns, str):
        patterns: str | tuple[str, ...] = mimetype_patterns
    elif isinstance(mimetype_patterns, Sequence) and not isinstance(
        mimetype_patterns, (bytes, bytearray, memoryview)
    ):
        if not all(isinstance(pattern, str) for pattern in mimetype_patterns):
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="mimetype_patterns must contain only strings.",
            ).to_exception()
        patterns = tuple(mimetype_patterns)
    else:
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message=(
                "mimetype_patterns must be a string or sequence of strings."
            ),
        ).to_exception()

    if obj_type is not None and not isinstance(obj_type, type):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="obj_type must be a type or None.",
        ).to_exception()
    return patterns


def _resolve_expected_types(
    node: AsyncNode,
    mimetype_patterns: str | Sequence[str],
    obj_type: type[T] | None,
) -> tuple[str | Sequence[str], type[T] | None]:
    _ensure_python_state(node)
    resolved_patterns = (
        mimetype_patterns
        if mimetype_patterns
        else node.__dict__["_expected_mimetype_patterns"]
    )
    resolved_obj_type = (
        obj_type
        if obj_type is not None
        else cast(type[T] | None, node.__dict__["_expected_obj_type"])
    )
    return resolved_patterns, resolved_obj_type


def _remaining_timeout(
    timeout: timing.Duration, started_at: timing.Time | None
) -> timing.Duration:
    if started_at is None or timeout.is_infinite():
        return timeout
    remaining = timeout - (timing.now() - started_at)
    if remaining <= timing.zero_duration():
        raise Status(
            code=StatusCode.DEADLINE_EXCEEDED,
            message=(
                "AsyncNode timed out before reaching the stream terminator."
            ),
        ).to_exception()
    return remaining


async def _deserialize_fragment(
    node: AsyncNode,
    fragment: types.NodeFragment,
    mimetype_patterns: str | Sequence[str],
    obj_type: type[T] | None,
) -> T | Any:
    registry = node.__dict__.get("_serialization_registry")
    if registry is None:
        registry = get_global_serialization_registry()
    chunk = fragment.get_chunk()
    if type(registry) is SerializationRegistry:
        fast = registry._from_chunk_fast(chunk, mimetype_patterns, obj_type)
        if fast is not _NEEDS_THREAD:
            return fast
    return await registry.from_chunk_async(chunk, mimetype_patterns, obj_type)


# --- The Python protocol attached onto the native AsyncNode ------------------


class _AsyncNodeProtocol:
    """An asynchronous, ordered stream of chunks read from and written to A11.

    A node has two halves. The **writer** end accepts values -- native
    [Chunk][a11.data.types.Chunk] objects,
    [NodeFragment][a11.data.types.NodeFragment]
    objects, or any Python object a serializer in the node's
    [SerializationRegistry][a11.data.serialization.SerializationRegistry] can
    encode -- and
    admits them into the backing
    [ChunkStore][a11.stores.chunk_store.ChunkStore] in
    sequence. The **reader** end yields them back, deserializing on the way out.
    Every ``put*`` coroutine admits the write and returns an `asyncio.Future`
    that completes once the backing store accepts the chunk. The writer also
    attempts or queues sends to attached
    [WireStreams][a11.net.wire_stream.WireStream] while processing the batch,
    but those sends are not a separate delivery-acknowledgement barrier and a
    later tee failure cannot revoke an already confirmed store write.

    Consume a node in whichever shape fits the work:

    - ``await node.next()`` for the next value (``None`` at end of stream);
    - ``async for value in node:`` to iterate to completion;
    - ``await node.consume()`` when exactly one whole value is expected;
    - the ``*_chunk`` / ``*_fragment`` variants to stay at the transport level.

    End the stream with `finalize`, which marks the logical end of the data and
    closes the writer::

        node = AsyncNode.create("output")
        await node.put("hello")
        await node.finalize("world")

    `finalize` does not wait: the writer's pump completes the write and the
    closure after the producing coroutine has returned. `close` is the rarer
    half on its own -- closure with nothing marked final -- and
    `abort_with_status` ends the stream with a failure, so a reader on the far
    end observes the error instead of a truncated stream.
    """

    def __init__(
        self,
        chunk_store: ChunkStore,
        node_map: NodeMap | None = None,
        *,
        serialization_registry: SerializationRegistry | None = None,
        reader_options: ChunkStoreReaderOptions | dict[str, Any] | None = None,
        writer_options: ChunkStoreWriterOptions | dict[str, Any] | None = None,
    ) -> None:
        """Build a node over ``chunk_store``.

        Prefer `create`, which constructs the store for you from a node
        id. Pass ``reader_options`` / ``writer_options`` (as
        `ChunkStoreReaderOptions` / `ChunkStoreWriterOptions` or plain dicts) to
        tune buffering and ordering, and a custom ``serialization_registry`` to
        control how Python objects map to chunks.
        """
        registry = (
            get_global_serialization_registry()
            if serialization_registry is None
            else serialization_registry
        )
        if not isinstance(registry, SerializationRegistry):
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message=(
                    "serialization_registry must be a SerializationRegistry."
                ),
            ).to_exception()
        _native_node_init(
            self,
            native_chunk_store(chunk_store),
            None,
            _reader_options(reader_options),
            _writer_options(writer_options),
        )
        self._node_map = node_map
        self._serialization_registry = registry
        self._expected_mimetype_patterns = ""
        self._expected_obj_type = None

    @classmethod
    def create(
        cls: type[AsyncNode],
        node_id: str,
        node_map: NodeMap | None = None,
        *,
        serialization_registry: SerializationRegistry | None = None,
        reader_options: ChunkStoreReaderOptions | dict[str, Any] | None = None,
        writer_options: ChunkStoreWriterOptions | dict[str, Any] | None = None,
        chunk_store_factory: ChunkStoreFactory = LocalChunkStore,
    ) -> AsyncNode:
        """Create a standalone node identified by ``node_id``.

        ``chunk_store_factory`` builds the backing store from the id; it
        defaults to an in-memory
        [LocalChunkStore][a11.stores.local_chunk_store.LocalChunkStore],
        so overriding it is how you place a node's data in a different backend.

        Examples:
            Create a stream used to deliver answer fragments:

            ```python
            answer = AsyncNode.create("answer-tokens")
            ```
        """
        if (
            cls is AsyncNode
            and chunk_store_factory is LocalChunkStore
            and reader_options is None
            and writer_options is None
            and serialization_registry is None
            and node_map is None
        ):
            return _create_local_async_node(node_id)
        return cls(
            chunk_store_factory(node_id),
            node_map,
            serialization_registry=serialization_registry,
            reader_options=reader_options,
            writer_options=writer_options,
        )

    @staticmethod
    def _validate_expected_types(
        mimetype_patterns: str | Sequence[str], obj_type: type | None
    ) -> str | tuple[str, ...]:
        return _validate_expected_types(mimetype_patterns, obj_type)

    # --- Configuration -------------------------------------------------------

    @property
    def serialization_registry(self) -> SerializationRegistry:
        """The registry used to (de)serialize Python objects for this node."""
        return _get_serialization_registry(self)

    @serialization_registry.setter
    def serialization_registry(self, registry: SerializationRegistry) -> None:
        _set_serialization_registry(self, registry)

    def set_serialization_registry(
        self, registry: SerializationRegistry
    ) -> AsyncNode:
        """Set the serialization registry and return ``self`` for chaining."""
        _set_serialization_registry(self, registry)
        return self

    def set_expected_types(
        self,
        mimetype_patterns: str | Sequence[str],
        obj_type: type | None,
    ) -> AsyncNode:
        """Set the default MIME patterns and object type for reads.

        Once set, ``next()``/``consume()`` and ``async for`` deserialize to
        ``obj_type`` (matching ``mimetype_patterns``) without repeating those
        arguments on every call. Returns ``self`` for chaining.
        """
        patterns = _validate_expected_types(mimetype_patterns, obj_type)
        _ensure_python_state(self)
        self.__dict__["_expected_mimetype_patterns"] = patterns
        self.__dict__["_expected_obj_type"] = obj_type
        return self

    @contextlib.contextmanager
    def expect_types(
        self,
        mimetype_patterns: str | Sequence[str],
        obj_type: type | None,
    ) -> Iterator[AsyncNode]:
        """Temporarily set the expected read types for the ``with`` block."""
        _ensure_python_state(self)
        previous_patterns = self.__dict__["_expected_mimetype_patterns"]
        previous_obj_type = self.__dict__["_expected_obj_type"]
        self.set_expected_types(mimetype_patterns, obj_type)
        try:
            yield self
        finally:
            self.__dict__["_expected_mimetype_patterns"] = previous_patterns
            self.__dict__["_expected_obj_type"] = previous_obj_type

    @property
    def reader(self) -> ChunkStoreReader:
        """The node's
        [ChunkStoreReader][a11.stores.chunk_store_reader.ChunkStoreReader]."""
        return _native_node_reader(self)

    @property
    def writer(self) -> ChunkStoreWriter:
        """The node's
        [ChunkStoreWriter][a11.stores.chunk_store_writer.ChunkStoreWriter]."""
        return _native_node_writer(self)

    def get_reader_options(self) -> ChunkStoreReaderOptions:
        """Return a copy of the reader's current options."""
        return _native_reader_options.__get__(self, type(self)).model_copy(
            deep=True
        )

    def set_reader_options(
        self, options: ChunkStoreReaderOptions | dict[str, Any]
    ) -> AsyncNode:
        """Replace the reader options and return ``self`` for chaining."""
        _native_reader_options.__set__(self, _reader_options(options))
        return self

    def reset_reader(
        self,
        options: ChunkStoreReaderOptions | dict[str, Any] | None = None,
    ) -> AsyncNode:
        """Rewind/reconfigure the reader (e.g. to re-read from an offset)."""
        converted = None if options is None else _reader_options(options)
        _native_reset_reader(self, converted)
        return self

    def get_writer_options(self) -> ChunkStoreWriterOptions:
        """Return a copy of the writer's current options."""
        return _native_writer_options.__get__(self, type(self)).model_copy(
            deep=True
        )

    def set_writer_options(
        self, options: ChunkStoreWriterOptions | dict[str, Any]
    ) -> AsyncNode:
        """Replace the writer options and return ``self`` for chaining."""
        _native_writer_options.__set__(self, _writer_options(options))
        return self

    # --- Writing -------------------------------------------------------------

    @_mark_coroutine_function
    def put_chunk(
        self,
        chunk: types.Chunk,
        seq: int | None = None,
        final: bool = False,
    ) -> asyncio.Future[int]:
        """Admit a native chunk and return its store-confirmation future.

        Await this coroutine to respect the writer's bounded admission buffer,
        then await the returned future when the backing store must have
        accepted the fragment. Attached stream sends are attempted or queued
        as the writer processes the batch, but do not add a second delivery
        confirmation.

        Awaiting the confirmation flushes the writer on this thread, so a
        store that accepts the write without waiting resolves it with no
        event-loop turn at all. A producer that awaits only admission does not
        flush: its write goes out on the writer's own pump, which is the point
        of the two being separate.
        """
        res = _native_put_chunk_coro(self, chunk, seq, final)
        if res is None:
            return _put_chunk_slow(self, chunk, seq, final)
        if type(res) is tuple:
            return _await_admission_and_return(res[0], res[1])
        return res

    async def put_fragment(
        self, fragment: types.NodeFragment
    ) -> asyncio.Future[int]:
        """Enqueue a [NodeFragment][a11.data.types.NodeFragment] (carrying its
        seq/final)."""
        if not isinstance(fragment, types.NodeFragment):
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="fragment must be a NodeFragment.",
            ).to_exception()
        if isinstance(fragment.data, types.NodeRef):
            return cast(
                asyncio.Future[int],
                _native_put_reference(
                    self, fragment.data, fragment.seq, not fragment.continued
                ),
            )
        return await self.put_chunk(
            fragment.data,
            seq=fragment.seq,
            final=not fragment.continued,
        )

    @_mark_coroutine_function
    def put(
        self,
        value: Any,
        seq: int | None = None,
        final: bool = False,
        mimetype: str = "",
    ) -> asyncio.Future[int]:
        """Write ``value`` and return its store-confirmation future.

        ``value`` may be a [NodeFragment][a11.data.types.NodeFragment], a
        [Chunk][a11.data.types.Chunk], or any Python object the node's
        serialization registry can encode (``mimetype`` selects the encoding).
        Set ``final=True`` on the last data fragment so readers know where the
        logical value ends. Finality does not close the writer: `finalize` is
        the one call that does both. The returned `asyncio.Future` resolves to
        the stored sequence number after the backing store accepts the
        fragment. Attached WireStream sends are attempted or queued by the
        writer but are not separately acknowledged.

        Examples:
            Add an intermediate token while a model response is produced:

            ```python
            await answer.put("The shipment ")
            ```
        """
        vtype = type(value)
        if vtype is types.Chunk:
            if not mimetype:
                return self.put_chunk(value, seq=seq, final=final)
            return _put_slow(self, value, seq, final, mimetype)
        if vtype is types.NodeFragment or vtype is types.NodeRef:
            return _put_slow(self, value, seq, final, mimetype)

        registry = self.__dict__.get("_serialization_registry")
        if registry is None:
            registry = get_global_serialization_registry()
        if type(registry) is SerializationRegistry:
            chunk = registry._to_local_chunk_fast(value, mimetype)
            if chunk is not _NEEDS_THREAD:
                res = _native_put_chunk_coro(self, chunk, seq, final)
                if res is None:
                    return _put_chunk_slow(self, chunk, seq, final)
                if type(res) is tuple:
                    return _await_admission_and_return(res[0], res[1])
                return res
        return _put_slow(self, value, seq, final, mimetype)

    @_mark_coroutine_function
    def finalize(
        self,
        value: Any = None,
        seq: int | None = None,
        mimetype: str = "",
        wait: bool = False,
        close: bool = True,
    ) -> None:
        """End the stream: mark the logical end, and close the writer.

        The one call an ordinary producer needs. ``value`` is written as the
        final fragment; passing nothing (or ``None``) writes a null terminator
        instead, which is the form to use once the last visible value has
        already gone out with `put`. Unless ``close`` is cleared the writer is
        closed as well, so readers waiting on data that can no longer arrive
        are released and a peer's mirror of the node closes too.

        It does not wait. The write and the close are carried out by the
        writer's pump, which keeps running after this coroutine -- and the
        enclosing action -- has returned, so a producer can finalise and walk
        away. Nothing is swallowed: a failed write or close is logged and stays
        visible through `get_writer_status`. Pass ``wait=True`` when the
        producer must know the store accepted the end of the stream before
        going on, or await `wait_for_buffer_to_drain` separately.

        ``value`` may be a [NodeFragment][a11.data.types.NodeFragment] (whose
        own ``seq`` is used), a [Chunk][a11.data.types.Chunk], or any object the
        node's serialization registry can encode.

        Examples:
            Finish a streamed answer whose last token is not known in advance:

            ```python
            async for token in model:
                await answer.put(token)
            await answer.finalize()
            ```

            Deliver a unary result, which is one chunk and one call:

            ```python
            await action["customer"].finalize(customer)
            ```
        """
        if value is None:
            if not mimetype:
                return _native_finalize_coro(
                    self, None, seq=seq, wait=wait, close=close
                )
            return _finalize_slow(self, value, seq, mimetype, wait, close)
        vtype = type(value)
        if vtype is types.Chunk:
            if not mimetype:
                return _native_finalize_coro(
                    self, value, seq=seq, wait=wait, close=close
                )
            return _finalize_slow(self, value, seq, mimetype, wait, close)
        if vtype is types.NodeFragment or vtype is types.NodeRef:
            return _finalize_slow(self, value, seq, mimetype, wait, close)
        registry = self.__dict__.get("_serialization_registry")
        if registry is None:
            registry = get_global_serialization_registry()
        if type(registry) is SerializationRegistry:
            chunk = registry._to_local_chunk_fast(value, mimetype)
            if chunk is not _NEEDS_THREAD:
                return _native_finalize_coro(
                    self, chunk, seq=seq, wait=wait, close=close
                )
        return _finalize_slow(self, value, seq, mimetype, wait, close)

    @_mark_coroutine_function
    def close(self) -> None:
        """Flush buffered writes and close the writer, marking nothing final.

        The specialised half of `finalize`: closure without finality, for a
        producer that cannot say which chunk was the last one -- a log, say --
        but can say that no more are coming. Closing always drains, so this
        resolves once the backing store is closed.
        """
        return _native_close_coro(self)

    # --- Reading -------------------------------------------------------------

    @_mark_coroutine_function
    def next_fragment(
        self, timeout: timing.Duration | None = None
    ) -> types.NodeFragment | None:
        """Read the next raw fragment, or ``None`` at end of stream."""
        if timeout is not None and not isinstance(timeout, timing.Duration):
            return _invalid_timeout_coro()
        return _native_next_fragment_coro(self, timeout)

    @_mark_coroutine_function
    def next_fragments(
        self, limit: int, timeout: timing.Duration | None = None
    ) -> list[types.NodeFragment | None]:
        """Read up to ``limit`` raw fragments, with a trailing ``None`` at EOS."""
        if timeout is not None and not isinstance(timeout, timing.Duration):
            return _invalid_timeout_coro()
        return _native_next_fragments_coro(self, limit, timeout)

    @_mark_coroutine_function
    def next_chunk(
        self, timeout: timing.Duration | None = None
    ) -> types.Chunk | None:
        """Read the next raw chunk, or ``None`` at end of stream."""
        if timeout is not None and not isinstance(timeout, timing.Duration):
            return _invalid_timeout_coro()
        return _native_next_chunk_coro(self, timeout)

    @_mark_coroutine_function
    def next_object(
        self,
        obj_type: type[T] | None = None,
        timeout: timing.Duration | None = None,
        mimetype_patterns: str | Sequence[str] = "",
    ) -> T | Any | None:
        """Read and deserialize the next value, or ``None`` at end of stream."""
        if timeout is None:
            try:
                res = _native_next_logical_decode_fast(self)
            except BaseException as exc:
                return _raise_coro(exc)
            tag = res[0]
            if tag == 2:
                state = self.__dict__
                registry = state.get("_serialization_registry")
                if registry is None:
                    registry = get_global_serialization_registry()
                patterns = (
                    mimetype_patterns
                    if mimetype_patterns
                    else state.get("_expected_mimetype_patterns", "")
                )
                resolved_type = (
                    obj_type
                    if obj_type is not None
                    else state.get("_expected_obj_type")
                )
                if (
                    not patterns
                    and type(registry) is SerializationRegistry
                    and registry._has_defaults
                    and not registry._has_custom_codecs
                ):
                    decoded = _decode_plain_bytes(res[1], res[2], resolved_type)
                    if decoded is not _DECODE_FALLBACK:
                        return _fast_coro_value(decoded)
                chunk = _native._fast_make_chunk(res[1], res[2])
                if type(registry) is SerializationRegistry:
                    try:
                        fast = registry._from_chunk_fast(
                            chunk, patterns, resolved_type
                        )
                    except BaseException as exc:
                        return _raise_coro(exc)
                    if fast is not _NEEDS_THREAD:
                        return _fast_coro_value(fast)
                return registry.from_chunk_async(chunk, patterns, resolved_type)
            if tag == 0:
                return _fast_coro_value(None)
            if tag == 3:
                return _next_object_pending(
                    self,
                    res[1],
                    obj_type,
                    _INFINITE_DURATION,
                    None,
                    mimetype_patterns,
                )
            frag = res[1]
            chunk = frag.get_chunk()
            if not chunk.is_null():
                return _next_object_deserialize_slow(
                    self, frag, obj_type, mimetype_patterns
                )
            if not frag.continued:
                return _fast_coro_value(None)
            return _next_object_slow(self, obj_type, timeout, mimetype_patterns)
        return _next_object_slow(self, obj_type, timeout, mimetype_patterns)

    @_mark_coroutine_function
    def next(
        self,
        obj_type: type[T] | None = None,
        timeout: timing.Duration | None = None,
        mimetype_patterns: str | Sequence[str] = "",
    ) -> T | Any | None:
        """Alias for `next_object`: the next deserialized value or ``None``.

        Examples:
            Process a live audit stream one event at a time:

            ```python
            events.set_expected_types("application/json", AuditEvent)
            while (event := await events.next()) is not None:
                await audit_index.store(event)
            ```
        """
        return self.next_object(obj_type, timeout, mimetype_patterns)

    async def consume_fragment(
        self,
        timeout: timing.Duration | None = None,
        allow_none: bool = False,
    ) -> types.NodeFragment | None:
        """Read exactly one whole value's fragment, enforcing the terminator.

        Unlike `next_fragment`, this expects the node to hold exactly one
        value, and raises if that shape is violated. Two spellings are
        accepted: the value written as final, or the value followed by a null
        final chunk. With ``allow_none`` a node that holds no value — closed
        empty, or holding nothing but a null final — yields ``None`` instead of
        raising. Requires an ordered reader.
        """
        if not _reader_is_ordered(self):
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message="consume() requires an ordered reader.",
            ).to_exception()

        converted_timeout = _read_timeout(timeout)
        started_at = None if converted_timeout.is_infinite() else timing.now()
        fragment = await _next_value_fragment(
            self, converted_timeout, started_at, raw=True
        )
        if fragment is None:
            if not allow_none:
                raise Status(
                    code=StatusCode.FAILED_PRECONDITION,
                    message="AsyncNode is empty at the current reader offset.",
                ).to_exception()
            return None

        if not fragment.continued:
            return fragment

        terminator = await self.next_fragment(
            _remaining_timeout(converted_timeout, started_at)
        )
        if terminator is None:
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message=(
                    "A continued consumed value must be followed by a null "
                    "final chunk."
                ),
            ).to_exception()
        terminator_chunk = terminator.get_chunk()
        if terminator.continued or not terminator_chunk.is_null():
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message=(
                    "The only fragment allowed after a consumed value is a "
                    "null final chunk."
                ),
            ).to_exception()
        return fragment

    async def consume_chunk(
        self,
        timeout: timing.Duration | None = None,
        allow_none: bool = False,
    ) -> types.Chunk | None:
        """Consume exactly one whole value and return its raw chunk."""
        fragment = await _consume_logical_fragment(self, timeout, allow_none)
        if fragment is None:
            return None
        return fragment.get_chunk()

    @_mark_coroutine_function
    def consume(
        self,
        obj_type: type[T] | None = None,
        timeout: timing.Duration | None = None,
        mimetype_patterns: str | Sequence[str] = "",
        allow_none: bool = False,
    ) -> T | Any | None:
        """Consume exactly one whole value and return it deserialized.

        For a node that carries a single result, such as a unary action
        output. Pass ``obj_type`` to deserialize to a specific type, or request
        ``NodeFragment``/``Chunk`` to get the raw form.

        Examples:
            Read the unary customer input of an action handler:

            ```python
            customer = await action["customer"].consume(obj_type=Customer)
            ```
        """
        state = self.__dict__
        resolved_patterns = (
            mimetype_patterns
            if mimetype_patterns
            else state.get("_expected_mimetype_patterns", "")
        )
        resolved_type = (
            obj_type
            if obj_type is not None
            else state.get("_expected_obj_type")
        )
        if resolved_type is types.NodeFragment or timeout is not None:
            return _consume_slow(
                self, obj_type, timeout, mimetype_patterns, allow_none
            )
        registry = state.get("_serialization_registry")
        if registry is None:
            registry = get_global_serialization_registry()
        want_plain = (
            resolved_type is not types.Chunk
            and not resolved_patterns
            and type(registry) is SerializationRegistry
            and registry._has_defaults
            and not registry._has_custom_codecs
        )
        try:
            outcome = _native_consume_logical_fast(
                self, _INFINITE_DURATION, allow_none, want_plain
            )
        except BaseException as exc:
            return _raise_coro(exc)
        tag = outcome[0]
        if tag == 2:
            decoded = _decode_plain_bytes(outcome[1], outcome[2], resolved_type)
            if decoded is not _DECODE_FALLBACK:
                return _fast_coro_value(decoded)
            chunk = _native._fast_make_chunk(outcome[1], outcome[2])
            try:
                fast = registry._from_chunk_fast(
                    chunk, resolved_patterns, resolved_type
                )
            except BaseException as exc:
                return _raise_coro(exc)
            if fast is not _NEEDS_THREAD:
                return _fast_coro_value(fast)
            return registry.from_chunk_async(
                chunk, resolved_patterns, resolved_type
            )
        if tag == 0:
            return _fast_coro_value(None)
        if tag == 1:
            fragment = outcome[1]
            if resolved_type is types.Chunk:
                return _fast_coro_value(fragment.get_chunk())
            if type(registry) is SerializationRegistry:
                try:
                    fast = registry._from_chunk_fast(
                        fragment.get_chunk(), resolved_patterns, resolved_type
                    )
                except BaseException as exc:
                    return _raise_coro(exc)
                if fast is not _NEEDS_THREAD:
                    return _fast_coro_value(fast)
            return _next_object_deserialize_slow(
                self, fragment, obj_type, mimetype_patterns
            )
        return _finish_consume_async(
            self,
            _INFINITE_DURATION,
            None,
            allow_none,
            outcome[1],
            outcome[2],
            resolved_patterns,
            resolved_type,
        )

    #: Buffered fragments requested per iteration await.
    ITER_BATCH = 64

    async def iter_fragments(
        self, timeout: timing.Duration | None = None
    ) -> AsyncIterator[types.NodeFragment]:
        """Async-iterate raw fragments until the stream ends."""
        while True:
            batch = await self.next_fragments(self.ITER_BATCH, timeout)
            for fragment in batch:
                if fragment is None:
                    return
                yield fragment

    async def iter_values(
        self,
        obj_type: type[T] | None = None,
        timeout: timing.Duration | None = None,
        mimetype_patterns: str | Sequence[str] = "",
    ) -> AsyncIterator[Any]:
        """Async-iterate deserialized values, a batch of fragments per await.

        The batched counterpart to `async for value in node`, which reads one
        fragment per await and so pays an event-loop turn per value -- on a
        selector loop that turn is a syscall, and it dominates everything else
        about a value. This asks for `ITER_BATCH` fragments at a time, exactly
        as `iter_fragments` does, and deserializes each.

        Prefer this when the reader will iterate to the end. Keep
        `async for` when something else may read the same node: fragments in
        this iterator's batch have already left the reader, so abandoning it
        part way through a batch abandons them -- the same hazard
        `iter_fragments` carries, and the reason `__anext__` was left reading
        one at a time.
        """
        _ensure_python_state(self)
        patterns, resolved_type = _resolve_expected_types(
            self, mimetype_patterns, obj_type
        )
        registry = self.__dict__["_serialization_registry"]
        is_std_registry = type(registry) is SerializationRegistry
        while True:
            if resolved_type is types.NodeFragment:
                batch = await self.next_fragments(self.ITER_BATCH, timeout)
            else:
                batch = _native_next_logical_fragments_fast(
                    self, self.ITER_BATCH, _read_timeout(timeout)
                )
                if type(batch) is _NativeFuture:
                    batch = await batch
            for fragment in batch:
                if fragment is None:
                    return
                if resolved_type is types.NodeFragment:
                    yield fragment
                    continue
                # A null chunk marks stream closure; a final one ends the read.
                chunk = fragment.get_chunk()
                if chunk.is_null():
                    if not fragment.continued:
                        return
                    continue
                if resolved_type is types.Chunk:
                    yield chunk
                elif is_std_registry:
                    fast = registry._from_chunk_fast(
                        chunk, patterns, resolved_type
                    )
                    if fast is _NEEDS_THREAD:
                        yield await registry.from_chunk_async(
                            chunk, patterns, resolved_type
                        )
                    else:
                        yield fast
                else:
                    yield await registry.from_chunk_async(
                        chunk, patterns, resolved_type
                    )

    def iter_chunks(
        self, timeout: timing.Duration | None = None
    ) -> AsyncIterator[types.Chunk]:
        """Async-iterate raw chunks until the stream ends."""
        return _ChunkAsyncIterator(self, _read_timeout(timeout))

    async def iter_with_deadline(self, deadline: timing.Time):
        """Async-iterate deserialized values until ``deadline`` or end of
        stream."""
        self.set_reader_options(ChunkStoreReaderOptions(ordered=True))
        node = self.__aiter__()
        while True:
            try:
                yield await node.__anext__(deadline - timing.now())
            except StopAsyncIteration:
                return

    # --- Async iteration -----------------------------------------------------

    def __aiter__(self) -> AsyncNode:
        return self

    @_mark_coroutine_function
    def __anext__(self, timeout: timing.Duration | None = None) -> Any:
        if timeout is None:
            try:
                res = _native_next_logical_decode_fast(self)
            except BaseException as exc:
                return _raise_coro(exc)
            tag = res[0]
            if tag == 2:
                state = self.__dict__
                registry = state.get("_serialization_registry")
                if registry is None:
                    registry = get_global_serialization_registry()
                patterns = state.get("_expected_mimetype_patterns", "")
                expected_type = state.get("_expected_obj_type")
                if (
                    not patterns
                    and type(registry) is SerializationRegistry
                    and registry._has_defaults
                    and not registry._has_custom_codecs
                ):
                    decoded = _decode_plain_bytes(res[1], res[2], expected_type)
                    if decoded is not _DECODE_FALLBACK:
                        return _fast_coro_value(decoded)
                chunk = _native._fast_make_chunk(res[1], res[2])
                if type(registry) is SerializationRegistry:
                    try:
                        fast = registry._from_chunk_fast(
                            chunk, patterns, expected_type
                        )
                    except BaseException as exc:
                        return _raise_coro(exc)
                    if fast is not _NEEDS_THREAD:
                        return _fast_coro_value(fast)
                return registry.from_chunk_async(chunk, patterns, expected_type)
            if tag == 0:
                return _fast_coro_stop_async_iter()
            if tag == 3:
                return _anext_pending(self, res[1])
            frag = res[1]
            chunk = frag.get_chunk()
            if not chunk.is_null():
                return _anext_deserialize_slow(self, frag)
            if not frag.continued:
                return _fast_coro_stop_async_iter()
            return _anext_slow(self, timeout)
        return _anext_slow(self, timeout)


attach_protocol(AsyncNode, _AsyncNodeProtocol)
AsyncNode.__module__ = "a11.nodes.async_node"

NodeMap.__module__ = "a11.nodes.async_node"
NodeMap.__getitem__ = NodeMap.get

__all__ = ["AsyncNode", "NodeMap"]
