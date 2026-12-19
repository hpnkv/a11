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

from __future__ import annotations

import asyncio
import json
import os
import subprocess
import sys

import pytest

from a11 import _native


_PROBE_SCRIPT = r"""
import os
import sys

def report():
    is_tty = int(sys.stdin.isatty() and sys.stdout.isatty())
    size = os.get_terminal_size(sys.stdout.fileno())
    print(f"SIZE:{size.columns}x{size.lines} TTY:{is_tty}", flush=True)

report()
for raw in sys.stdin:
    line = raw.strip()
    if line == "size":
        report()
    elif line.startswith("echo "):
        print("ECHO:" + line[5:], flush=True)
    elif line == "quit":
        sys.exit(7)
"""


async def _read_until(
    terminal: _native._Terminal, buffer: bytearray, marker: bytes
) -> bytes:
    while marker not in buffer:
        chunk = await asyncio.wait_for(terminal.read(), timeout=10.0)
        assert chunk, f"Terminal EOF before {marker!r}; got {bytes(buffer)!r}"
        buffer.extend(chunk)
    return bytes(buffer)


@pytest.mark.asyncio
async def test_native_terminal_interactive_resize_and_exit():
    terminal = await _native._Terminal.start(
        sys.executable,
        ["-u", "-c", _PROBE_SCRIPT],
        columns=96,
        rows=28,
    )
    assert terminal.pid > 0
    buf = bytearray()
    await _read_until(terminal, buf, b"SIZE:96x28 TTY:1")

    terminal.resize(120, 42)
    await terminal.write(b"size\r\n")
    await _read_until(terminal, buf, b"SIZE:120x42 TTY:1")

    await terminal.write(b"echo hello-terminal\r\n")
    await _read_until(terminal, buf, b"ECHO:hello-terminal")

    await terminal.write(b"quit\r\n")
    # Drain to EOF before calling wait() to verify ConPTY/PTY closes cleanly.
    while True:
        chunk = await asyncio.wait_for(terminal.read(), timeout=10.0)
        if not chunk:
            break
        buf.extend(chunk)

    exit_info = await asyncio.wait_for(terminal.wait(), timeout=10.0)
    assert exit_info.code == 7
    assert exit_info.signal == 0


@pytest.mark.asyncio
async def test_native_terminal_rejects_invalid_size_and_overlapping_read():
    with pytest.raises(Exception):
        await _native._Terminal.start(
            sys.executable, ["-c", "pass"], columns=0, rows=24
        )

    terminal = await _native._Terminal.start(
        sys.executable, ["-c", "import time; time.sleep(30)"]
    )
    first_read = terminal.read()
    with pytest.raises(Exception):
        await terminal.read()
    with pytest.raises(Exception):
        terminal.resize(0, 10)
    terminal.signal(9)
    exit_info = await asyncio.wait_for(terminal.wait(), timeout=10.0)
    assert exit_info.signal == 9
    assert exit_info.code == 128 + 9
    try:
        await asyncio.wait_for(first_read, timeout=10.0)
    except Exception:
        pass


def test_spawn_terminal_flow_action_runs_interactive_and_resizes(tmp_path):
    captured = tmp_path / "captured.bin"
    source = (
        "flow {\n"
        f"  t = run spawn_terminal(program: {json.dumps(sys.executable)}, "
        f"arguments: {json.dumps(['-u', '-c', _PROBE_SCRIPT])}, "
        'options: {"columns": 90, "rows": 25})\n'
        '  {"command": "resize", "columns": 110, "rows": 35}'
        " -> t.control_events\n"
        '  "size\\r\\nquit\\r\\n" -> t.stdin\n'
        f"  w = run write_file(path: {json.dumps(str(captured))})\n"
        "  t.output -> w.content\n"
        "  if t.exit_code != 7 { fail internal \"unexpected exit_code\" }\n"
        "}"
    )
    result = _native.flow.run_program(
        source,
        allow_run=True,
        allow_write=True,
        unrestricted=True,
        standard_streams=False,
    )
    assert result["exit_code"] == 0, result
    raw_output = captured.read_bytes()
    assert b"TTY:1" in raw_output, raw_output
    assert (
        b"SIZE:90x25 TTY:1" in raw_output or b"SIZE:110x35 TTY:1" in raw_output
    ), raw_output


def test_interpreter_exit_after_native_terminal_use():
    script = r"""
import asyncio
import sys
from a11 import _native

async def main():
    term = await _native._Terminal.start(
        sys.executable, ["-c", "import time; time.sleep(30)"]
    )
    assert term.pid > 0

asyncio.run(main())
print("finished", flush=True)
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
