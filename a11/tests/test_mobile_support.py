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

"""Verify mobile runtime defaults, transport exports, and release checks."""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

import pytest

import a11
from a11 import allocator
from a11.gateway.config import GatewayConfig


def _load_release_checker():
    root = Path(__file__).resolve().parents[2]
    spec = importlib.util.spec_from_file_location(
        "check_release_artifacts",
        root / "scripts" / "check_release_artifacts.py",
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


@pytest.mark.parametrize("platform_name", ["ios", "android"])
def test_allocator_preload_disabled_on_mobile(monkeypatch, platform_name):
    monkeypatch.setattr(sys, "platform", platform_name)
    assert allocator.preload_variable() is None
    assert allocator.library_path() is None


def test_gateway_mobile_defaults(tmp_path):
    cfg = GatewayConfig.mobile_defaults(tmp_path)
    assert cfg.shell_tools is False
    assert cfg.audio_capture is False
    assert cfg.speech_recognition is True
    assert cfg.coding_tools is True
    assert cfg.coding_cwd == str(tmp_path)
    assert cfg.conversation_store_root == tmp_path / "conversations"


@pytest.mark.parametrize("platform_name", ["ios", "android"])
def test_gateway_config_defaults_disable_shell_and_capture_on_mobile(
    monkeypatch, platform_name
):
    monkeypatch.setattr(sys, "platform", platform_name)
    cfg = GatewayConfig()
    assert cfg.shell_tools is False
    assert cfg.audio_capture is False


def test_python_exposes_tcp_udp_and_compressing_wire_streams():
    assert callable(a11.create_tcp_wire_stream)
    assert callable(a11.create_udp_wire_stream)
    assert callable(a11.wrap_compressing_wire_stream)
    first, second = a11.InProcessWireStream.create_pair()
    wrapped = a11.wrap_compressing_wire_stream(first, algorithm="zstd")
    assert wrapped.get_id()
    wrapped.abort(a11.Status(a11.StatusCode.CANCELLED, "done"))
    second.abort(a11.Status(a11.StatusCode.CANCELLED, "done"))


def _populate_desktop_artifacts(version: str, dist: Path, sdk: Path) -> None:
    (dist / f"a11_kit-{version}.tar.gz").write_bytes(b"sdist")
    for abi in ("311", "312", "313", "314"):
        for plat in (
            "manylinux_2_28_x86_64",
            "manylinux_2_28_aarch64",
            "macosx_14_4_arm64",
            "win_amd64",
            "win_arm64",
        ):
            (dist / f"a11_kit-{version}-cp{abi}-cp{abi}-{plat}.whl").write_bytes(
                b"whl"
            )
    for plat, arch, ext in (
        ("linux", "x86_64", "tar.gz"),
        ("macos", "arm64", "tar.gz"),
        ("windows", "x64", "zip"),
        ("windows", "arm64", "zip"),
    ):
        (sdk / f"a11-cpp-{version}-{plat}-{arch}.{ext}").write_bytes(b"sdk")


def _populate_mobile_artifacts(version: str, mobile: Path) -> None:
    for plat, arch, ext in (
        ("ios", "arm64", "tar.gz"),
        ("ios", "sim-arm64", "tar.gz"),
        ("android", "arm64-v8a", "tar.gz"),
        ("android", "x86_64", "tar.gz"),
    ):
        (mobile / f"a11-cpp-{version}-{plat}-{arch}.{ext}").write_bytes(b"sdk")
    (mobile / f"A11C-{version}.xcframework.zip").write_bytes(b"xcf")
    (mobile / f"a11-android-{version}.aar").write_bytes(b"aar")
    for abi in ("313", "314"):
        for plat in (
            "ios_17_4_arm64_iphoneos",
            "ios_17_4_arm64_iphonesimulator",
            "android_28_arm64_v8a",
            "android_28_x86_64",
        ):
            (
                mobile / f"a11_kit-{version}-cp{abi}-cp{abi}-{plat}.whl"
            ).write_bytes(b"mwhl")


def test_release_artifact_mobile_inventory_validation(tmp_path):
    checker = _load_release_checker()
    version = "0.5.0"
    dist = tmp_path / "dist"
    sdk = tmp_path / "sdk"
    mobile = tmp_path / "mobile"
    dist.mkdir()
    sdk.mkdir()
    mobile.mkdir()

    _populate_desktop_artifacts(version, dist, sdk)
    _populate_mobile_artifacts(version, mobile)
    checker.validate_artifacts(version, dist, sdk, mobile)

    # Missing mobile artifact must fail.
    aar = mobile / f"a11-android-{version}.aar"
    aar.unlink()
    with pytest.raises(ValueError, match="missing mobile artifacts"):
        checker.validate_artifacts(version, dist, sdk, mobile)
    aar.write_bytes(b"aar")

    # Unexpected or wrong-platform mobile artifact must fail.
    wrong = mobile / f"a11_kit-{version}-cp314-cp314-android_24_armeabi_v7a.whl"
    wrong.write_bytes(b"bad")
    with pytest.raises(ValueError, match="unexpected mobile artifacts"):
        checker.validate_artifacts(version, dist, sdk, mobile)
    wrong.unlink()

    # Mobile wheel placed inside desktop PyPI dist must fail.
    leaked = dist / f"a11_kit-{version}-cp314-cp314-android_28_arm64_v8a.whl"
    leaked.write_bytes(b"leak")
    with pytest.raises(ValueError, match="desktop PyPI dist"):
        checker.validate_artifacts(version, dist, sdk, mobile)
