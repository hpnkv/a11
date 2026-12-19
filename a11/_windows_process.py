"""Observe an external Windows process through a retained kernel handle."""

from __future__ import annotations

import ctypes
import math
from ctypes import wintypes
from pathlib import Path
import uuid

_api = ctypes.WinDLL("kernel32", use_last_error=True)
_api.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
_api.OpenProcess.restype = wintypes.HANDLE
_api.CloseHandle.argtypes = [wintypes.HANDLE]
_api.CloseHandle.restype = wintypes.BOOL
_api.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
_api.WaitForSingleObject.restype = wintypes.DWORD
_api.GetProcessTimes.argtypes = [
    wintypes.HANDLE,
    *[ctypes.POINTER(wintypes.FILETIME)] * 4,
]
_api.GetProcessTimes.restype = wintypes.BOOL
_api.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
_api.TerminateProcess.restype = wintypes.BOOL


class ProcessHandle:
    def __init__(self, pid: int, *, terminate: bool = False):
        if not 0 < pid <= 0xFFFFFFFF:
            raise ProcessLookupError(pid)
        access = 0x101000 | int(
            terminate
        )  # Synchronize, query, optional terminate.
        self.handle = _api.OpenProcess(access, False, pid)
        if not self.handle:
            error = ctypes.get_last_error()
            if error == 87:
                raise ProcessLookupError(pid)
            raise ctypes.WinError(error)

    def __enter__(self):
        return self

    def __exit__(self, *args):
        _api.CloseHandle(self.handle)
        self.handle = None

    @property
    def creation_time(self) -> int:
        created, exited, kernel, user = (wintypes.FILETIME() for _ in range(4))
        if not _api.GetProcessTimes(
            self.handle,
            ctypes.byref(created),
            ctypes.byref(exited),
            ctypes.byref(kernel),
            ctypes.byref(user),
        ):
            raise ctypes.WinError(ctypes.get_last_error())
        return (created.dwHighDateTime << 32) | created.dwLowDateTime

    def wait(self, seconds: float | None = None) -> bool:
        if seconds is not None and (seconds < 0 or not math.isfinite(seconds)):
            raise ValueError("A finite nonnegative wait timeout is required")
        milliseconds = (
            0xFFFFFFFF if seconds is None else math.ceil(seconds * 1000)
        )
        if milliseconds > 0xFFFFFFFF:
            raise ValueError("Wait timeout exceeds the Windows limit")
        result = _api.WaitForSingleObject(self.handle, milliseconds)
        if result == 0:
            return True
        if result == 258:
            return False
        raise ctypes.WinError(ctypes.get_last_error())

    def terminate(self) -> None:
        if not _api.TerminateProcess(self.handle, 1):
            raise ctypes.WinError(ctypes.get_last_error())


def is_alive(pid: int, creation_time: int | None = None) -> bool:
    try:
        with ProcessHandle(pid) as process:
            if (
                creation_time is not None
                and process.creation_time != creation_time
            ):
                return False
            return not process.wait(0)
    except (ProcessLookupError, PermissionError):
        return False


class _Overlapped(ctypes.Structure):
    _fields_ = [
        ("internal", ctypes.c_size_t),
        ("internal_high", ctypes.c_size_t),
        ("offset", wintypes.DWORD),
        ("offset_high", wintypes.DWORD),
        ("event", wintypes.HANDLE),
    ]


_api.CreateFileW.argtypes = [
    wintypes.LPCWSTR,
    wintypes.DWORD,
    wintypes.DWORD,
    ctypes.c_void_p,
    wintypes.DWORD,
    wintypes.DWORD,
    wintypes.HANDLE,
]
_api.CreateFileW.restype = wintypes.HANDLE
_api.CreateEventW.argtypes = [
    ctypes.c_void_p,
    wintypes.BOOL,
    wintypes.BOOL,
    wintypes.LPCWSTR,
]
_api.CreateEventW.restype = wintypes.HANDLE
_api.ResetEvent.argtypes = [wintypes.HANDLE]
_api.ResetEvent.restype = wintypes.BOOL
_api.ReadDirectoryChangesW.argtypes = [
    wintypes.HANDLE,
    ctypes.c_void_p,
    wintypes.DWORD,
    wintypes.BOOL,
    wintypes.DWORD,
    ctypes.c_void_p,
    ctypes.POINTER(_Overlapped),
    ctypes.c_void_p,
]
_api.ReadDirectoryChangesW.restype = wintypes.BOOL
_api.CancelIoEx.argtypes = [wintypes.HANDLE, ctypes.POINTER(_Overlapped)]
_api.CancelIoEx.restype = wintypes.BOOL
_api.GetOverlappedResult.argtypes = [
    wintypes.HANDLE,
    ctypes.POINTER(_Overlapped),
    ctypes.POINTER(wintypes.DWORD),
    wintypes.BOOL,
]
_api.GetOverlappedResult.restype = wintypes.BOOL
_api.WaitForMultipleObjects.argtypes = [
    wintypes.DWORD,
    ctypes.POINTER(wintypes.HANDLE),
    wintypes.BOOL,
    wintypes.DWORD,
]
_api.WaitForMultipleObjects.restype = wintypes.DWORD


class DirectoryChanges:
    """One outstanding directory notification for a synchronous CLI call."""

    def __init__(self, directory: Path):
        self.directory = _api.CreateFileW(
            str(directory), 1, 7, None, 3, 0x42000000, None
        )
        if self.directory == ctypes.c_void_p(-1).value:
            raise ctypes.WinError(ctypes.get_last_error())
        self.event = _api.CreateEventW(None, True, False, None)
        if not self.event:
            error = ctypes.get_last_error()
            _api.CloseHandle(self.directory)
            raise ctypes.WinError(error)
        self.buffer = ctypes.create_string_buffer(4096)
        self.operation = _Overlapped(event=self.event)
        self.pending = False
        try:
            self._arm()
        except BaseException:
            self.__exit__()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *args):
        if self.pending:
            _api.CancelIoEx(self.directory, ctypes.byref(self.operation))
            count = wintypes.DWORD()
            _api.GetOverlappedResult(
                self.directory,
                ctypes.byref(self.operation),
                ctypes.byref(count),
                True,
            )
        _api.CloseHandle(self.directory)
        _api.CloseHandle(self.event)

    def _arm(self) -> None:
        if not _api.ResetEvent(self.event):
            raise ctypes.WinError(ctypes.get_last_error())
        self.operation = _Overlapped(event=self.event)
        if not _api.ReadDirectoryChangesW(
            self.directory,
            self.buffer,
            len(self.buffer),
            False,
            1,
            None,
            ctypes.byref(self.operation),
            None,
        ):
            raise ctypes.WinError(ctypes.get_last_error())
        self.pending = True

    def wait(self, process: int, seconds: float) -> bool:
        """Return after a name change; False means child exit or deadline."""
        milliseconds = max(0, math.ceil(seconds * 1000))
        handles = (wintypes.HANDLE * 2)(self.event, process)
        result = _api.WaitForMultipleObjects(2, handles, False, milliseconds)
        if result in (1, 258):
            return False
        if result != 0:
            raise ctypes.WinError(ctypes.get_last_error())
        count = wintypes.DWORD()
        if not _api.GetOverlappedResult(
            self.directory,
            ctypes.byref(self.operation),
            ctypes.byref(count),
            False,
        ):
            raise ctypes.WinError(ctypes.get_last_error())
        self.pending = False
        self._arm()
        return True


class _BasicLimits(ctypes.Structure):
    _fields_ = [
        ("process_time", ctypes.c_int64),
        ("job_time", ctypes.c_int64),
        ("flags", wintypes.DWORD),
        ("minimum_working_set", ctypes.c_size_t),
        ("maximum_working_set", ctypes.c_size_t),
        ("active_processes", wintypes.DWORD),
        ("affinity", ctypes.c_size_t),
        ("priority", wintypes.DWORD),
        ("scheduling", wintypes.DWORD),
    ]


class _ExtendedLimits(ctypes.Structure):
    _fields_ = [
        ("basic", _BasicLimits),
        ("io", ctypes.c_uint64 * 6),
        ("process_memory", ctypes.c_size_t),
        ("job_memory", ctypes.c_size_t),
        ("peak_process_memory", ctypes.c_size_t),
        ("peak_job_memory", ctypes.c_size_t),
    ]


class _ThreadEntry(ctypes.Structure):
    _fields_ = [
        ("size", wintypes.DWORD),
        ("usage", wintypes.DWORD),
        ("tid", wintypes.DWORD),
        ("pid", wintypes.DWORD),
        ("base_priority", wintypes.LONG),
        ("delta_priority", wintypes.LONG),
        ("flags", wintypes.DWORD),
    ]


_api.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
_api.CreateJobObjectW.restype = wintypes.HANDLE
_api.OpenJobObjectW.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.LPCWSTR]
_api.OpenJobObjectW.restype = wintypes.HANDLE
_api.SetInformationJobObject.argtypes = [
    wintypes.HANDLE,
    ctypes.c_int,
    ctypes.c_void_p,
    wintypes.DWORD,
]
_api.SetInformationJobObject.restype = wintypes.BOOL
_api.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
_api.AssignProcessToJobObject.restype = wintypes.BOOL
_api.IsProcessInJob.argtypes = [
    wintypes.HANDLE,
    wintypes.HANDLE,
    ctypes.POINTER(wintypes.BOOL),
]
_api.IsProcessInJob.restype = wintypes.BOOL
_api.GetCurrentProcess.restype = wintypes.HANDLE
_api.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
_api.TerminateJobObject.restype = wintypes.BOOL
_api.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
_api.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
_api.Thread32First.argtypes = [wintypes.HANDLE, ctypes.POINTER(_ThreadEntry)]
_api.Thread32First.restype = wintypes.BOOL
_api.Thread32Next.argtypes = [wintypes.HANDLE, ctypes.POINTER(_ThreadEntry)]
_api.Thread32Next.restype = wintypes.BOOL
_api.OpenThread.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
_api.OpenThread.restype = wintypes.HANDLE
_api.GetProcessIdOfThread.argtypes = [wintypes.HANDLE]
_api.GetProcessIdOfThread.restype = wintypes.DWORD
_api.ResumeThread.argtypes = [wintypes.HANDLE]
_api.ResumeThread.restype = wintypes.DWORD


def _resume_initial_thread(pid: int) -> None:
    # Popen closes the initial thread handle. Snapshot the still-suspended
    # process once; no application code has run and no child can have escaped.
    snapshot = _api.CreateToolhelp32Snapshot(4, 0)  # TH32CS_SNAPTHREAD
    if snapshot == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    threads = []
    try:
        entry = _ThreadEntry(size=ctypes.sizeof(_ThreadEntry))
        found = _api.Thread32First(snapshot, ctypes.byref(entry))
        while found:
            if entry.pid == pid:
                threads.append(entry.tid)
            found = _api.Thread32Next(snapshot, ctypes.byref(entry))
        if ctypes.get_last_error() != 18:  # ERROR_NO_MORE_FILES
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        _api.CloseHandle(snapshot)
    if len(threads) != 1:
        raise RuntimeError("Suspended gateway has an unexpected thread set")
    thread = _api.OpenThread(0x802, False, threads[0])
    if not thread:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        if _api.GetProcessIdOfThread(thread) != pid:
            raise RuntimeError("Suspended gateway thread identity changed")
        count = _api.ResumeThread(thread)
        if count == 0xFFFFFFFF:
            raise ctypes.WinError(ctypes.get_last_error())
        if count != 1:
            raise RuntimeError("Gateway initial thread was not suspended once")
    finally:
        _api.CloseHandle(thread)


class LaunchOwner:
    """Own the suspended launch until the gateway retains its kernel job."""

    def __init__(self):
        self.name = "Global\\A11Gateway-" + uuid.uuid4().hex
        self.handle = _api.CreateJobObjectW(None, self.name)
        if not self.handle:
            raise ctypes.WinError(ctypes.get_last_error())
        self.committed = False
        limits = _ExtendedLimits()
        limits.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not _api.SetInformationJobObject(
            self.handle, 9, ctypes.byref(limits), ctypes.sizeof(limits)
        ):
            error = ctypes.get_last_error()
            _api.CloseHandle(self.handle)
            raise ctypes.WinError(error)

    def __enter__(self):
        return self

    def __exit__(self, *args):
        if not self.committed:
            _api.TerminateJobObject(self.handle, 1)
        _api.CloseHandle(self.handle)

    def resume(self, pid: int, process: int) -> None:
        if not _api.AssignProcessToJobObject(self.handle, process):
            raise ctypes.WinError(ctypes.get_last_error())
        _resume_initial_thread(pid)


# Process-lifetime ownership: Windows closes this handle after Python cleanup,
# terminating remaining descendants when the gateway itself exits.
_gateway_job = None


def retain_gateway_job(name: str) -> None:
    global _gateway_job
    handle = _api.OpenJobObjectW(4, False, name)  # JOB_OBJECT_QUERY
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    member = wintypes.BOOL()
    if (
        not _api.IsProcessInJob(
            _api.GetCurrentProcess(), handle, ctypes.byref(member)
        )
        or not member.value
    ):
        error = ctypes.get_last_error()
        _api.CloseHandle(handle)
        raise RuntimeError(f"Gateway launch job membership failed: {error}")
    if _gateway_job is not None:
        _api.CloseHandle(handle)
        raise RuntimeError("Gateway already retains a launch job")
    _gateway_job = handle


def terminate_gateway_job(name: str, process: ProcessHandle) -> None:
    handle = _api.OpenJobObjectW(0xC, False, name)  # QUERY | TERMINATE
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        member = wintypes.BOOL()
        if (
            not _api.IsProcessInJob(
                process.handle, handle, ctypes.byref(member)
            )
            or not member.value
        ):
            raise RuntimeError("Gateway no longer belongs to its recorded job")
        if not _api.TerminateJobObject(handle, 1):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        _api.CloseHandle(handle)
