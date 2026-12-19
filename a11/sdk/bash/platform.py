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

"""Find the native Bash toolchain, including Git for Windows."""

import os
from pathlib import Path
import shutil


def posix_executable(requested: str) -> str:
    """Resolve Bash and fixed POSIX file tools from the native Git toolchain."""
    if os.name != "nt" or requested not in {"bash", "find", "grep"}:
        return requested
    # Git's public PATH entry is cmd/, while Bash and its MSYS runtime live
    # beside it. Prefer this native toolchain over the System32 WSL launcher.
    git = shutil.which("git")
    if git:
        for root in tuple(Path(git).parents)[:3]:
            for relative in (
                f"usr/bin/{requested}.exe",
                f"bin/{requested}.exe",
            ):
                candidate = root / relative
                if candidate.is_file():
                    return str(candidate)
    found = shutil.which(requested)
    if (
        found
        and Path(found).parent != Path(os.environ["SYSTEMROOT"]) / "System32"
    ):
        return found
    raise FileNotFoundError(
        f"Install Git for Windows to provide native {requested}."
    )


def bash_executable(requested: str = "bash") -> str:
    if requested != "bash":
        return requested
    return posix_executable(requested)
