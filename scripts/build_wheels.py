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

"""Build A11's per-architecture wheel matrix with cibuildwheel.

The default builds only the host operating system's wheels, native
architecture first, so the common case is fast and every wheel it produces can
be audited on the spot. Building the other operating system (Linux from macOS)
is opt-in via ``--platform linux`` or ``--platform all`` because it needs Docker
and, for a non-native architecture, slow QEMU emulation.

Windows builds use the selected Visual C++ developer environment and LLVM
through ``scripts/windows/build-wheels.ps1``. ARM64 Windows also executes x64
wheel audits through emulation. Set ``--arch`` when reusing a dependency prefix.

Dependency discovery is single-sourced: this script exports ``A11_DEPS_PREFIX``
and ``A11_WHEEL_ARCH`` (plus ``MACOSX_DEPLOYMENT_TARGET`` on macOS), and
``pyproject.toml``'s ``[tool.cibuildwheel] environment`` derives
``CMAKE_PREFIX_PATH``/``OPENSSL_ROOT_DIR``/``PKG_CONFIG_PATH``/``CMAKE_ARGS``
from that prefix. ``scripts/bootstrap_wheel_deps.sh`` (cibuildwheel's
``before-all``) builds the static dependencies into the prefix and fails loudly
if it is unset.
"""

from __future__ import annotations

import argparse
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

# Framework directory that cibuildwheel expects each targeted macOS CPython in.
MACOS_FRAMEWORKS = Path("/Library/Frameworks/Python.framework/Versions")


def _host_os() -> str:
    if sys.platform == "darwin":
        return "macos"
    if sys.platform.startswith("linux"):
        return "linux"
    if sys.platform == "win32":
        return "windows"
    raise SystemExit("Wheel builds support macOS, Linux and Windows")


def _host_arch() -> str:
    return platform.machine().lower().replace("amd64", "x86_64")


def _canon_arch(arch: str) -> str:
    """Canonical name so macOS 'arm64' and Linux 'aarch64' compare equal."""
    arch = arch.lower()
    if arch in ("amd64", "x86_64", "x64"):
        return "x86_64"
    if arch in ("arm64", "aarch64"):
        return "aarch64"
    return arch


def _platforms(requested: list[str] | None) -> list[str]:
    """Resolve the requested platforms; default to the host OS only."""
    if not requested:
        return [_host_os()]
    if "all" in requested:
        return ["windows"] if _host_os() == "windows" else ["macos", "linux"]
    # Preserve request order while removing duplicates.
    return list(dict.fromkeys(requested))


# Mobile cross-build slices mapped to (CMake preset, PEP 425 tag, deps target).
MOBILE_TARGETS: dict[str, dict[str, tuple[str, str, str]]] = {
    "ios": {
        "arm64-iphoneos": (
            "ios-arm64-release",
            "ios_17_4_arm64_iphoneos",
            "ios-arm64",
        ),
        "arm64-iphonesimulator": (
            "ios-sim-arm64-release",
            "ios_17_4_arm64_iphonesimulator",
            "ios-sim-arm64",
        ),
    },
    "android": {
        "arm64-v8a": (
            "android-arm64-v8a-release",
            "android_28_arm64_v8a",
            "android-arm64-v8a",
        ),
        "x86_64": (
            "android-x86_64-release",
            "android_28_x86_64",
            "android-x86_64",
        ),
    },
}

MOBILE_PYTHON_VERSIONS = ("3.13", "3.14")


def _architectures(target: str, host_arch: str) -> tuple[str, ...]:
    """Architectures for a target, host architecture first (fail fast)."""
    if target in MOBILE_TARGETS:
        return tuple(MOBILE_TARGETS[target].keys())
    if target == "macos":
        arches = ["arm64", "x86_64"]
    elif target == "windows":
        arches = ["ARM64", "AMD64"]
    else:
        arches = ["x86_64", "aarch64"]
    arches.sort(key=lambda arch: _canon_arch(arch) != _canon_arch(host_arch))
    return tuple(arches)


def _rosetta_available() -> bool:
    """Whether this host can run x86_64 binaries, directly or via Rosetta."""
    if _host_arch() == "x86_64":
        return True
    if sys.platform != "darwin":
        return False
    try:
        subprocess.run(
            ["arch", "-x86_64", "/usr/bin/true"],
            check=True,
            capture_output=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return False
    return True


def _wheel_is_runnable(target: str, arch: str, host_arch: str) -> bool:
    """Whether a freshly built wheel can execute (be audited) on this host."""
    if target == "linux":
        # cibuildwheel runs the audit inside the build container (emulated when
        # the architecture is not native), so it always runs.
        return True
    if _canon_arch(arch) == _canon_arch(host_arch):
        return True
    # The only cross case we can execute is an x86_64 wheel on Apple silicon
    # with Rosetta 2 present. arm64 wheels cannot run on an x86_64 host.
    return _canon_arch(arch) == "x86_64" and _rosetta_available()


def _check_container_engine() -> None:
    """Fail early and clearly when Linux builds have no working Docker."""
    engine = "docker"
    if shutil.which(engine) is None:
        raise SystemExit(
            "Linux wheels need Docker, but the 'docker' command was not found. "
            "Install Docker Desktop (or Colima) and start it, or build Linux "
            "wheels on a Linux host."
        )
    probe = subprocess.run([engine, "info"], capture_output=True, text=True)
    if probe.returncode != 0:
        raise SystemExit(
            "Linux wheels need a running Docker daemon, but 'docker info' "
            "failed. Start Docker and retry.\n"
            f"docker info said: {probe.stderr.strip() or probe.stdout.strip()}"
        )


def _targeted_macos_versions(root: Path, env: dict[str, str]) -> list[str]:
    """CPython X.Y versions the matrix targets on macOS, from cibuildwheel."""
    result = subprocess.run(
        (
            sys.executable,
            "-m",
            "cibuildwheel",
            "--print-build-identifiers",
            "--platform",
            "macos",
        ),
        cwd=root,
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    versions: list[str] = []
    for identifier in result.stdout.split():
        tag = identifier.split("-", 1)[0]  # e.g. "cp312"
        if tag.startswith("cp") and tag[2:].isdigit() and len(tag) >= 4:
            version = f"{tag[2]}.{tag[3:]}"
            if version not in versions:
                versions.append(version)
    return versions


def _missing_macos_frameworks(versions: list[str]) -> list[str]:
    return [v for v in versions if not (MACOS_FRAMEWORKS / v).is_dir()]


def _skip_pattern(versions: list[str]) -> str:
    """A CIBW_SKIP pattern excluding the given CPython versions on macOS."""
    return " ".join(f"cp{v.replace('.', '')}-macosx_*" for v in versions)


def _build_mobile_wheel(
    root: Path,
    target: str,
    arch: str,
    python_version: str,
    target_python_root: Path,
    output: Path,
) -> None:
    """Cross-build one mobile wheel against a target CPython 3.13/3.14 SDK."""
    preset, platform_tag, deps_target = MOBILE_TARGETS[target][arch]
    abi = f"cp{python_version.replace('.', '')}"
    sdk_dir = target_python_root / f"{target}-{arch}-py{python_version}"
    if not sdk_dir.is_dir():
        sdk_dir = target_python_root
    include_dir = sdk_dir / "include" / f"python{python_version}"
    if not include_dir.is_dir():
        raise SystemExit(
            f"Missing target CPython {python_version} headers under "
            f"{include_dir}. Pass --target-python-root pointing to a "
            f"CPython {python_version} {target}/{arch} SDK (PEP 730/738)."
        )
    build_dir = root / f"cmake-build-{preset}-py{python_version}"
    env = os.environ.copy()
    env.setdefault(
        "A11_DEPS_PREFIX", str(Path.home() / ".cache" / "a11-deps" / deps_target)
    )
    subprocess.run(
        [
            "cmake",
            "--preset",
            preset,
            "-B",
            str(build_dir),
            "-DA11_BUILD_PYTHON=ON",
            "-DBUILD_TESTING=OFF",
            f"-DPython3_ROOT_DIR={sdk_dir}",
            f"-DPython3_INCLUDE_DIR={include_dir}",
            f"-DPython3_EXECUTABLE={sys.executable}",
        ],
        cwd=root,
        env=env,
        check=True,
    )
    subprocess.run(
        ["cmake", "--build", str(build_dir), "--target", "a11_python", "-j", "8"],
        cwd=root,
        env=env,
        check=True,
    )
    stage_dir = build_dir / "python-stage" / "a11"
    version = (root / "VERSION").read_text().strip()
    wheel_path = output / f"a11_kit-{version}-{abi}-{abi}-{platform_tag}.whl"
    import base64
    import hashlib
    import zipfile

    records: list[str] = []

    def _write_bytes(zf: zipfile.ZipFile, arcname: str, data: bytes) -> None:
        zf.writestr(arcname, data)
        digest = (
            base64.urlsafe_b64encode(hashlib.sha256(data).digest())
            .rstrip(b"=")
            .decode("ascii")
        )
        records.append(f"{arcname},sha256={digest},{len(data)}")

    with zipfile.ZipFile(wheel_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for src in sorted((root / "a11").rglob("*")):
            if src.is_file() and "__pycache__" not in src.parts and "tests" not in src.parts:
                if src.suffix not in {".so", ".dylib", ".pyd"}:
                    _write_bytes(
                        zf, src.relative_to(root).as_posix(), src.read_bytes()
                    )
        if stage_dir.is_dir():
            for staged in sorted(stage_dir.rglob("*")):
                if staged.is_file():
                    arcname = (
                        Path("a11") / staged.relative_to(stage_dir)
                    ).as_posix()
                    _write_bytes(zf, arcname, staged.read_bytes())
        lexer = root / "editors" / "pygments" / "a11flow_lexer.py"
        if lexer.is_file():
            _write_bytes(
                zf, lexer.relative_to(root).as_posix(), lexer.read_bytes()
            )
        dist_info = f"a11_kit-{version}.dist-info"
        _write_bytes(
            zf,
            f"{dist_info}/WHEEL",
            (
                f"Wheel-Version: 1.0\nGenerator: a11-build-wheels\n"
                f"Root-Is-Purelib: false\nTag: {abi}-{abi}-{platform_tag}\n"
            ).encode("utf-8"),
        )
        _write_bytes(
            zf,
            f"{dist_info}/METADATA",
            (
                f"Metadata-Version: 2.1\nName: a11-kit\nVersion: {version}\n"
            ).encode("utf-8"),
        )
        record_path = f"{dist_info}/RECORD"
        records.append(f"{record_path},,")
        zf.writestr(record_path, "\n".join(records) + "\n")
    subprocess.run(
        [sys.executable, str(root / "scripts" / "audit_wheel.py"), str(wheel_path)],
        cwd=root,
        check=True,
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--platform",
        action="append",
        choices=("macos", "linux", "windows", "ios", "android", "all"),
        help=(
            "platform(s) to build; defaults to the host OS only. Use 'all' for "
            "macOS+Linux on POSIX, or both Windows architectures on Windows."
        ),
    )
    parser.add_argument("--output-dir", default="dist")
    parser.add_argument(
        "--arch", action="append", help="Build only these target architectures"
    )
    parser.add_argument(
        "--python-version",
        action="append",
        choices=MOBILE_PYTHON_VERSIONS,
        help="Target CPython version(s) for mobile wheels (default: 3.13, 3.14)",
    )
    parser.add_argument(
        "--target-python-root",
        type=Path,
        help="Directory holding target CPython SDKs for iOS/Android builds",
    )
    args = parser.parse_args()

    host_os = _host_os()
    host_arch = _host_arch()
    targets = _platforms(args.platform)
    architectures = {
        target: tuple(
            arch
            for arch in _architectures(target, host_arch)
            if not args.arch
            or _canon_arch(arch)
            in {_canon_arch(requested) for requested in args.arch}
        )
        for target in targets
    }
    if any(not arches for arches in architectures.values()):
        raise SystemExit("No requested architecture matches a target platform")
    if (
        "windows" in targets
        and len(architectures["windows"]) > 1
        and os.environ.get("A11_DEPS_PREFIX")
    ):
        raise SystemExit(
            "A11_DEPS_PREFIX holds one Windows architecture; select --arch "
            "or unset it to use separate automatic prefixes."
        )

    if "macos" in targets and host_os != "macos":
        raise SystemExit("macOS wheels can only be built on macOS.")
    if "ios" in targets and host_os != "macos":
        raise SystemExit("iOS wheels can only be built on macOS.")
    if "windows" in targets and host_os != "windows":
        raise SystemExit("Windows wheels must be built on Windows.")

    root = Path(__file__).resolve().parents[1]
    output = (root / args.output_dir).resolve()
    output.mkdir(parents=True, exist_ok=True)

    # Check prerequisites before bootstrapping dependencies.
    macos_skip = ""
    for target in targets:
        if target == "linux":
            _check_container_engine()
            non_native = [
                a
                for a in architectures[target]
                if _canon_arch(a) != _canon_arch(host_arch)
            ]
            if non_native:
                print(
                    "note: building non-native Linux "
                    f"{', '.join(non_native)} needs QEMU/binfmt and is slow.",
                    file=sys.stderr,
                )
        if target == "macos":
            versions = _targeted_macos_versions(root, os.environ.copy())
            missing = _missing_macos_frameworks(versions)
            if missing:
                macos_skip = _skip_pattern(missing)
                print(
                    "note: skipping macOS CPython "
                    f"{', '.join(missing)} (no python.org framework under "
                    f"{MACOS_FRAMEWORKS}). Install from python.org for a "
                    "complete matrix.",
                    file=sys.stderr,
                )

    for target in targets:
        for arch in architectures[target]:
            if target in MOBILE_TARGETS:
                env_var = (
                    "A11_IOS_PYTHON_ROOT"
                    if target == "ios"
                    else "A11_ANDROID_PYTHON_ROOT"
                )
                py_root = args.target_python_root or (
                    Path(os.environ[env_var])
                    if os.environ.get(env_var)
                    else None
                )
                if py_root is None:
                    raise SystemExit(
                        f"Mobile {target} wheel builds require "
                        f"--target-python-root or {env_var} pointing to a "
                        "CPython 3.13/3.14 target SDK. Third-party native "
                        "wheels (msgpack, ormsgpack, pydantic-core) must be "
                        "supplied separately by the embedding app."
                    )
                for py_ver in args.python_version or MOBILE_PYTHON_VERSIONS:
                    _build_mobile_wheel(
                        root, target, arch, py_ver, py_root, output
                    )
                continue
            if target == "windows":
                if (
                    _canon_arch(arch) == "aarch64"
                    and _canon_arch(host_arch) != "aarch64"
                ):
                    raise SystemExit(
                        "ARM64 wheel audits need an ARM64 Windows host"
                    )
                subprocess.run(
                    [
                        "powershell.exe",
                        "-NoProfile",
                        "-ExecutionPolicy",
                        "Bypass",
                        "-File",
                        str(root / "scripts/windows/build-wheels.ps1"),
                        "-Python",
                        sys.executable,
                        "-Architecture",
                        "arm64" if arch == "ARM64" else "x64",
                        "-OutputDirectory",
                        str(output),
                    ],
                    check=True,
                )
                continue
            # macOS wheels reuse the host's per-arch dependency cache.
            # Linux wheels use a path inside the manylinux container.
            if target == "linux":
                prefix = f"/opt/a11-deps-{arch}"
            else:
                prefix = str(Path.home() / ".cache" / "a11-deps" / arch)
            env = os.environ.copy()
            env["A11_DEPS_PREFIX"] = prefix
            env["A11_WHEEL_ARCH"] = arch
            if target == "macos":
                env["MACOSX_DEPLOYMENT_TARGET"] = "14.4"
                if macos_skip:
                    env["CIBW_SKIP"] = macos_skip
            # Audit every wheel we can execute; skip only the genuinely
            # unrunnable cross-architecture case (with a notice) so a broken
            # cross wheel is never shipped silently.
            if not _wheel_is_runnable(target, arch, host_arch):
                env["CIBW_TEST_SKIP"] = f"*-macosx_{arch}"
                print(
                    f"note: cannot run {target} {arch} wheels on this host; "
                    "their audit is skipped. Build on that architecture (or "
                    "enable Rosetta) to audit them.",
                    file=sys.stderr,
                )
            command = (
                sys.executable,
                "-m",
                "cibuildwheel",
                "--platform",
                target,
                "--archs",
                arch,
                "--output-dir",
                str(output),
            )
            subprocess.run(command, cwd=root, env=env, check=True)


if __name__ == "__main__":
    main()
