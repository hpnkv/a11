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

from a11.sdk.llm_context.retention import _initialization_lock


@pytest.mark.parametrize("exit_inside", [False, True])
def test_initialization_lock_excludes_other_processes_and_releases(
    tmp_path, exit_inside
):
    path = tmp_path / "初始化.lock"
    script = """
import os
import sys
from pathlib import Path
from a11.sdk.llm_context.retention import _initialization_lock
print('ready', flush=True)
with Path(sys.argv[1]).open('a+b') as file:
    with _initialization_lock(file):
        print('locked', flush=True)
        if sys.argv[2] == 'exit':
            os._exit(0)
"""
    with path.open("a+b") as file:
        with _initialization_lock(file):
            child = subprocess.Popen(
                [
                    sys.executable,
                    "-c",
                    script,
                    str(path),
                    "exit" if exit_inside else "return",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                assert child.stdout.readline().strip() == "ready"
                with pytest.raises(subprocess.TimeoutExpired):
                    child.communicate(timeout=0.15)
            except BaseException:
                child.kill()
                child.communicate(timeout=10)
                raise
        try:
            output, errors = child.communicate(timeout=10)
            assert child.returncode == 0, errors
            assert output.strip() == "locked"
        finally:
            if child.poll() is None:
                child.kill()
                child.communicate(timeout=10)
        with _initialization_lock(file):
            pass
