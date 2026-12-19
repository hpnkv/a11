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

import subprocess
import sys

import pytest


@pytest.mark.parametrize("resource", ["flow", "persistent-bash"])
def test_interpreter_exit_after_native_process_use(resource):
    if resource == "flow":
        script = r"""
import json
import sys
from a11 import _native
source = 'flow { p = run spawn_process(program: ' + json.dumps(sys.executable) + ', arguments: ["-c", "print(42)"]) }'
result = _native.flow.run_program(source, allow_run=True, unrestricted=True, standard_streams=False)
assert result['exit_code'] == 0, result
print('finished', flush=True)
"""
    else:
        script = r"""
import asyncio
from a11.sdk.bash.manager import ShellManager
manager = ShellManager()
async def main():
    await manager.start_shell(None)
asyncio.run(main())
print('finished', flush=True)
"""
    child = subprocess.run(
        [sys.executable, "-c", script],
        capture_output=True,
        text=True,
        timeout=15,
        check=False,
    )
    assert child.returncode == 0, child.stderr
    assert child.stdout.strip() == "finished"
