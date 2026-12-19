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

"""Turning a termination signal into a clean shutdown, for serving commands."""

from __future__ import annotations

import asyncio
import contextlib
import signal
from collections.abc import Iterator


@contextlib.contextmanager
def stop_on_signals() -> Iterator[asyncio.Event]:
    """An event set by ``SIGINT``/``SIGTERM``, so a signal is a clean shutdown.

    Installing these matters for more than tidiness: the native runtime installs
    Abseil's failure-signal handler, which treats a plain ``SIGTERM`` as a crash
    and dumps a stack trace before the process dies with the server still
    listening. Handling the signal on the loop takes those two back, and the
    handlers are removed again on the way out so nothing outlives the command.

    It is also what makes ``a11 gateway stop`` work at all, since that sends
    SIGTERM and expects a clean exit.

    Yields:
        The event to await; it is set once either signal arrives.
    """
    loop = asyncio.get_running_loop()
    stop = asyncio.Event()
    installed: list[signal.Signals] = []
    fallback: dict[signal.Signals, object] = {}
    numbers = [signal.SIGINT, signal.SIGTERM]
    if hasattr(signal, "SIGBREAK"):
        numbers.append(signal.SIGBREAK)

    def stop_from_signal(number, frame):
        del number, frame
        loop.call_soon_threadsafe(stop.set)

    for number in numbers:
        try:
            loop.add_signal_handler(number, stop.set)
            installed.append(number)
        except NotImplementedError:
            # Windows' Proactor loop has no add_signal_handler. The CRT/Python
            # handler still runs on the main thread and can wake that loop.
            fallback[number] = signal.getsignal(number)
            signal.signal(number, stop_from_signal)
    try:
        yield stop
    finally:
        for number in installed:
            loop.remove_signal_handler(number)
        for number, previous in fallback.items():
            signal.signal(number, previous)


__all__ = ["stop_on_signals"]
