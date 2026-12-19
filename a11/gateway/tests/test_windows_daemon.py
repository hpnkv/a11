"""Windows daemon identity and process-tree ownership at failure boundaries."""

from __future__ import annotations

import json
import ctypes
import os
import pathlib
import subprocess
import sys
import textwrap

import pytest

from a11.gateway import daemon

pytestmark = pytest.mark.skipif(os.name != "nt", reason="Windows kernel jobs")


def test_ready_state_is_readable_while_atomic_rename_handle_is_open(
    tmp_path, monkeypatch
):
    from a11._windows_process import _api

    monkeypatch.setenv("XDG_RUNTIME_DIR", str(tmp_path))
    directory = daemon.runtime_dir()
    directory.mkdir(parents=True)
    temporary = directory / "state.tmp"
    payload = {"pid": os.getpid(), "start_token": "published"}
    temporary.write_text(json.dumps(payload), encoding="utf-8")
    # AtomicFile publishes before closing its DELETE-access rename handle.
    handle = _api.CreateFileW(str(temporary), 0x10000, 7, None, 3, 0, None)
    assert handle != ctypes.c_void_p(-1).value, ctypes.get_last_error()
    try:
        temporary.replace(daemon.state_file())
        assert daemon._read_state() == payload
    finally:
        _api.CloseHandle(handle)


def _terminated(record: dict) -> None:
    from a11._windows_process import ProcessHandle

    try:
        process = ProcessHandle(record["pid"])
    except ProcessLookupError:
        return
    with process:
        if process.creation_time != record["creation_time"]:
            return
        assert process.wait(5), record


@pytest.mark.parametrize("publish_ready", [False, True])
def test_start_timeout_and_forced_stop_clean_up_descendants(
    tmp_path, monkeypatch, publish_ready
):
    monkeypatch.setenv("XDG_RUNTIME_DIR", str(tmp_path))
    monkeypatch.setattr(daemon, "START_TIMEOUT_SECONDS", 2)
    directory = daemon.runtime_dir()
    directory.mkdir(parents=True)
    evidence = directory / "started.json"
    script = directory / "child.py"
    script.write_text(
        textwrap.dedent("""
            import json
            import os
            from pathlib import Path
            import signal
            import subprocess
            import sys
            import time
            from a11._windows_process import ProcessHandle

            signal.signal(signal.SIGBREAK, signal.SIG_IGN)
            child = subprocess.Popen(
                [sys.executable, '-u', '-c',
                 "import os,time; print(os.getpid(), flush=True); "
                 "time.sleep(120)"],
                stdout=subprocess.PIPE)
            descendant = int(child.stdout.readline())
            records = []
            for pid in (os.getpid(), descendant):
                with ProcessHandle(pid) as process:
                    records.append(dict(
                        pid=pid, creation_time=process.creation_time))
            Path(sys.argv[1]).write_text(json.dumps(records))
            if sys.argv[2] == 'ready':
                from a11.gateway import daemon
                from a11.gateway.config import GatewayConfig
                daemon.write_state(GatewayConfig(), [])
            time.sleep(120)
            """),
        encoding="utf-8",
    )
    token = "owned-launch-test"
    environment = dict(os.environ, A11_GATEWAY_START_TOKEN=token)
    environment["PYTHONPATH"] = os.pathsep.join(
        [
            str(pathlib.Path(daemon.__file__).parents[2]),
            environment.get("PYTHONPATH", ""),
        ]
    )
    command = [
        sys.executable,
        str(script),
        str(evidence),
        "ready" if publish_ready else "timeout",
    ]
    if publish_ready:
        started = daemon._spawn_windows(command, environment, token)
        try:
            assert started.running
        finally:
            daemon.stop(timeout=0.05)
    else:
        with pytest.raises(RuntimeError, match="did not start"):
            daemon._spawn_windows(command, environment, token)
    records = json.loads(evidence.read_text())
    assert len(records) == 2
    for record in records:
        _terminated(record)
    assert not daemon.status().running


def test_stale_creation_time_does_not_signal_a_reused_pid(
    tmp_path, monkeypatch
):
    from a11._windows_process import ProcessHandle

    monkeypatch.setenv("XDG_RUNTIME_DIR", str(tmp_path))
    child = subprocess.Popen(
        [
            sys.executable,
            "-u",
            "-c",
            "import sys; print('ready'); sys.stdin.read()",
        ],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
    )
    try:
        assert child.stdout.readline().rstrip(b"\r\n") == b"ready"
        with ProcessHandle(child.pid) as process:
            daemon.runtime_dir().mkdir(parents=True)
            daemon.state_file().write_text(
                json.dumps(
                    {
                        "pid": child.pid,
                        "creation_time": process.creation_time - 1,
                    }
                )
            )
        with pytest.raises(RuntimeError, match="no gateway is running"):
            daemon.stop()
        assert child.poll() is None
        assert not daemon.state_file().exists()
    finally:
        child.stdin.close()
        try:
            child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()
        child.stdout.close()
