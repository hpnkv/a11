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

"""Native subprocess I/O controls for integration tests with event waits."""

import contextlib
import os
import selectors
import threading


def output_ready(stream, timeout):
    if os.name != "nt":
        with selectors.DefaultSelector() as ready:
            ready.register(stream, selectors.EVENT_READ)
            return bool(ready.select(timeout))
    # Windows selectors cannot wait on anonymous pipes. One blocking peek uses
    # Python's existing buffer, retaining the bytes for read()/readline(). The
    # test owns the child and closes or kills it on every exit path, which also
    # releases this reader if the output deadline expires.
    finished = threading.Event()
    result = []

    def peek():
        try:
            result.append(bool(stream.peek(1)))
        except Exception as error:
            result.append(error)
        finally:
            finished.set()

    worker = threading.Thread(target=peek, daemon=True)
    worker.start()
    if not finished.wait(timeout):
        return False
    worker.join()
    if isinstance(result[0], Exception):
        raise result[0]
    return result[0]


@contextlib.contextmanager
def stdin_source(terminal=False):
    """Yield (inherited descriptor, write input, query shared native mode)."""
    if os.name != "nt":
        import fcntl
        import pty

        if terminal:
            write_fd, read_fd = pty.openpty()
        else:
            read_fd, write_fd = os.pipe()
        try:
            yield (
                read_fd,
                lambda data: os.write(write_fd, data),
                lambda: fcntl.fcntl(read_fd, fcntl.F_GETFL),
            )
        finally:
            os.close(write_fd)
            os.close(read_fd)
        return

    import ctypes
    import msvcrt

    api = ctypes.WinDLL("kernel32", use_last_error=True)
    if terminal:

        class Key(ctypes.Structure):
            _fields_ = [
                ("down", ctypes.c_int),
                ("repeat", ctypes.c_uint16),
                ("virtual", ctypes.c_uint16),
                ("scan", ctypes.c_uint16),
                ("character", ctypes.c_wchar),
                ("control", ctypes.c_uint32),
            ]

        class Record(ctypes.Structure):
            _fields_ = [("type", ctypes.c_uint16), ("key", Key)]

        api.CreateFileW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
        ]
        api.CreateFileW.restype = ctypes.c_void_p
        api.CloseHandle.argtypes = [ctypes.c_void_p]
        api.CloseHandle.restype = ctypes.c_int
        api.GetConsoleMode.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_uint32),
        ]
        api.GetConsoleMode.restype = ctypes.c_int
        api.WriteConsoleInputW.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(Record),
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
        ]
        api.WriteConsoleInputW.restype = ctypes.c_int
        handle = api.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None)
        if handle in (None, ctypes.c_void_p(-1).value):
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            read_fd = msvcrt.open_osfhandle(handle, os.O_BINARY | os.O_RDONLY)
        except BaseException:
            api.CloseHandle(handle)
            raise
        write_fd = None

        def write(data):
            text = data.decode("utf-8").replace("\n", "\r")
            units = text.encode("utf-16-le")
            records = []
            for offset in range(0, len(units), 2):
                character = chr(
                    int.from_bytes(units[offset : offset + 2], "little")
                )
                virtual = 13 if character == "\r" else 0
                for down in (1, 0):
                    records.append(
                        Record(1, Key(down, 1, virtual, 0, character, 0))
                    )
            values = (Record * len(records))(*records)
            written = ctypes.c_uint32()
            if not api.WriteConsoleInputW(
                handle, values, len(values), ctypes.byref(written)
            ):
                raise ctypes.WinError(ctypes.get_last_error())
            assert written.value == len(values)

        query = api.GetConsoleMode
    else:
        read_fd, write_fd = os.pipe()
        handle = msvcrt.get_osfhandle(read_fd)
        api.GetNamedPipeHandleStateW.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
        ]
        api.GetNamedPipeHandleStateW.restype = ctypes.c_int

        def write(data):
            os.write(write_fd, data)

        def query(handle, result):
            return api.GetNamedPipeHandleStateW(
                handle, result, None, None, None, None, 0
            )

    def mode():
        value = ctypes.c_uint32()
        if not query(handle, ctypes.byref(value)):
            raise ctypes.WinError(ctypes.get_last_error())
        return value.value

    try:
        yield read_fd, write, mode
    finally:
        if write_fd is not None:
            os.close(write_fd)
        os.close(read_fd)
