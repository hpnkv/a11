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

"""Sync/async SQL connections, transactions, prepared statements, and SQLite."""

from __future__ import annotations

import asyncio
import base64
import collections
import queue
import threading
from collections.abc import AsyncIterator, Callable, Iterator, Sequence
from pathlib import Path
from typing import TYPE_CHECKING, Any, TypeVar, overload

from a11._native import sql as _native
from a11.sql._adapters import (
    AdapterRegistry,
    DEFAULT_REGISTRY,
    ResultSet,
    Row,
)

if TYPE_CHECKING:
    from a11.status import Status, StatusException

T = TypeVar("T")


def _extract_status_payload(
    err_or_status: StatusException | Status | Any, type_url: str
) -> str | None:
    status = getattr(err_or_status, "status", err_or_status)
    for detail in getattr(status, "details", ()):
        if (
            isinstance(detail, dict)
            and detail.get("type") == "a11.status.payload"
            and detail.get("type_url") == type_url
        ):
            raw = detail.get("value")
            if isinstance(raw, str):
                return base64.b64decode(raw).decode("utf-8", errors="replace")
    return None


def get_sql_error_category(
    err_or_status: StatusException | Status,
) -> str | None:
    """Extract the structured `a11.sql.error_category` payload from a status."""
    return _extract_status_payload(err_or_status, "a11.sql.error_category")


def get_sqlstate(err_or_status: StatusException | Status) -> str | None:
    """Extract the `sqlstate` payload from a SQL StatusException/Status."""
    return _extract_status_payload(err_or_status, "sqlstate")


def get_sqlite_extended_code(
    err_or_status: StatusException | Status,
) -> int | None:
    """Extract the `sqlite_extended_code` payload as an int, if present."""
    val = _extract_status_payload(err_or_status, "sqlite_extended_code")
    if val is None:
        return None
    try:
        return int(val)
    except ValueError:
        return None


def _require_sql_query(q: Any) -> _native.SqlQuery:
    if not isinstance(q, _native.SqlQuery):
        raise TypeError(
            "Expected a11.sql.SqlQuery (built via a11.sql.query / "
            f"a11.sql.format / relational compiler), got {type(q).__name__!r}"
        )
    return q


def _to_native_query_options(
    options: _native.QueryOptions | None,
) -> _native.QueryOptions | None:
    return options


def _resolve_row_type(
    as_type: type[Any] | None, row_type: type[Any] | None
) -> type[Any] | None:
    if as_type is not None and row_type is not None:
        raise TypeError("Pass either 'as_type' or 'row_type', not both")
    return as_type if as_type is not None else row_type


_HAS_POSTGRES = hasattr(_native, "PostgresPool")


def _require_postgres() -> None:
    if not _HAS_POSTGRES:
        raise RuntimeError(
            "a11._native was compiled without PostgreSQL support "
            "(rebuild with -DA11_BUILD_POSTGRES=ON)"
        )


class PreparedStatement:
    """Reusable prepared SQL statement with typed parameter encoding."""

    __slots__ = ("_native_stmt", "_registry")

    def __init__(
        self,
        native_stmt: _native.SqlPreparedStatement,
        *,
        registry: AdapterRegistry,
    ) -> None:
        self._native_stmt = native_stmt
        self._registry = registry

    def _encode_params(
        self, params: Sequence[Any], registry: AdapterRegistry | None = None
    ) -> list[_native.SqlValue]:
        reg = self._registry if registry is None else registry
        return [reg.encode(p) for p in params]

    @overload
    def query(
        self,
        params: Sequence[Any] = (),
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Row]: ...

    @overload
    def query(
        self,
        params: Sequence[Any] = (),
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[T]: ...

    def query(
        self,
        params: Sequence[Any] = (),
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_stmt._query_fast(
            params, reg.encode, _to_native_query_options(options)
        )
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def execute(
        self,
        params: Sequence[Any] = (),
        *,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> int:
        reg = self._registry if registry is None else registry
        return self._native_stmt._execute_fast(
            params, reg.encode, _to_native_query_options(options)
        )

    async def aquery(
        self,
        params: Sequence[Any] = (),
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        return await asyncio.to_thread(
            self.query,
            params,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aexecute(
        self,
        params: Sequence[Any] = (),
        *,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> int:
        return await asyncio.to_thread(
            self.execute, params, options=options, registry=registry
        )


class _SavepointGuard:
    """Sync and async context manager for named SQL savepoints."""

    __slots__ = ("_tx", "_name", "_entered")

    def __init__(self, tx: Transaction, name: str) -> None:
        self._tx = tx
        self._name = name
        self._entered = False

    def __enter__(self) -> _SavepointGuard:
        self._tx._native_tx.savepoint(self._name)
        self._entered = True
        return self

    def __exit__(self, exc_type: Any, _exc: Any, _tb: Any) -> None:
        if not self._entered:
            return
        if exc_type is None:
            self._tx._native_tx.release_savepoint(self._name)
        else:
            self._tx._native_tx.rollback_to_savepoint(self._name)
            self._tx._native_tx.release_savepoint(self._name)

    async def __aenter__(self) -> _SavepointGuard:
        await asyncio.to_thread(self._tx._native_tx.savepoint, self._name)
        self._entered = True
        return self

    async def __aexit__(self, exc_type: Any, _exc: Any, _tb: Any) -> None:
        if not self._entered:
            return
        if exc_type is None:
            await asyncio.to_thread(
                self._tx._native_tx.release_savepoint, self._name
            )
        else:
            await asyncio.to_thread(
                self._tx._native_tx.rollback_to_savepoint, self._name
            )
            await asyncio.to_thread(
                self._tx._native_tx.release_savepoint, self._name
            )


def _stream_rows_sync(
    native_exec: Any,
    q: _native.SqlQuery,
    *,
    as_type: type[Any] | None,
    options: _native.QueryOptions | None,
    registry: AdapterRegistry,
    owner_conn: Any = None,
) -> Iterator[Any]:
    _sentinel = object()
    row_queue: queue.Queue[Any] = queue.Queue(maxsize=64)
    stop_event = threading.Event()
    done_event = threading.Event()
    error_holder: list[BaseException] = []

    def cancel_and_wait() -> None:
        stop_event.set()
        try:
            while True:
                row_queue.get_nowait()
        except queue.Empty:
            pass
        done_event.wait()

    if owner_conn is not None:
        owner_conn._register_stream(cancel_and_wait)

    def producer() -> None:
        try:

            def on_row(native_row: _native.SqlRow) -> bool:
                if stop_event.is_set():
                    return False
                row_obj = Row(native_row, registry=registry)
                item = (
                    row_obj
                    if as_type is None
                    else row_obj.as_type(as_type, registry=registry)
                )
                while not stop_event.is_set():
                    try:
                        row_queue.put(item, timeout=0.02)
                        return True
                    except queue.Full:
                        continue
                return False

            native_exec.query_rows(q, on_row, _to_native_query_options(options))
        except BaseException as exc:  # pragma: no cover - surfaced below
            error_holder.append(exc)
        finally:
            while not stop_event.is_set():
                try:
                    row_queue.put(_sentinel, timeout=0.02)
                    break
                except queue.Full:
                    continue
            done_event.set()

    thread = threading.Thread(target=producer, daemon=True)
    thread.start()
    try:
        while True:
            item = row_queue.get()
            if item is _sentinel:
                break
            yield item
        if error_holder:
            raise error_holder[0]
    finally:
        cancel_and_wait()
        thread.join()
        if owner_conn is not None:
            owner_conn._unregister_stream(cancel_and_wait)


class _AsyncStreamState:
    """Shared producer/consumer state without referencing _AsyncRowStream."""

    __slots__ = (
        "cond",
        "buf",
        "maxsize",
        "stop_event",
        "done_event",
        "finished",
        "waiting",
        "started",
        "cleaned_up",
        "error_holder",
        "owner_conn",
        "thread",
    )

    def __init__(self, *, maxsize: int, owner_conn: Any) -> None:
        self.cond = threading.Condition()
        self.buf: collections.deque[Any] = collections.deque()
        self.maxsize = maxsize
        self.stop_event = threading.Event()
        self.done_event = threading.Event()
        self.finished = False
        self.waiting = False
        self.started = False
        self.cleaned_up = False
        self.error_holder: list[BaseException] = []
        self.owner_conn = owner_conn
        self.thread: threading.Thread | None = None

    def cancel_and_wait(self) -> None:
        with self.cond:
            self.stop_event.set()
            self.buf.clear()
            self.cond.notify_all()
        if self.started:
            self.done_event.wait()
            if self.thread is not None and self.thread.is_alive():
                self.thread.join()
        self.unregister()

    def unregister(self) -> None:
        if not self.cleaned_up:
            self.cleaned_up = True
            if self.owner_conn is not None:
                self.owner_conn._unregister_stream(self.cancel_and_wait)


class _AsyncRowStream:
    """Async iterator for SQL rows with prompt cancellation on early break."""

    __slots__ = (
        "_native_exec",
        "_query",
        "_as_type",
        "_options",
        "_registry",
        "_state",
        "_loop",
        "_notify_event",
    )

    def __init__(
        self,
        native_exec: Any,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None,
        options: _native.QueryOptions | None,
        registry: AdapterRegistry,
        owner_conn: Any = None,
        maxsize: int = 64,
    ) -> None:
        self._native_exec = native_exec
        self._query = q
        self._as_type = as_type
        self._options = options
        self._registry = registry
        self._state = _AsyncStreamState(
            maxsize=maxsize, owner_conn=owner_conn
        )
        self._loop: asyncio.AbstractEventLoop | None = None
        self._notify_event: asyncio.Event | None = None

    def _start(self) -> None:
        state = self._state
        if state.started:
            return
        loop = asyncio.get_running_loop()
        notify_event = asyncio.Event()
        self._loop = loop
        self._notify_event = notify_event
        state.started = True
        if state.owner_conn is not None:
            state.owner_conn._register_stream(state.cancel_and_wait)

        native_exec = self._native_exec
        q = self._query
        as_type = self._as_type
        options = self._options
        registry = self._registry

        def wake_consumer() -> None:
            try:
                loop.call_soon_threadsafe(notify_event.set)
            except RuntimeError:
                pass

        def producer() -> None:
            try:

                def on_row(native_row: _native.SqlRow) -> bool:
                    if state.stop_event.is_set():
                        return False
                    row_obj = Row(native_row, registry=registry)
                    item = (
                        row_obj
                        if as_type is None
                        else row_obj.as_type(as_type, registry=registry)
                    )
                    should_wake = False
                    with state.cond:
                        while (
                            len(state.buf) >= state.maxsize
                            and not state.stop_event.is_set()
                        ):
                            state.cond.wait(timeout=0.05)
                        if state.stop_event.is_set():
                            return False
                        state.buf.append(item)
                        if state.waiting:
                            state.waiting = False
                            should_wake = True
                    if should_wake:
                        wake_consumer()
                    return True

                native_exec.query_rows(
                    q, on_row, _to_native_query_options(options)
                )
            except BaseException as exc:
                state.error_holder.append(exc)
            finally:
                should_wake = False
                with state.cond:
                    state.finished = True
                    if state.waiting:
                        state.waiting = False
                        should_wake = True
                    state.cond.notify_all()
                if should_wake:
                    wake_consumer()
                state.done_event.set()

        thread = threading.Thread(target=producer, daemon=True)
        state.thread = thread
        thread.start()

    def __aiter__(self) -> _AsyncRowStream:
        return self

    async def __anext__(self) -> Any:
        state = self._state
        if not state.started:
            self._start()
        assert self._notify_event is not None
        while True:
            with state.cond:
                if state.buf:
                    item = state.buf.popleft()
                    if len(state.buf) < state.maxsize:
                        state.cond.notify()
                    return item
                if state.finished:
                    break
                state.waiting = True
                self._notify_event.clear()
            await self._notify_event.wait()

        if state.thread is not None and state.thread.is_alive():
            await asyncio.to_thread(state.thread.join)
        state.unregister()
        if state.error_holder:
            raise state.error_holder[0]
        raise StopAsyncIteration

    async def aclose(self) -> None:
        state = self._state
        with state.cond:
            state.stop_event.set()
            state.buf.clear()
            state.cond.notify_all()
        if state.started:
            await asyncio.to_thread(state.done_event.wait)
            if state.thread is not None and state.thread.is_alive():
                await asyncio.to_thread(state.thread.join)
        state.unregister()

    async def __aenter__(self) -> _AsyncRowStream:
        return self

    async def __aexit__(self, _exc_type: Any, _exc: Any, _tb: Any) -> None:
        await self.aclose()

    def __del__(self) -> None:
        state = self._state
        if state.started and not state.cleaned_up:
            state.cancel_and_wait()


def _stream_rows_async(
    native_exec: Any,
    q: _native.SqlQuery,
    *,
    as_type: type[Any] | None,
    options: _native.QueryOptions | None,
    registry: AdapterRegistry,
    owner_conn: Any = None,
) -> AsyncIterator[Any]:
    return _AsyncRowStream(
        native_exec,
        q,
        as_type=as_type,
        options=options,
        registry=registry,
        owner_conn=owner_conn,
    )


class _AsyncTransactionContext:
    """Async context manager that begins and finishes a SQL transaction."""

    __slots__ = ("_begin_fn", "_tx")

    def __init__(self, begin_fn: Callable[[], Transaction]) -> None:
        self._begin_fn = begin_fn
        self._tx: Transaction | None = None

    async def __aenter__(self) -> Transaction:
        self._tx = await asyncio.to_thread(self._begin_fn)
        return self._tx

    async def __aexit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        if self._tx is not None:
            await self._tx.__aexit__(exc_type, exc, tb)


class Transaction:
    """Pinned SQL transaction supporting both `with` and `async with`."""

    __slots__ = ("_native_tx", "_registry", "_owner_conn")

    def __init__(
        self,
        native_tx: Any,
        *,
        registry: AdapterRegistry,
        owner_conn: Any = None,
    ) -> None:
        self._native_tx = native_tx
        self._registry = registry
        self._owner_conn = owner_conn

    @property
    def dialect(self) -> _native.Dialect:
        return self._native_tx.dialect

    @property
    def capabilities(self) -> _native.BackendCapabilities:
        return self._native_tx.capabilities

    @property
    def policy(self) -> _native.ExecutionPolicy:
        return self._native_tx.policy

    @property
    def active(self) -> bool:
        return self._native_tx.active

    def __enter__(self) -> Transaction:
        return self

    def __exit__(self, exc_type: Any, _exc: Any, _tb: Any) -> None:
        if not self._native_tx.active:
            return
        if exc_type is None:
            self._native_tx.commit()
        else:
            self._native_tx.rollback()

    async def __aenter__(self) -> Transaction:
        return self

    async def __aexit__(self, exc_type: Any, _exc: Any, _tb: Any) -> None:
        if not self._native_tx.active:
            return
        if exc_type is None:
            await asyncio.to_thread(self._native_tx.commit)
        else:
            await asyncio.to_thread(self._native_tx.rollback)

    def commit(self) -> None:
        self._native_tx.commit()

    def rollback(self) -> None:
        self._native_tx.rollback()

    async def acommit(self) -> None:
        await asyncio.to_thread(self._native_tx.commit)

    async def arollback(self) -> None:
        await asyncio.to_thread(self._native_tx.rollback)

    def savepoint(self, name: str) -> _SavepointGuard:
        return _SavepointGuard(self, name)

    def execute(
        self,
        q: _native.SqlQuery,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        return self._native_tx.execute(
            _require_sql_query(q), _to_native_query_options(options)
        )

    @overload
    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Row]: ...

    @overload
    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[T]: ...

    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_tx.query(
            _require_sql_query(q), _to_native_query_options(options)
        )
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    @overload
    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Row: ...

    @overload
    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> T: ...

    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        row = Row(
            self._native_tx.query_one(
                _require_sql_query(q), _to_native_query_options(options)
            ),
            registry=reg,
        )
        return (
            row
            if target_type is None
            else row.as_type(target_type, registry=reg)
        )

    @overload
    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Row | None: ...

    @overload
    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> T | None: ...

    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        native_row = self._native_tx.query_optional(
            _require_sql_query(q), _to_native_query_options(options)
        )
        if native_row is None:
            return None
        row = Row(native_row, registry=reg)
        return (
            row
            if target_type is None
            else row.as_type(target_type, registry=reg)
        )

    def stream_sync(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Iterator[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        return _stream_rows_sync(
            self._native_tx,
            _require_sql_query(q),
            as_type=target_type,
            options=options,
            registry=reg,
            owner_conn=self._owner_conn,
        )

    def stream(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> AsyncIterator[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        return _stream_rows_async(
            self._native_tx,
            _require_sql_query(q),
            as_type=target_type,
            options=options,
            registry=reg,
            owner_conn=self._owner_conn,
        )

    def astream(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> AsyncIterator[Any]:
        return self.stream(
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    def prepare(self, template_query: _native.SqlQuery) -> PreparedStatement:
        stmt = self._native_tx.prepare(_require_sql_query(template_query))
        return PreparedStatement(stmt, registry=self._registry)

    def select(
        self,
        spec: _native.SelectSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_tx.select(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def insert(
        self,
        spec: _native.InsertSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_tx.insert(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def update(
        self,
        spec: _native.UpdateSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_tx.update(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def delete(
        self,
        spec: _native.DeleteSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_tx.delete(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def apply_migration(
        self,
        op: Any,
        *,
        options: _native.QueryOptions | None = None,
    ) -> None:
        self._native_tx.apply_migration(op, _to_native_query_options(options))

    @property
    def extension(self) -> Any:
        return self._native_tx.extension()

    # Async helpers
    async def aexecute(
        self,
        q: _native.SqlQuery,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        return await asyncio.to_thread(self.execute, q, options=options)

    async def aquery(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        return await asyncio.to_thread(
            self.query,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aquery_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        return await asyncio.to_thread(
            self.query_one,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aquery_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        return await asyncio.to_thread(
            self.query_optional,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )


def SqliteOptions(
    path: str | Path = ":memory:",
    *,
    read_only: bool = False,
    create_if_missing: bool = True,
    uri: bool = False,
    wal_mode: bool = True,
    synchronous: _native.SqliteSynchronous = _native.SqliteSynchronous.NORMAL,
    foreign_keys: bool = True,
    temp_store_memory: bool = False,
    auto_vacuum_incremental: bool = False,
    page_size: int = 0,
    cache_size: int = 0,
    busy_retry_budget_seconds: float = 10.0,
    statement_cache_capacity: int = 128,
    max_sql_length: int = 1024 * 1024,
    max_blob_length: int = 64 * 1024 * 1024,
    vfs_name: str = "",
    policy: _native.ExecutionPolicy = (
        _native.ExecutionPolicy.ALLOW_PYTHON_TEMPLATES
    ),
    catalogue: _native.ApprovedCatalogue | None = None,
    allow_explicit_raw_sql: bool = False,
) -> _native.SqliteOptions:
    """Create validated SQLite options (default: ALLOW_PYTHON_TEMPLATES)."""
    return _native.SqliteOptions(
        path=str(path),
        read_only=read_only,
        create_if_missing=create_if_missing,
        uri=uri,
        wal_mode=wal_mode,
        synchronous=synchronous,
        foreign_keys=foreign_keys,
        temp_store_memory=temp_store_memory,
        auto_vacuum_incremental=auto_vacuum_incremental,
        page_size=page_size,
        cache_size=cache_size,
        busy_retry_budget_seconds=busy_retry_budget_seconds,
        statement_cache_capacity=statement_cache_capacity,
        max_sql_length=max_sql_length,
        max_blob_length=max_blob_length,
        vfs_name=vfs_name,
        policy=policy,
        catalogue=catalogue,
        allow_explicit_raw_sql=allow_explicit_raw_sql,
    )


class SqliteConnection:
    """Trusted SQLite connection backed by A11's vendored SQLite 3.50.4."""

    __slots__ = (
        "_native_conn",
        "_registry",
        "_active_streams",
        "_streams_lock",
    )

    def __init__(
        self,
        path_or_options: str | Path | _native.SqliteOptions = ":memory:",
        *,
        registry: AdapterRegistry | None = None,
        policy: _native.ExecutionPolicy | None = None,
        catalogue: _native.ApprovedCatalogue | None = None,
        wal_mode: bool | None = None,
        foreign_keys: bool | None = None,
        read_only: bool | None = None,
        busy_retry_budget_seconds: float | None = None,
        allow_explicit_raw_sql: bool | None = None,
    ) -> None:
        if isinstance(path_or_options, _native.SqliteOptions):
            opts = path_or_options
            if policy is not None:
                opts.policy = policy
            if catalogue is not None:
                opts.catalogue = catalogue
            if wal_mode is not None:
                opts.wal_mode = wal_mode
            if foreign_keys is not None:
                opts.foreign_keys = foreign_keys
            if read_only is not None:
                opts.read_only = read_only
            if busy_retry_budget_seconds is not None:
                opts.busy_retry_budget_seconds = busy_retry_budget_seconds
            if allow_explicit_raw_sql is not None:
                opts.allow_explicit_raw_sql = allow_explicit_raw_sql
        else:
            opts = SqliteOptions(
                path=path_or_options,
                policy=(
                    _native.ExecutionPolicy.ALLOW_PYTHON_TEMPLATES
                    if policy is None
                    else policy
                ),
                catalogue=catalogue,
                wal_mode=True if wal_mode is None else wal_mode,
                foreign_keys=True if foreign_keys is None else foreign_keys,
                read_only=False if read_only is None else read_only,
                busy_retry_budget_seconds=(
                    10.0
                    if busy_retry_budget_seconds is None
                    else busy_retry_budget_seconds
                ),
                allow_explicit_raw_sql=(
                    False
                    if allow_explicit_raw_sql is None
                    else allow_explicit_raw_sql
                ),
            )
        self._native_conn = _native.SqliteConnection.open(opts)
        self._registry = DEFAULT_REGISTRY if registry is None else registry
        self._active_streams: list[Any] = []
        self._streams_lock = threading.Lock()

    def _register_stream(self, cancel_fn: Any) -> None:
        with self._streams_lock:
            self._active_streams.append(cancel_fn)

    def _unregister_stream(self, cancel_fn: Any) -> None:
        with self._streams_lock:
            try:
                self._active_streams.remove(cancel_fn)
            except ValueError:
                pass

    def _drain_active_streams(self) -> None:
        with self._streams_lock:
            callbacks = list(self._active_streams)
            self._active_streams.clear()
        for cancel_fn in callbacks:
            cancel_fn()

    @classmethod
    def open(
        cls,
        path_or_options: str | Path | _native.SqliteOptions = ":memory:",
        **kwargs: Any,
    ) -> SqliteConnection:
        return cls(path_or_options, **kwargs)

    @property
    def dialect(self) -> _native.Dialect:
        return self._native_conn.dialect

    @property
    def capabilities(self) -> _native.BackendCapabilities:
        return self._native_conn.capabilities

    @property
    def policy(self) -> _native.ExecutionPolicy:
        return self._native_conn.policy

    @property
    def is_open(self) -> bool:
        return self._native_conn.is_open

    @property
    def in_transaction(self) -> bool:
        return self._native_conn.in_transaction

    @property
    def registry(self) -> AdapterRegistry:
        return self._registry

    def __enter__(self) -> SqliteConnection:
        return self

    def __exit__(self, _exc_type: Any, _exc: Any, _tb: Any) -> None:
        self.close()

    async def __aenter__(self) -> SqliteConnection:
        return self

    async def __aexit__(self, _exc_type: Any, _exc: Any, _tb: Any) -> None:
        await self.aclose()

    def ping(self) -> None:
        self._native_conn.ping()

    async def aping(self) -> None:
        await asyncio.to_thread(self._native_conn.ping)

    def close(self) -> None:
        self._drain_active_streams()
        self._native_conn.close()

    async def aclose(self) -> None:
        await asyncio.to_thread(self.close)

    def transaction(
        self,
        *,
        mode: _native.SqliteTxMode = _native.SqliteTxMode.IMMEDIATE,
        read_only: bool = False,
        isolation: _native.TxIsolation = _native.TxIsolation.READ_COMMITTED,
    ) -> Transaction:
        tx_opts = _native.TxOptions(
            isolation=isolation, read_only=read_only, sqlite_mode=mode
        )
        return Transaction(
            self._native_conn.begin(tx_opts),
            registry=self._registry,
            owner_conn=self,
        )

    def atransaction(
        self,
        *,
        mode: _native.SqliteTxMode = _native.SqliteTxMode.IMMEDIATE,
        read_only: bool = False,
        isolation: _native.TxIsolation = _native.TxIsolation.READ_COMMITTED,
    ) -> _AsyncTransactionContext:
        return _AsyncTransactionContext(
            lambda: self.transaction(
                mode=mode, read_only=read_only, isolation=isolation
            )
        )

    def execute(
        self,
        q: _native.SqlQuery,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        return self._native_conn.execute(
            _require_sql_query(q), _to_native_query_options(options)
        )

    @overload
    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Row]: ...

    @overload
    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[T]: ...

    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_conn.query(
            _require_sql_query(q), _to_native_query_options(options)
        )
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    @overload
    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Row: ...

    @overload
    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> T: ...

    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        row = Row(
            self._native_conn.query_one(
                _require_sql_query(q), _to_native_query_options(options)
            ),
            registry=reg,
        )
        return (
            row
            if target_type is None
            else row.as_type(target_type, registry=reg)
        )

    @overload
    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Row | None: ...

    @overload
    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> T | None: ...

    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        native_row = self._native_conn.query_optional(
            _require_sql_query(q), _to_native_query_options(options)
        )
        if native_row is None:
            return None
        row = Row(native_row, registry=reg)
        return (
            row
            if target_type is None
            else row.as_type(target_type, registry=reg)
        )

    def stream_sync(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Iterator[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        return _stream_rows_sync(
            self._native_conn,
            _require_sql_query(q),
            as_type=target_type,
            options=options,
            registry=reg,
            owner_conn=self,
        )

    def stream(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> AsyncIterator[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        return _stream_rows_async(
            self._native_conn,
            _require_sql_query(q),
            as_type=target_type,
            options=options,
            registry=reg,
            owner_conn=self,
        )

    def astream(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> AsyncIterator[Any]:
        return self.stream(
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    def prepare(self, template_query: _native.SqlQuery) -> PreparedStatement:
        stmt = self._native_conn.prepare(_require_sql_query(template_query))
        return PreparedStatement(stmt, registry=self._registry)

    def select(
        self,
        spec: _native.SelectSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_conn.select(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def insert(
        self,
        spec: _native.InsertSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_conn.insert(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def update(
        self,
        spec: _native.UpdateSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_conn.update(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def delete(
        self,
        spec: _native.DeleteSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_conn.delete(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def apply_migration(
        self,
        op: Any,
        *,
        options: _native.QueryOptions | None = None,
    ) -> None:
        self._native_conn.apply_migration(op, _to_native_query_options(options))

    def query_raw(
        self,
        raw: _native.ExplicitRawSql,
        *,
        options: _native.QueryOptions | None = None,
    ) -> ResultSet[Row]:
        if not isinstance(raw, _native.ExplicitRawSql):
            raise TypeError("query_raw() requires a11.sql.ExplicitRawSql")
        rs = self._native_conn.query_raw(raw, _to_native_query_options(options))
        return ResultSet.from_native(rs, registry=self._registry)

    def execute_raw(
        self,
        raw: _native.ExplicitRawSql,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        if not isinstance(raw, _native.ExplicitRawSql):
            raise TypeError("execute_raw() requires a11.sql.ExplicitRawSql")
        return self._native_conn.execute_raw(
            raw, _to_native_query_options(options)
        )

    # ---- Typed SQLite-only extensions ----

    @property
    def extension(self) -> _native.SqliteExtension:
        return self._native_conn.extension()

    def open_blob(
        self,
        table_name: str,
        column_name: str,
        rowid: int,
        *,
        read_write: bool = False,
        db_name: str = "main",
    ) -> _native.SqliteBlob:
        return self._native_conn.extension().open_blob(
            table_name,
            column_name,
            rowid,
            read_write=read_write,
            db_name=db_name,
        )

    def create_fts5_table(
        self,
        table_name: str,
        columns: Sequence[str],
        *,
        if_not_exists: bool = True,
    ) -> None:
        self._native_conn.extension().create_fts5_table(
            table_name, list(columns), if_not_exists=if_not_exists
        )

    def wal_checkpoint(
        self,
        mode: _native.SqliteCheckpointMode = (
            _native.SqliteCheckpointMode.TRUNCATE
        ),
    ) -> _native.SqliteCheckpointResult:
        return self._native_conn.extension().wal_checkpoint(mode)

    @property
    def user_version(self) -> int:
        return self._native_conn.extension().query_user_version()

    @user_version.setter
    def user_version(self, version: int) -> None:
        self._native_conn.extension().set_user_version(version)

    def last_insert_row_id(self) -> int:
        return self._native_conn.extension().last_insert_row_id()

    # ---- Async execution helpers ----

    async def aexecute(
        self,
        q: _native.SqlQuery,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        return await asyncio.to_thread(self.execute, q, options=options)

    async def aquery(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        return await asyncio.to_thread(
            self.query,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aquery_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        return await asyncio.to_thread(
            self.query_one,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aquery_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        return await asyncio.to_thread(
            self.query_optional,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aprepare(
        self, template_query: _native.SqlQuery
    ) -> PreparedStatement:
        return await asyncio.to_thread(self.prepare, template_query)


PgCopyFormat = getattr(_native, "PgCopyFormat", None)
PgTextArray = getattr(_native, "PgTextArray", None)
PostgresExtension = getattr(_native, "PostgresExtension", None)


def PostgresOptions(
    *,
    host: str = "127.0.0.1",
    port: int = 5432,
    user: str = "postgres",
    password: str = "",
    database: str = "postgres",
    schema: str = "",
    application_name: str = "a11-sql",
    ssl_mode: str = "",
    connect_timeout_ms: int = 10000,
    io_timeout_ms: int = 10000,
    pool_size: int = 6,
    max_pipeline_depth: int = 16,
    io_loops: int = 1,
    use_shared_uv_loop: bool = True,
    statement_cache_capacity: int = 256,
    policy: _native.ExecutionPolicy = (
        _native.ExecutionPolicy.ALLOW_PYTHON_TEMPLATES
    ),
    catalogue: _native.ApprovedCatalogue | None = None,
    allow_explicit_raw_sql: bool = False,
) -> Any:
    """Create validated PostgreSQL options (default: ALLOW_PYTHON_TEMPLATES)."""
    _require_postgres()
    return _native.PostgresOptions(
        host=host,
        port=port,
        user=user,
        password=password,
        database=database,
        schema=schema,
        application_name=application_name,
        ssl_mode=ssl_mode,
        connect_timeout_ms=connect_timeout_ms,
        io_timeout_ms=io_timeout_ms,
        pool_size=pool_size,
        max_pipeline_depth=max_pipeline_depth,
        io_loops=io_loops,
        use_shared_uv_loop=use_shared_uv_loop,
        statement_cache_capacity=statement_cache_capacity,
        policy=policy,
        catalogue=catalogue,
        allow_explicit_raw_sql=allow_explicit_raw_sql,
    )


class PostgresPool:
    """Trusted native PostgreSQL pool backed by A11's PGWire v3 engine."""

    __slots__ = (
        "_native_pool",
        "_registry",
        "_active_streams",
        "_streams_lock",
    )

    def __init__(
        self,
        options: Any = None,
        *,
        host: str = "127.0.0.1",
        port: int = 5432,
        user: str = "postgres",
        password: str = "",
        database: str = "postgres",
        schema: str = "",
        application_name: str = "a11-sql",
        ssl_mode: str = "",
        connect_timeout_ms: int = 10000,
        io_timeout_ms: int = 10000,
        pool_size: int = 6,
        max_pipeline_depth: int = 16,
        io_loops: int = 1,
        use_shared_uv_loop: bool = True,
        statement_cache_capacity: int = 256,
        policy: _native.ExecutionPolicy | None = None,
        catalogue: _native.ApprovedCatalogue | None = None,
        allow_explicit_raw_sql: bool | None = None,
        registry: AdapterRegistry | None = None,
    ) -> None:
        _require_postgres()
        if options is not None and isinstance(options, _native.PostgresOptions):
            opts = options
            if policy is not None:
                opts.policy = policy
            if catalogue is not None:
                opts.catalogue = catalogue
            if allow_explicit_raw_sql is not None:
                opts.allow_explicit_raw_sql = allow_explicit_raw_sql
        elif options is None:
            opts = PostgresOptions(
                host=host,
                port=port,
                user=user,
                password=password,
                database=database,
                schema=schema,
                application_name=application_name,
                ssl_mode=ssl_mode,
                connect_timeout_ms=connect_timeout_ms,
                io_timeout_ms=io_timeout_ms,
                pool_size=pool_size,
                max_pipeline_depth=max_pipeline_depth,
                io_loops=io_loops,
                use_shared_uv_loop=use_shared_uv_loop,
                statement_cache_capacity=statement_cache_capacity,
                policy=(
                    _native.ExecutionPolicy.ALLOW_PYTHON_TEMPLATES
                    if policy is None
                    else policy
                ),
                catalogue=catalogue,
                allow_explicit_raw_sql=(
                    False
                    if allow_explicit_raw_sql is None
                    else allow_explicit_raw_sql
                ),
            )
        else:
            raise TypeError(
                "Expected PostgresOptions or None, got "
                f"{type(options).__name__!r}"
            )
        self._native_pool = _native.PostgresPool.open(opts)
        self._registry = DEFAULT_REGISTRY if registry is None else registry
        self._active_streams: list[Any] = []
        self._streams_lock = threading.Lock()

    def _register_stream(self, cancel_fn: Any) -> None:
        with self._streams_lock:
            self._active_streams.append(cancel_fn)

    def _unregister_stream(self, cancel_fn: Any) -> None:
        with self._streams_lock:
            try:
                self._active_streams.remove(cancel_fn)
            except ValueError:
                pass

    def _drain_active_streams(self) -> None:
        with self._streams_lock:
            callbacks = list(self._active_streams)
            self._active_streams.clear()
        for cancel_fn in callbacks:
            cancel_fn()

    @classmethod
    def open(cls, options: Any = None, **kwargs: Any) -> PostgresPool:
        return cls(options, **kwargs)

    @property
    def dialect(self) -> _native.Dialect:
        return self._native_pool.dialect

    @property
    def capabilities(self) -> _native.BackendCapabilities:
        return self._native_pool.capabilities

    @property
    def policy(self) -> _native.ExecutionPolicy:
        return self._native_pool.policy

    @property
    def registry(self) -> AdapterRegistry:
        return self._registry

    def __enter__(self) -> PostgresPool:
        return self

    def __exit__(self, _exc_type: Any, _exc: Any, _tb: Any) -> None:
        self.close()

    async def __aenter__(self) -> PostgresPool:
        return self

    async def __aexit__(self, _exc_type: Any, _exc: Any, _tb: Any) -> None:
        await self.aclose()

    def prewarm(self, count: int = 4) -> None:
        self._native_pool.prewarm(count)

    def ping(self) -> None:
        self._native_pool.ping()

    async def aping(self) -> None:
        await asyncio.to_thread(self._native_pool.ping)

    def close(self) -> None:
        self._drain_active_streams()
        self._native_pool.close()

    async def aclose(self) -> None:
        await asyncio.to_thread(self.close)

    def transaction(
        self,
        *,
        read_only: bool = False,
        isolation: _native.TxIsolation = _native.TxIsolation.READ_COMMITTED,
    ) -> Transaction:
        tx_opts = _native.TxOptions(isolation=isolation, read_only=read_only)
        return Transaction(
            self._native_pool.begin(tx_opts),
            registry=self._registry,
            owner_conn=self,
        )

    def atransaction(
        self,
        *,
        read_only: bool = False,
        isolation: _native.TxIsolation = _native.TxIsolation.READ_COMMITTED,
    ) -> _AsyncTransactionContext:
        return _AsyncTransactionContext(
            lambda: self.transaction(read_only=read_only, isolation=isolation)
        )

    def execute(
        self,
        q: _native.SqlQuery,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        return self._native_pool.execute(
            _require_sql_query(q), _to_native_query_options(options)
        )

    @overload
    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Row]: ...

    @overload
    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[T]: ...

    def query(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_pool.query(
            _require_sql_query(q), _to_native_query_options(options)
        )
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    @overload
    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Row: ...

    @overload
    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> T: ...

    def query_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        row = Row(
            self._native_pool.query_one(
                _require_sql_query(q), _to_native_query_options(options)
            ),
            registry=reg,
        )
        return (
            row
            if target_type is None
            else row.as_type(target_type, registry=reg)
        )

    @overload
    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Row | None: ...

    @overload
    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[T],
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> T | None: ...

    def query_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        native_row = self._native_pool.query_optional(
            _require_sql_query(q), _to_native_query_options(options)
        )
        if native_row is None:
            return None
        row = Row(native_row, registry=reg)
        return (
            row
            if target_type is None
            else row.as_type(target_type, registry=reg)
        )

    def stream_sync(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Iterator[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        return _stream_rows_sync(
            self._native_pool,
            _require_sql_query(q),
            as_type=target_type,
            options=options,
            registry=reg,
            owner_conn=self,
        )

    def stream(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> AsyncIterator[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        return _stream_rows_async(
            self._native_pool,
            _require_sql_query(q),
            as_type=target_type,
            options=options,
            registry=reg,
            owner_conn=self,
        )

    def astream(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> AsyncIterator[Any]:
        return self.stream(
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    def prepare(self, template_query: _native.SqlQuery) -> PreparedStatement:
        stmt = self._native_pool.prepare(_require_sql_query(template_query))
        return PreparedStatement(stmt, registry=self._registry)

    def select(
        self,
        spec: _native.SelectSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_pool.select(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def insert(
        self,
        spec: _native.InsertSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_pool.insert(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def update(
        self,
        spec: _native.UpdateSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_pool.update(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def delete(
        self,
        spec: _native.DeleteSpec,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        target_type = _resolve_row_type(as_type, row_type)
        reg = self._registry if registry is None else registry
        rs = self._native_pool.delete(spec, _to_native_query_options(options))
        return ResultSet.from_native(rs, as_type=target_type, registry=reg)

    def apply_migration(
        self,
        op: Any,
        *,
        options: _native.QueryOptions | None = None,
    ) -> None:
        self._native_pool.apply_migration(op, _to_native_query_options(options))

    def query_raw(
        self,
        raw: _native.ExplicitRawSql,
        *,
        options: _native.QueryOptions | None = None,
    ) -> ResultSet[Row]:
        if not isinstance(raw, _native.ExplicitRawSql):
            raise TypeError("query_raw() requires a11.sql.ExplicitRawSql")
        rs = self._native_pool.query_raw(raw, _to_native_query_options(options))
        return ResultSet.from_native(rs, registry=self._registry)

    def execute_raw(
        self,
        raw: _native.ExplicitRawSql,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        if not isinstance(raw, _native.ExplicitRawSql):
            raise TypeError("execute_raw() requires a11.sql.ExplicitRawSql")
        return self._native_pool.execute_raw(
            raw, _to_native_query_options(options)
        )

    @property
    def extension(self) -> Any:
        return self._native_pool.extension()

    # ---- Async execution helpers ----

    async def aexecute(
        self,
        q: _native.SqlQuery,
        *,
        options: _native.QueryOptions | None = None,
    ) -> int:
        return await asyncio.to_thread(self.execute, q, options=options)

    async def aquery(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        return await asyncio.to_thread(
            self.query,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aquery_one(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        return await asyncio.to_thread(
            self.query_one,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aquery_optional(
        self,
        q: _native.SqlQuery,
        *,
        as_type: type[Any] | None = None,
        row_type: type[Any] | None = None,
        options: _native.QueryOptions | None = None,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        return await asyncio.to_thread(
            self.query_optional,
            q,
            as_type=as_type,
            row_type=row_type,
            options=options,
            registry=registry,
        )

    async def aprepare(
        self, template_query: _native.SqlQuery
    ) -> PreparedStatement:
        return await asyncio.to_thread(self.prepare, template_query)
