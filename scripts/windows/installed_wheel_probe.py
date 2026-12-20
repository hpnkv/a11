#!/usr/bin/env python3
# Copyright 2026 The A11 Authors
# SPDX-License-Identifier: Apache-2.0

"""Run package contracts with every A11 implementation loaded from a wheel."""

from __future__ import annotations

import argparse
import ctypes
import importlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import sys
import time
import types


def process_metrics() -> dict[str, int]:
    from ctypes import wintypes

    class MemoryCounters(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("page_faults", wintypes.DWORD),
            ("peak_working_set", ctypes.c_size_t),
            ("working_set", ctypes.c_size_t),
            ("peak_paged_pool", ctypes.c_size_t),
            ("paged_pool", ctypes.c_size_t),
            ("peak_nonpaged_pool", ctypes.c_size_t),
            ("nonpaged_pool", ctypes.c_size_t),
            ("pagefile", ctypes.c_size_t),
            ("peak_pagefile", ctypes.c_size_t),
        ]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    process = kernel.GetCurrentProcess()
    psapi = ctypes.WinDLL("psapi", use_last_error=True)
    psapi.GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(MemoryCounters),
        wintypes.DWORD,
    ]
    psapi.GetProcessMemoryInfo.restype = wintypes.BOOL
    memory = MemoryCounters()
    memory.cb = ctypes.sizeof(memory)
    if not psapi.GetProcessMemoryInfo(process, ctypes.byref(memory), memory.cb):
        raise ctypes.WinError(ctypes.get_last_error())
    kernel.GetProcessHandleCount.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(wintypes.DWORD),
    ]
    kernel.GetProcessHandleCount.restype = wintypes.BOOL
    handles = wintypes.DWORD()
    if not kernel.GetProcessHandleCount(process, ctypes.byref(handles)):
        raise ctypes.WinError(ctypes.get_last_error())
    return {
        "pid": os.getpid(),
        "cpu_ns": time.process_time_ns(),
        "monotonic_ns": time.perf_counter_ns(),
        "working_set_bytes": int(memory.working_set),
        "peak_working_set_bytes": int(memory.peak_working_set),
        "peak_commit_bytes": int(memory.peak_pagefile),
        "handles": int(handles.value),
    }


def main() -> int:
    if sys.platform == "win32":
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.SetErrorMode.argtypes = [ctypes.c_uint32]
        kernel.SetErrorMode.restype = ctypes.c_uint32
        previous = kernel.SetErrorMode(0x0002)
        kernel.SetErrorMode(previous | 0x0002)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--basetemp", type=Path, default=None)
    arguments = parser.parse_args()
    package = arguments.package.resolve()
    source = arguments.source.resolve()
    output = arguments.output.resolve()
    basetemp = (
        arguments.basetemp.resolve()
        if arguments.basetemp is not None
        else output / "pytest-temp"
    )
    before = process_metrics()

    import a11
    from a11 import _native

    for module in (a11, _native):
        assert Path(module.__file__).resolve().is_relative_to(package), (
            module.__name__,
            module.__file__,
        )
    for name in (
        "a11.cli.coding_agent",
        "a11.flow",
        "a11.net",
        "a11.sdk.bash",
        "a11.sdk.audio",
    ):
        module = importlib.import_module(name)
        assert Path(module.__file__).resolve().is_relative_to(package), name

    # Test-only helpers are absent from wheels. Add their package alone;
    # implementation modules continue to resolve from the relocated artifact.
    helpers = types.ModuleType("a11.tests")
    helpers.__path__ = [str(source / "a11/tests")]
    sys.modules[helpers.__name__] = helpers

    import pytest

    tests = (
        "a11/tests/test_process_lifetime.py",
        "a11/tests/test_private_files.py",
        "a11/tests/test_terminal.py",
        "a11/flow/tests/test_native_path_bytes.py",
        "a11/sdk/bash/tests/test_shell_integration.py",
        "a11/cli/tests/test_coding_agent.py",
        "a11/cli/tests/test_chat_shell_tools.py",
        "a11/net/tests/test_native_network.py",
        "a11/net/tests/test_wire_stream_with_recv.py",
        "a11/net/tests/test_websocket_session_echo.py",
        "a11/sdk/audio/tests/test_transcription_integration.py",
    )
    contracts = output / "contracts"
    contracts.mkdir()
    for test in tests:
        copied = contracts / test
        copied.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / test, copied)
        for parent in Path(test).parents:
            fixture = source / parent / "conftest.py"
            if fixture.is_file():
                shutil.copyfile(fixture, contracts / parent / "conftest.py")
    shutil.copyfile(source / "a11/conftest.py", contracts / "conftest.py")
    shutil.copyfile(source / "pyproject.toml", contracts / "pyproject.toml")
    shutil.copytree(
        source / "examples/000-websocket-echo",
        contracts / "examples/000-websocket-echo",
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc"),
    )
    # Run pytest from the isolated evidence directory (not the repository root)
    # so subprocess tests invoking `python -c ...` resolve `a11` strictly from
    # the relocated wheel on PYTHONPATH rather than the source tree.
    os.chdir(output)
    code = pytest.main(
        [
            "--import-mode=importlib",
            f"--rootdir={contracts}",
            "-c",
            str(contracts / "pyproject.toml"),
            "-p",
            "no:cacheprovider",
            "-vv",
            "--capture=sys",
            f"--log-file={output / 'native-and-python.log'}",
            "--log-file-level=DEBUG",
            "-ra",
            f"--basetemp={basetemp}",
            f"--junitxml={output / 'junit.xml'}",
            *(str(contracts / test) for test in tests),
        ]
    )
    (output / "interpreter-resources.json").write_text(
        json.dumps({"before": before, "after": process_metrics()}, indent=2),
        encoding="utf-8",
    )
    implementations = {
        name: str(Path(module.__file__).resolve())
        for name, module in tuple(sys.modules.items())
        if (
            name == "a11"
            or name.startswith("a11.")
            or name == "pybind11_abseil"
            or name.startswith("pybind11_abseil.")
        )
        and module is not None
        and getattr(module, "__file__", None)
        and ".tests" not in name
        and name.rsplit(".", 1)[-1] != "conftest"
        and not name.rsplit(".", 1)[-1].startswith("test_")
    }
    escaped = {
        name: path
        for name, path in implementations.items()
        if not Path(path).is_relative_to(package)
    }
    (output / "installed-modules.json").write_text(
        json.dumps(
            {
                "python": sys.executable,
                "package": str(package),
                "exit_code": int(code),
                "modules": implementations,
                "escaped_modules": escaped,
            },
            indent=2,
        ),
        encoding="utf-8",
    )
    assert not escaped, escaped
    return int(code)


if __name__ == "__main__":
    raise SystemExit(main())
