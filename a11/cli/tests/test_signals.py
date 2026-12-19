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
import signal

import pytest

from a11.cli.signals import stop_on_signals


@pytest.mark.parametrize(
    "number",
    [signal.SIGINT, signal.SIGTERM]
    + ([signal.SIGBREAK] if hasattr(signal, "SIGBREAK") else []),
)
@pytest.mark.asyncio
async def test_native_signal_wakes_the_serving_loop(number):
    with stop_on_signals() as stop:
        signal.raise_signal(number)
        await asyncio.wait_for(stop.wait(), 1)
