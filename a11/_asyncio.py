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

"""Private asyncio coordination used by the native extension."""

import asyncio
import warnings
from collections.abc import Awaitable, Callable
from typing import Any


def _resolve_event_loop() -> asyncio.AbstractEventLoop | None:
    """A loop native code may post work to, or ``None`` if there is none.

    Never creates one. Treat the deprecation warning from
    ``asyncio.get_event_loop`` as "no loop" because it indicates that asyncio
    would create a loop rather than return a running or explicitly set one.

    A closed loop is also reported as ``None`` because it cannot run posted
    work.
    """
    try:
        return asyncio.get_running_loop()
    except RuntimeError:
        pass
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", DeprecationWarning)
            loop = asyncio.get_event_loop_policy().get_event_loop()
    except (RuntimeError, DeprecationWarning):
        return None
    return None if loop.is_closed() else loop


_future_init = asyncio.Future.__init__
_future_cancel = asyncio.Future.cancel
_future_set_result = asyncio.Future.set_result
_future_set_exception = asyncio.Future.set_exception
_future_await = asyncio.Future.__await__
_future_done = asyncio.Future.done


class _NativeFuture(asyncio.Future[Any]):
    """Propagate cancellation before control returns to the caller."""

    __slots__ = ("_on_cancel", "_on_await")

    def __init__(self, loop, on_cancel: Callable[[], None]) -> None:
        _future_init(self, loop=loop)
        self._on_cancel: Callable[[], None] | None = on_cancel
        #: Runs once on the first await of an unresolved future. A writer can
        #: flush on the awaiting thread; admission-only writes use its pump.
        self._on_await: Any = None

    def cancel(self, msg: Any = None) -> bool:
        cancelled = _future_cancel(self, msg)
        if cancelled:
            on_cancel, self._on_cancel = self._on_cancel, None
            if on_cancel is not None:
                try:
                    on_cancel()
                except BaseException:
                    pass
        return cancelled

    def set_result(self, result: Any) -> None:
        self._on_cancel = None
        _future_set_result(self, result)

    def set_exception(self, exception: BaseException) -> None:
        self._on_cancel = None
        _future_set_exception(self, exception)


class _FlushingNativeFuture(_NativeFuture):
    """A native future that runs `_on_await` before anybody waits on it.

    A separate class, switched on per future by `_flush_before_awaiting`,
    rather than an override on `_NativeFuture`: `__await__` in Python replaces
    a C slot on the busiest path in the runtime, and only futures with a hook
    have anything to do there.

    It declares no slots of its own, which keeps the layout identical to the
    base and lets `__class__` be reassigned.
    """

    __slots__ = ()

    def __await__(self):
        on_await, self._on_await = self._on_await, None
        if on_await is not None and not _future_done(self):
            on_await()
        return _future_await(self)

    __iter__ = __await__


class _WriterFlushingNativeFuture(_NativeFuture):
    """Variant of `_FlushingNativeFuture` holding a writer directly."""

    __slots__ = ()

    def __await__(self):
        writer, self._on_await = self._on_await, None
        if writer is not None and not _future_done(self):
            writer.flush()
        return _future_await(self)

    __iter__ = __await__


class _NodeFlushingNativeFuture(_NativeFuture):
    """Variant of `_FlushingNativeFuture` holding an AsyncNode directly."""

    __slots__ = ()

    def __init__(
        self, loop, on_cancel: Callable[[], None], node: Any = None
    ) -> None:
        _future_init(self, loop=loop)
        self._on_cancel = on_cancel
        self._on_await = node

    def __await__(self):
        node, self._on_await = self._on_await, None
        if node is not None and not _future_done(self):
            node._flush_writer()
        return _future_await(self)

    __iter__ = __await__


def _flush_before_awaiting(
    future: asyncio.Future[Any], on_await: Callable[[], None]
) -> None:
    """Arrange for `on_await` to run when `future` is first awaited.

    For work the awaiting caller could do itself -- flushing a chunk store
    writer, say -- which should happen only when the caller waits for the
    result. A resolved future has nothing to wait for and is left alone.
    """
    if _future_done(future):
        return
    future.__class__ = _FlushingNativeFuture
    future._on_await = on_await


def _flush_writer_before_awaiting(
    future: asyncio.Future[Any], writer: Any
) -> None:
    """Arrange for `writer.flush()` to run when `future` is first awaited."""
    if _future_done(future):
        return
    future.__class__ = _WriterFlushingNativeFuture
    future._on_await = writer


def _flush_node_before_awaiting(
    future: asyncio.Future[Any], node: Any
) -> None:
    """Arrange for `node._flush_writer()` to run when `future` is first awaited."""
    if _future_done(future):
        return
    future.__class__ = _NodeFlushingNativeFuture
    future._on_await = node


def _create_native_future(
    loop: asyncio.AbstractEventLoop, on_cancel: Callable[[], None]
) -> asyncio.Future[Any]:
    return _NativeFuture(loop, on_cancel)


async def _await_lazy_future(factory: Callable[[], asyncio.Future[Any]]) -> Any:
    """Bind a native Future to the target loop when awaited via threadsafe scheduling."""

    return await factory()


async def _invoke_async(function: Callable[..., Awaitable[Any]], *args: Any):
    """Invoke a Python async override only after reaching its event loop."""

    return await function(*args)


async def _dispatch_session_message(message: Any, stream: Any, session: Any):
    """Default Python Session callback with dynamic method dispatch."""

    if message is not None:
        await session.dispatch_wire_message(message, origin_stream=stream)


def _wrap_async_callback(function: Callable[..., Awaitable[Any]]):
    """Return a real coroutine function around a native Future callback."""

    async def wrapped(*args: Any) -> Any:
        return await function(*args)

    return wrapped


def _complete_future(
    future: asyncio.Future[Any], value: Any, exception: BaseException | None
) -> None:
    if future.done():
        return
    if exception is None:
        future.set_result(value)
    else:
        future.set_exception(exception)


def _invoke_result_completion(
    loop: asyncio.AbstractEventLoop,
    completion: Callable[[Any, BaseException | None], None],
    value: Any,
    exc: BaseException | None,
) -> None:
    try:
        completion(value, exc)
    except BaseException as callback_exc:
        try:
            loop.call_soon_threadsafe(
                loop.call_exception_handler,
                {
                    "message": "A11 awaitable completion callback failed",
                    "exception": callback_exc,
                },
            )
        except RuntimeError:
            pass


async def _run_call_direct(
    loop: asyncio.AbstractEventLoop,
    function: Callable[..., Awaitable[Any]],
    args: tuple[Any, ...],
    completion: Callable[[Any, BaseException | None], None],
    cancel_flag: list[bool],
) -> None:
    """Invoke and await a Python async override on its running event loop.

    Checks ``cancel_flag[0]`` before calling ``function(*args)`` so a
    cancellation requested immediately after scheduling prevents the handler
    from starting even when the task was created directly on the loop thread.
    """
    if cancel_flag[0]:
        _invoke_result_completion(
            loop, completion, None, asyncio.CancelledError()
        )
        return
    try:
        value = await function(*args)
    except BaseException as exc:
        _invoke_result_completion(loop, completion, None, exc)
        return
    try:
        completion(value, None)
    except BaseException as callback_exc:
        try:
            loop.call_soon_threadsafe(
                loop.call_exception_handler,
                {
                    "message": "A11 awaitable completion callback failed",
                    "exception": callback_exc,
                },
            )
        except RuntimeError:
            pass


async def _run_awaitable_direct(
    loop: asyncio.AbstractEventLoop,
    awaitable: Awaitable[Any],
    completion: Callable[[asyncio.Future[Any]], None],
    cancel_flag: list[bool],
) -> None:
    """Await a Python awaitable on its running event loop and notify completion."""
    if cancel_flag[0]:
        if hasattr(awaitable, "close"):
            try:
                awaitable.close()
            except BaseException:
                pass
        failed = loop.create_future()
        failed.cancel()
        try:
            completion(failed)
        except BaseException as callback_exc:
            try:
                loop.call_soon_threadsafe(
                    loop.call_exception_handler,
                    {
                        "message": "A11 awaitable completion callback failed",
                        "exception": callback_exc,
                        "future": failed,
                    },
                )
            except RuntimeError:
                pass
        return
    outcome = loop.create_future()
    try:
        outcome.set_result(await awaitable)
    except BaseException as exc:
        outcome.set_exception(exc)
    try:
        completion(outcome)
    except BaseException as callback_exc:
        try:
            loop.call_soon_threadsafe(
                loop.call_exception_handler,
                {
                    "message": "A11 awaitable completion callback failed",
                    "exception": callback_exc,
                    "future": outcome,
                },
            )
        except RuntimeError:
            pass


def _schedule_awaitable_threadsafe(
    loop: asyncio.AbstractEventLoop,
    awaitable: Awaitable[Any],
    completion: Callable[[asyncio.Future[Any]], None],
) -> Callable[[], None]:
    """Schedule an awaitable from an A11 fiber or native worker thread.

    A completed Future is consumed on the calling thread. Other awaitables go
    through ``call_soon_threadsafe``, including when the caller happens to be on
    the loop's own thread. Starting a task directly would schedule its first
    step ahead of a cancellation posted afterwards, so `run()` immediately
    followed by `cancel()` would run the handler it was meant to stop; and
    applying that cancellation directly in turn re-enters native code that is
    already holding the lock it was cancelled from. The post is what orders the
    two and breaks that cycle.
    """

    task: asyncio.Future[Any] | None = None
    cancellation_requested = False

    def complete(completed: asyncio.Future[Any]) -> None:
        try:
            completion(completed)
        except BaseException as exc:
            loop.call_soon_threadsafe(
                loop.call_exception_handler,
                {
                    "message": "A11 awaitable completion callback failed",
                    "exception": exc,
                    "future": completed,
                },
            )

    if isinstance(awaitable, asyncio.Future) and awaitable.done():
        complete(awaitable)
        return lambda: None

    async def run() -> None:
        outcome = loop.create_future()
        try:
            outcome.set_result(await awaitable)
        except BaseException as exc:
            outcome.set_exception(exc)
        complete(outcome)

    def start() -> None:
        nonlocal task
        try:
            task = asyncio.ensure_future(run(), loop=loop)
        except BaseException as exc:
            failed = loop.create_future()
            failed.set_exception(exc)
            complete(failed)
            return
        if cancellation_requested:
            task.cancel()

    def cancel() -> None:
        def apply() -> None:
            nonlocal cancellation_requested
            cancellation_requested = True
            if task is not None:
                task.cancel()

        loop.call_soon_threadsafe(apply)

    loop.call_soon_threadsafe(start)
    return cancel


def _get_python_override_attribute(instance: Any, name: str) -> Any:
    """Read a Python descriptor without recursing into the native base."""

    for cls in type(instance).__mro__:
        if cls.__module__ == "a11._native":
            break
        descriptor = vars(cls).get(name)
        if descriptor is not None:
            return descriptor.__get__(instance, type(instance))
    raise NotImplementedError(f"{type(instance).__name__}.{name} is not set")
