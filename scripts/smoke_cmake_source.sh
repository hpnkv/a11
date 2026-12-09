#!/usr/bin/env bash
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

set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/a11-source-smoke.XXXXXX")
trap 'rm -rf "${work}"' EXIT
cmake -S "${root}/cpp/tests/source_smoke" -B "${work}/build" -G Ninja "$@"
cmake --build "${work}/build" --target a11_source_smoke --parallel 8
ctest --test-dir "${work}/build" --output-on-failure
python3 - "${work}/build" <<'PYTHON'
from pathlib import Path
import subprocess
import sys
import time

build = Path(sys.argv[1])
archive = Path((build / "a11-core-path.txt").read_text())
library = next(build.glob("libconsumer.*"))
executable = build / "a11_source_smoke"
artifacts = (archive, library, executable)
before = [path.stat().st_mtime_ns for path in artifacts]
time.sleep(1)
with (build / "uuid.cc").open("a") as source:
    source.write("\n")
command = ["cmake", "--build", str(build), "--target", "a11_source_smoke"]
subprocess.run(command, check=True)
after = [path.stat().st_mtime_ns for path in artifacts]
assert all(new > old for new, old in zip(after, before)), (before, after)
subprocess.run(command, check=True)
assert [path.stat().st_mtime_ns for path in artifacts] == after
subprocess.run(["ctest", "--test-dir", str(build), "--output-on-failure"], check=True)
PYTHON
