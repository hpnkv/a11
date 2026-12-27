#!/usr/bin/env python3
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

"""Fail a wheel test when native artifacts have non-system dynamic deps."""

from __future__ import annotations

import ast
import asyncio
import importlib
import importlib.metadata
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

_ANDROID_SYSTEM_LIBRARIES = re.compile(
    r"^(lib(c|m|dl|log|z|android|aaudio|OpenSLES|EGL|GLESv\d+)"
    r"|libpython3\.\d+[a-z]*)\.so$"
)

_MOBILE_WHEEL_RE = re.compile(
    r"-cp(\d+)-cp\d+-(ios_(\d+)_(\d+)_arm64_(iphoneos|iphonesimulator)"
    r"|android_(\d+)_(arm64_v8a|x86_64))\.whl$"
)

_LINUX_SYSTEM_LIBRARIES = re.compile(
    r"^(lib(c|m|pthread|rt|dl|util|resolv|stdc\+\+|gcc_s|z)\.so(?:\..*)?"
    r"|ld-linux[^/]*\.so(?:\..*)?)$"
)

_WINDOWS_SYSTEM_LIBRARIES = {
    "advapi32.dll",
    "bcrypt.dll",
    "bcryptprimitives.dll",
    "combase.dll",
    "crypt32.dll",
    "dbghelp.dll",
    "dnsapi.dll",
    "gdi32.dll",
    "iphlpapi.dll",
    "kernel32.dll",
    "kernelbase.dll",
    "msvcrt.dll",
    "ncrypt.dll",
    "normaliz.dll",
    "ntdll.dll",
    "ole32.dll",
    "oleaut32.dll",
    "propsys.dll",
    "psapi.dll",
    "rpcrt4.dll",
    "secur32.dll",
    "setupapi.dll",
    "shell32.dll",
    "shlwapi.dll",
    "tdh.dll",
    "ucrtbase.dll",
    "user32.dll",
    "userenv.dll",
    "version.dll",
    "winhttp.dll",
    "winmm.dll",
    "ws2_32.dll",
    "wtsapi32.dll",
}


def _llvm_readobj(*arguments: str) -> str:
    root = os.environ.get("A11_LLVM_ROOT")
    tool = (
        str(Path(root) / "bin" / "llvm-readobj.exe")
        if root
        else shutil.which("llvm-readobj")
    )
    if tool is None:
        raise RuntimeError("Windows wheel audits require LLVM llvm-readobj")
    return _output(tool, *arguments)


def _audit_windows(binary: Path, architecture: str, python_abi: str) -> None:
    report = _llvm_readobj("--file-headers", "--coff-imports", str(binary))
    machine = re.search(r"^  Machine: (\S+)", report, re.MULTILINE)
    expected = {
        "win_amd64": "IMAGE_FILE_MACHINE_AMD64",
        "win_arm64": "IMAGE_FILE_MACHINE_ARM64",
    }[architecture]
    # Microsoft's ARM64 redistributables can use ARM64X hybrid images.
    permitted = {expected}
    if architecture == "win_arm64" and binary.suffix.lower() == ".dll":
        permitted.add("IMAGE_FILE_MACHINE_ARM64X")
    if machine is None or machine.group(1) not in permitted:
        raise RuntimeError(
            f"wrong PE architecture for {architecture}: {binary}"
        )
    siblings = {
        path.name.lower() for path in binary.parent.iterdir() if path.is_file()
    }
    imports = re.findall(r"^  Name: (.+)$", report, re.MULTILINE)
    for dependency in imports:
        name = dependency.lower()
        if name in _WINDOWS_SYSTEM_LIBRARIES or re.fullmatch(
            r"(?:api|ext)-ms-win-[a-z0-9-]+\.dll", name
        ):
            continue
        if binary.suffix.lower() == ".pyd" and name in {
            "python3.dll",
            f"python{python_abi}.dll",
        }:
            continue
        if name in siblings and name.endswith(".dll"):
            continue
        raise RuntimeError(
            f"unbundled PE dependency of {binary.name}: {dependency}"
        )


def _output(*command: str) -> str:
    return subprocess.run(
        command, check=True, text=True, stdout=subprocess.PIPE
    ).stdout


def _macho_install_name(binary: Path) -> str | None:
    """A dylib's own ``LC_ID_DYLIB``, or None for anything that has none.

    ``otool -L`` lists this ahead of the real dependencies, so without it the
    bundled allocator fails its own audit: ``libmimalloc.2.1.dylib`` is built
    with an ``@rpath`` install name, which reads exactly like a dependency on
    itself.
    """
    if binary.suffix != ".dylib":
        return None
    lines = _output("otool", "-D", str(binary)).splitlines()
    return lines[1].strip() if len(lines) > 1 else None


def _find_readelf() -> str:
    for candidate in ("readelf", "llvm-readelf"):
        found = shutil.which(candidate)
        if found:
            return found
    ndk = os.environ.get("ANDROID_NDK_HOME") or os.environ.get(
        "ANDROID_NDK_ROOT"
    )
    if ndk:
        matches = list(Path(ndk).glob("toolchains/llvm/prebuilt/*/bin/llvm-readelf"))
        if matches:
            return str(matches[0])
    raise RuntimeError("ELF inspection requires readelf or llvm-readelf")


def _audit_ios(binary: Path, expected_sdk: str) -> None:
    install_name = _macho_install_name(binary)
    dependencies = _output("otool", "-L", str(binary)).splitlines()[1:]
    for line in dependencies:
        dependency = line.strip().split(" (", 1)[0]
        if dependency.startswith(
            ("/usr/lib/", "/System/Library/", "@rpath/")
        ):
            continue
        if install_name is not None and dependency == install_name:
            continue
        raise RuntimeError(f"non-system iOS Mach-O dependency: {dependency}")

    load_commands = _output("otool", "-l", str(binary)).splitlines()
    found_platform = None
    found_minos = None
    for index, line in enumerate(load_commands):
        stripped = line.strip()
        if stripped == "cmd LC_RPATH":
            path = load_commands[index + 2].strip().split(" ", 1)[1]
            if not path.startswith(("@loader_path", "@executable_path")):
                raise RuntimeError(f"non-relocatable iOS LC_RPATH: {path}")
        if stripped == "cmd LC_BUILD_VERSION":
            block = "\n".join(load_commands[index : index + 10])
            plat = re.search(r"platform\s+(\S+)", block)
            minos = re.search(r"minos\s+(\d+\.\d+)", block)
            if plat:
                found_platform = plat.group(1)
            if minos:
                found_minos = minos.group(1)
    expected_platforms = (
        {"2", "IOS"} if expected_sdk == "iphoneos" else {"7", "IOSSIMULATOR"}
    )
    if found_platform is not None and found_platform.upper() not in expected_platforms:
        raise RuntimeError(
            f"wrong iOS Mach-O platform for {expected_sdk}: {found_platform}"
        )
    if found_minos is not None:
        parts = tuple(int(p) for p in found_minos.split("."))
        if parts < (17, 4):
            raise RuntimeError(f"iOS minos below 17.4: {found_minos}")

    undef = _output("nm", "-u", str(binary))
    for forbidden in ("_sendmsg_x", "_recvmsg_x"):
        if re.search(rf"\b{forbidden}\b", undef):
            raise RuntimeError(f"forbidden iOS private symbol: {forbidden}")


def _audit_android(binary: Path) -> None:
    readelf = _find_readelf()
    dynamic = _output(readelf, "-d", str(binary))
    for dependency in re.findall(r"\(NEEDED\).*?\[(.*?)\]", dynamic):
        if not _ANDROID_SYSTEM_LIBRARIES.match(dependency):
            raise RuntimeError(
                f"non-system Android ELF dependency: {dependency}"
            )
    for value in re.findall(r"\((?:RPATH|RUNPATH)\).*?\[(.*?)\]", dynamic):
        for path in value.split(":"):
            if path and not path.startswith("$ORIGIN"):
                raise RuntimeError(
                    f"non-relocatable Android ELF loader path: {path}"
                )
    phdrs = _output(readelf, "-lW", str(binary))
    for line in phdrs.splitlines():
        fields = line.split()
        if fields and fields[0] == "LOAD":
            align = int(fields[-1], 0)
            if align < 0x4000:
                raise RuntimeError(
                    f"Android ELF PT_LOAD alignment {hex(align)} < 0x4000 "
                    f"(16 KiB required): {binary.name}"
                )


def _audit_macos(binary: Path) -> None:
    install_name = _macho_install_name(binary)
    dependencies = _output("otool", "-L", str(binary)).splitlines()[1:]
    for line in dependencies:
        dependency = line.strip().split(" (", 1)[0]
        if dependency.startswith(("/usr/lib/", "/System/Library/")):
            continue
        if install_name is not None and dependency == install_name:
            continue
        raise RuntimeError(f"non-system Mach-O dependency: {dependency}")

    load_commands = _output("otool", "-l", str(binary)).splitlines()
    for index, line in enumerate(load_commands):
        if line.strip() == "cmd LC_RPATH":
            path = load_commands[index + 2].strip().split(" ", 1)[1]
            if not path.startswith(("@loader_path", "@executable_path")):
                raise RuntimeError(f"non-relocatable LC_RPATH: {path}")


def _audit_linux(binary: Path) -> None:
    dynamic = _output("readelf", "-d", str(binary))
    for dependency in re.findall(r"\(NEEDED\).*?\[(.*?)\]", dynamic):
        if not _LINUX_SYSTEM_LIBRARIES.match(dependency):
            raise RuntimeError(f"non-system ELF dependency: {dependency}")
    for value in re.findall(r"\((?:RPATH|RUNPATH)\).*?\[(.*?)\]", dynamic):
        for path in value.split(":"):
            if path and not path.startswith("$ORIGIN"):
                raise RuntimeError(f"non-relocatable ELF loader path: {path}")


def _find_nm(is_android: bool = False) -> str:
    if is_android:
        ndk = os.environ.get("ANDROID_NDK_HOME") or os.environ.get(
            "ANDROID_NDK_ROOT"
        )
        if ndk:
            matches = list(
                Path(ndk).glob("toolchains/llvm/prebuilt/*/bin/llvm-nm")
            )
            if matches:
                return str(matches[0])
        for candidate in ("llvm-nm", "nm"):
            found = shutil.which(candidate)
            if found:
                return found
        raise RuntimeError("Android ELF symbol audit requires llvm-nm or nm")
    return "nm"


def _audit_vendored_symbols(binary: Path, *, is_android: bool = False) -> None:
    """Fail if a statically vendored C library leaks into the dynamic table.

    SQLite is linked into the extension from the amalgamation, while CPython's
    own ``_sqlite3`` module loads the system ``libsqlite3`` into the same
    process. Hidden visibility keeps the vendored symbols local to the module.
    """
    if sys.platform == "win32" and not is_android:
        exported = _llvm_readobj("--coff-exports", str(binary))
        leaked = re.findall(r"^  Name: (sqlite3_\w+)$", exported, re.MULTILINE)
        if leaked:
            raise RuntimeError(f"vendored SQLite PE exports: {leaked[:5]}")
        return
    if is_android:
        exported = _output(_find_nm(is_android=True), "-D", "--defined-only", str(binary))
    elif sys.platform == "darwin":
        exported = _output("nm", "-gU", str(binary))
    else:
        exported = _output("nm", "-D", "--defined-only", str(binary))

    leaked = sorted(
        {
            symbol
            for symbol in re.findall(r"\b_?(sqlite3_[A-Za-z0-9_]+)\b", exported)
            # Mangled C++ names merely mention the type; only the plain C
            # symbol at the end of a line is an actual exported entry point.
            if re.search(rf"(?m)^\S+\s+\S+\s+_?{re.escape(symbol)}$", exported)
        }
    )
    if leaked:
        raise RuntimeError(
            "vendored SQLite symbols are exported from the extension: "
            + ", ".join(leaked[:5])
            + (" ..." if len(leaked) > 5 else "")
        )


def _audit_typing_files(root: Path) -> None:
    if any(root.rglob("*.pdb")):
        raise RuntimeError("wheel contains build-machine debugging symbols")
    if (root / "testdata").exists():
        raise RuntimeError("wheel contains repository testdata")
    marker = root / "a11" / "py.typed"
    package = root / "a11" / "_native"
    if not marker.is_file():
        raise RuntimeError("wheel does not contain a11/py.typed")
    # The stubs are a package: the root module and one file per submodule of the
    # extension, which is what resolves `a11._native.flow` as a module.
    for name in ("__init__.pyi", "flow.pyi"):
        if not (package / name).is_file():
            raise RuntimeError(f"wheel does not contain a11/_native/{name}")
        ast.parse((package / name).read_text(), filename=str(package / name))
    stub = package / "__init__.pyi"
    source = stub.read_text()
    for declaration in (
        "class Http2Client:",
        "class Http2Server:",
        "class WebRtcWireStream(WireStream):",
        "class WebSocketSignallingServer:",
        "class WebSocketWireStream(WireStream):",
    ):
        if declaration not in source:
            raise RuntimeError(f"native stub is missing {declaration}")

    relative = "editors/pygments/a11flow_lexer.py"
    if not (root / relative).is_file():
        raise RuntimeError(f"wheel does not contain {relative}")


def _audit_installed_behavior() -> None:
    """Exercise resources and native callbacks from the installed wheel."""
    import a11
    from a11.cli.flow_highlighting import register_flow_lexer
    from a11.flow import diagnostics, loads

    register_flow_lexer()
    if not diagnostics.known_codes():
        raise RuntimeError("installed Flow diagnostic table is empty")
    loads(
        "flow {\n"
        "  in value: string\n"
        "  out result: string\n"
        "  value -> result\n"
        "}\n"
    )

    entry_points = importlib.metadata.entry_points(group="console_scripts")
    entry = next((item for item in entry_points if item.name == "a11"), None)
    if (
        entry is None
        or entry.value != "a11_cli:_entry"
        or not callable(entry.load())
    ):
        raise RuntimeError(
            "a11 console script bypasses its process entry point"
        )

    class PythonWireStream(a11.WireStream):
        def __init__(self) -> None:
            super().__init__()

        async def start(self, on_message, on_done):
            await on_message(a11.WireMessage())
            await on_message(None)
            await on_done()

        async def accept(self, on_message, on_done):
            await self.start(on_message, on_done)

        def send(self, message):
            return None

        def half_close(self, trailers=None):
            return None

        async def drain_outgoing_messages(self):
            return None

        def abort(self, status):
            return None

        def set_deadline(self, deadline=None):
            return None

        @property
        def deadline(self):
            return a11.infinite_future()

        def get_status(self):
            return a11.Status.ok()

        def get_trailers(self):
            return {}

        def get_id(self):
            return "wheel-audit"

        def get_impl(self):
            return self

    async def exercise_pull_adapter() -> None:
        adapter = a11.WireStreamWithRecv(PythonWireStream())
        started = asyncio.ensure_future(adapter.start())
        if (
            await asyncio.wait_for(adapter.receive(), timeout=10)
            != a11.WireMessage()
        ):
            raise RuntimeError("installed pull adapter changed a message")
        if await asyncio.wait_for(adapter.receive(), timeout=10) is not None:
            raise RuntimeError("installed pull adapter did not deliver EOF")
        await asyncio.wait_for(started, timeout=10)

    asyncio.run(exercise_pull_adapter())


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit("usage: audit_wheel.py WHEEL")
    wheel = Path(sys.argv[1]).resolve()
    if "universal2" in wheel.name:
        raise RuntimeError("Boost.Context wheels must be architecture-specific")

    mobile_match = _MOBILE_WHEEL_RE.search(wheel.name)

    with tempfile.TemporaryDirectory() as directory:
        with zipfile.ZipFile(wheel) as archive:
            archive.extractall(directory)
        _audit_typing_files(Path(directory))
        binaries = [
            path
            for path in Path(directory).rglob("*")
            if path.suffix.lower() in {".so", ".dylib", ".pyd", ".dll", ".exe"}
            or (path.parent.name == "libexec" and path.is_file())
        ]
        native_binaries = [
            path
            for path in binaries
            if path.parent.name == "a11" and path.name.startswith("_native")
        ]
        if len(native_binaries) != 1:
            raise RuntimeError(
                "wheel must contain exactly one ABI-specific a11/_native; "
                f"found {len(native_binaries)}"
            )
        windows_tag = re.search(
            r"-cp(\d+)-cp\d+-(win_amd64|win_arm64)\.whl$", wheel.name
        )
        if mobile_match is None and sys.platform == "win32":
            if windows_tag is None:
                raise RuntimeError(
                    f"unrecognized Windows wheel tag: {wheel.name}"
                )
            if not (
                Path(directory) / "a11" / "_windows_console_signal.exe"
            ).is_file():
                raise RuntimeError(
                    "wheel is missing the Windows console helper"
                )
        for binary in binaries:
            if mobile_match is not None:
                if mobile_match.group(2).startswith("ios_"):
                    _audit_ios(binary, mobile_match.group(5))
                else:
                    _audit_android(binary)
            elif sys.platform == "darwin":
                _audit_macos(binary)
            elif sys.platform.startswith("linux"):
                _audit_linux(binary)
            elif sys.platform == "win32":
                assert windows_tag is not None
                _audit_windows(binary, windows_tag[2], windows_tag[1])
        is_android_wheel = mobile_match is not None and mobile_match.group(
            2
        ).startswith("android_")
        _audit_vendored_symbols(native_binaries[0], is_android=is_android_wheel)

    if mobile_match is not None:
        return

    importlib.import_module("a11._native")
    importlib.import_module("pybind11_abseil.status")
    _audit_installed_behavior()


if __name__ == "__main__":
    main()
