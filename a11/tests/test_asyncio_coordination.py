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

import asyncio

import pytest

import a11
from a11 import net
from a11._asyncio import _schedule_awaitable_threadsafe
from a11.data.types import Chunk, NodeFragment, WireMessage
from a11.status import Status, StatusCode, StatusException


@pytest.mark.asyncio
async def test_completed_future_does_not_enter_the_event_loop() -> None:
    loop = asyncio.get_running_loop()
    ready = loop.create_future()
    ready.set_result(17)
    completed: list[int] = []

    _schedule_awaitable_threadsafe(
        loop, ready, lambda future: completed.append(future.result())
    )

    assert completed == [17]


@pytest.mark.asyncio
async def test_awaitable_completion_does_not_add_a_callback_turn() -> None:
    loop = asyncio.get_running_loop()
    completed: list[int] = []

    async def operation() -> int:
        return 23

    _schedule_awaitable_threadsafe(
        loop, operation(), lambda future: completed.append(future.result())
    )
    await asyncio.sleep(0)
    assert completed == []

    await asyncio.sleep(0)
    assert completed == [23]


@pytest.mark.asyncio
async def test_scheduled_awaitable_cancellation_completes_once() -> None:
    loop = asyncio.get_running_loop()
    started = asyncio.Event()
    completed: list[type[BaseException]] = []

    async def operation() -> None:
        started.set()
        await asyncio.Event().wait()

    def observe(future: asyncio.Future[None]) -> None:
        try:
            future.result()
        except BaseException as exc:
            completed.append(type(exc))

    cancel = _schedule_awaitable_threadsafe(loop, operation(), observe)
    await started.wait()
    cancel()
    for _ in range(4):
        await asyncio.sleep(0)
        if completed:
            break

    assert completed == [asyncio.CancelledError]


def test_session_and_service_done_events_are_lazy_outside_running_loop() -> (
    None
):
    session = a11.Session()
    service = a11.Service()

    session_done = session.done
    service_done = service.done
    assert not session_done.is_set()
    assert not service_done.is_set()
    assert session_done._future is None
    assert service_done._future is None

    async def finish() -> None:
        session.abort(Status(StatusCode.CANCELLED, "done"))
        service.stop_accepting()
        assert await asyncio.wait_for(session_done.wait(), timeout=5) is True
        assert await asyncio.wait_for(service_done.wait(), timeout=5) is True
        assert session_done.is_set()
        assert service_done.is_set()

    asyncio.run(finish())


@pytest.mark.asyncio
async def test_ready_native_future_uses_plain_asyncio_future() -> None:
    client, server = net.InProcessWireStream.create_pair()
    client_recv = net.WireStreamWithRecv(client)
    server_recv = net.WireStreamWithRecv(server)

    start_future = client_recv.start()
    accept_future = server_recv.accept()
    assert type(start_future) is asyncio.Future
    assert type(accept_future) is asyncio.Future
    assert start_future.done()
    assert accept_future.done()
    await start_future
    await accept_future

    client_recv.half_close()
    server_recv.half_close()
    assert await asyncio.wait_for(client_recv.receive(), timeout=5) is None
    assert await asyncio.wait_for(server_recv.receive(), timeout=5) is None


@pytest.mark.asyncio
async def test_cancelled_native_future_completes_cleanly() -> None:
    client, server = net.InProcessWireStream.create_pair()
    client_recv = net.WireStreamWithRecv(client)
    server_recv = net.WireStreamWithRecv(server)
    await client_recv.start()
    await server_recv.accept()

    pending = server_recv.receive()
    assert not pending.done()
    assert pending.cancel()
    with pytest.raises(asyncio.CancelledError):
        await pending

    message = WireMessage(
        node_fragments=[NodeFragment(id="n", data=Chunk(data=b"after-cancel"))]
    )
    client_recv.send(message)
    assert await asyncio.wait_for(server_recv.receive(), timeout=5) == message

    client_recv.half_close()
    server_recv.half_close()
    assert await asyncio.wait_for(server_recv.receive(), timeout=5) is None
    assert await asyncio.wait_for(client_recv.receive(), timeout=5) is None


@pytest.mark.asyncio
async def test_service_invalid_stream_mode_raises_with_gil_held() -> None:
    service = a11.Service()
    client, server = net.InProcessWireStream.create_pair()

    with pytest.raises(StatusException) as exc_info:
        service.start_stream_handler(client, "invalid-mode")
    assert exc_info.value.status.code == StatusCode.INVALID_ARGUMENT

    with pytest.raises(StatusException) as exc_info:
        service.add_stream_to_session("missing-session", server, "invalid-mode")
    assert exc_info.value.status.code == StatusCode.INVALID_ARGUMENT

    service.stop_accepting()
    await service.done.wait()

