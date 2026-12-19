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


def test_interpreter_exit_after_native_process_use():
    script = r"""Assert native creator-private file permissions."""


import os
from pathlib import Path


def assert_private_file(path: Path) -> None:
    """Check POSIX mode or the protected Windows owner-only DACL."""
    if os.name != "nt":
        assert path.stat().st_mode & 0o777 == 0o600
        return
    import ctypes
    from ctypes import wintypes

    class ACL(ctypes.Structure):
        _fields_ = [
            ("revision", wintypes.BYTE),
            ("reserved", wintypes.BYTE),
            ("size", wintypes.WORD),
            ("count", wintypes.WORD),
            ("reserved2", wintypes.WORD),
        ]

    api = ctypes.WinDLL("advapi32", use_last_error=True)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    pointer = ctypes.c_void_p
    output = ctypes.POINTER(pointer)
    api.GetNamedSecurityInfoW.argtypes = [
        wintypes.LPWSTR,
        wintypes.DWORD,
        wintypes.DWORD,
        output,
        output,
        output,
        output,
        output,
    ]
    api.GetNamedSecurityInfoW.restype = wintypes.DWORD
    api.GetSecurityDescriptorControl.argtypes = [
        pointer,
        ctypes.POINTER(wintypes.WORD),
        ctypes.POINTER(wintypes.DWORD),
    ]
    api.GetSecurityDescriptorControl.restype = wintypes.BOOL
    api.GetAce.argtypes = [pointer, wintypes.DWORD, output]
    api.GetAce.restype = wintypes.BOOL
    api.EqualSid.argtypes = [pointer, pointer]
    api.EqualSid.restype = wintypes.BOOL
    kernel.LocalFree.argtypes = [pointer]
    kernel.LocalFree.restype = pointer
    owner = pointer()
    dacl = pointer()
    descriptor = pointer()
    assert (
        api.GetNamedSecurityInfoW(
            str(path),
            1,
            1 | 4,
            ctypes.byref(owner),
            None,
            ctypes.byref(dacl),
            None,
            ctypes.byref(descriptor),
        )
        == 0
    )
    try:
        control = wintypes.WORD()
        revision = wintypes.DWORD()
        assert api.GetSecurityDescriptorControl(
            descriptor,
            ctypes.byref(control),
            ctypes.byref(revision),
        )
        assert control.value & 0x1000  # SE_DACL_PROTECTED
        assert dacl.value
        assert ctypes.cast(dacl, ctypes.POINTER(ACL)).contents.count == 1
        ace = pointer()
        assert api.GetAce(dacl, 0, ctypes.byref(ace))
        assert ctypes.c_ubyte.from_address(ace.value).value == 0
        assert api.EqualSid(owner, ace.value + 8)
        mask = wintypes.DWORD.from_address(ace.value + 4).value
        assert mask & 3 == 3  # FILE_READ_DATA | FILE_WRITE_DATA
    finally:
        kernel.LocalFree(descriptor)
