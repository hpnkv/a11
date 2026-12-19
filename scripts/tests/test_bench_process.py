#!/usr/bin/env python3
# Copyright 2026 The A11 Authors
# SPDX-License-Identifier: Apache-2.0

import asyncio
import ctypes
import json
import sys
import unittest

from bench.__main__ import _run_owned_command


class BenchmarkProcessTest(unittest.IsolatedAsyncioTestCase):
    async def test_forwards_binary_output_and_preserves_failure(self):
        output = bytearray()
        code = await _run_owned_command(
            [
                sys.executable,
                "-c",
                (
                    "import os;os.write(1,b'out\\0');os.write(2,b'err');raise"
                    " SystemExit(7)"
                ),
            ],
            10,
            output.extend,
        )
        self.assertEqual(code, 7)
        self.assertIn(b"out\0", output)
        self.assertIn(b"err", output)

    @unittest.skipUnless(
        sys.platform == "win32", "Windows job exit notification"
    )
    async def test_cancellation_joins_root_and_descendant(self):
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.argtypes = [
            ctypes.c_uint32,
            ctypes.c_int,
            ctypes.c_uint32,
        ]
        kernel.OpenProcess.restype = ctypes.c_void_p
        kernel.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        kernel.WaitForSingleObject.restype = ctypes.c_uint32
        kernel.CloseHandle.argtypes = [ctypes.c_void_p]
        ready = asyncio.Event()
        output = bytearray()
        handles = []

        def emitted(piece):
            output.extend(piece)
            if b"\n" in output and not ready.is_set():
                for pid in json.loads(output.split(b"\n")[0]):
                    handle = kernel.OpenProcess(0x100000, False, pid)
                    if not handle:
                        raise ctypes.WinError(ctypes.get_last_error())
                    handles.append(handle)
                ready.set()

        program = (
            "import json,os,subprocess,sys,threading;"
            "child=subprocess.Popen([sys.executable,'-c',"
            "'import threading;threading.Event().wait()']);"
            "print(json.dumps([os.getpid(),child.pid]),flush=True);"
            "threading.Event().wait()"
        )
        task = asyncio.create_task(
            _run_owned_command([sys.executable, "-c", program], None, emitted)
        )
        try:
            async with asyncio.timeout(15):
                await ready.wait()
            task.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await task
            self.assertEqual(len(handles), 2)
            for handle in handles:
                self.assertEqual(kernel.WaitForSingleObject(handle, 0), 0)
        finally:
            if not task.done():
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)
            for handle in handles:
                kernel.CloseHandle(handle)


if __name__ == "__main__":
    unittest.main()
