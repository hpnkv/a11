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

"""Exercise the artifact completeness check used before registry uploads."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "check_release_artifacts.py"


class ReleaseArtifactsTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        root = Path(self.temporary.name)
        self.dist = root / "dist"
        self.sdk = root / "sdk"
        self.dist.mkdir()
        self.sdk.mkdir()
        (self.dist / "a11_kit-0.11.1.tar.gz").touch()
        for abi in ("311", "312", "313", "314"):
            for platform in (
                "manylinux_2_28_x86_64",
                "manylinux_2_28_aarch64",
                "macosx_14_0_arm64",
                "win_amd64",
                "win_arm64",
            ):
                (
                    self.dist / f"a11_kit-0.11.1-cp{abi}-cp{abi}-{platform}.whl"
                ).touch()
        for suffix in (
            "linux-x86_64.tar.gz",
            "macos-arm64.tar.gz",
            "windows-x64.zip",
            "windows-arm64.zip",
        ):
            (self.sdk / f"a11-cpp-0.11.1-{suffix}").touch()

    def check_artifacts(
        self, mobile: Path | None = None, *, mobile_native_only: bool = False
    ):
        command = [
            sys.executable,
            str(SCRIPT),
            "--version",
            "0.11.1",
            "--dist",
            str(self.dist),
            "--sdk",
            str(self.sdk),
        ]
        if mobile is not None:
            command.extend(["--mobile", str(mobile)])
        if mobile_native_only:
            command.append("--mobile-native-only")
        return subprocess.run(command, capture_output=True, text=True)

    def make_mobile_dir(self, *, include_python_wheels: bool) -> Path:
        mobile = Path(self.temporary.name) / (
            "mobile-full" if include_python_wheels else "mobile-native"
        )
        mobile.mkdir(exist_ok=True)
        for name in (
            "a11-cpp-0.11.1-ios-arm64.tar.gz",
            "a11-cpp-0.11.1-ios-sim-arm64.tar.gz",
            "a11-cpp-0.11.1-android-arm64-v8a.tar.gz",
            "a11-cpp-0.11.1-android-x86_64.tar.gz",
            "A11C-0.11.1.xcframework.zip",
            "a11-android-0.11.1.aar",
        ):
            (mobile / name).touch()
        if include_python_wheels:
            for abi in ("313", "314"):
                for platform in (
                    "ios_17_4_arm64_iphoneos",
                    "ios_17_4_arm64_iphonesimulator",
                    "android_28_arm64_v8a",
                    "android_28_x86_64",
                ):
                    (
                        mobile / f"a11_kit-0.11.1-cp{abi}-cp{abi}-{platform}.whl"
                    ).touch()
        return mobile

    def test_accepts_complete_release(self):
        result = self.check_artifacts()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("20 wheels", result.stdout)

    def test_accepts_complete_mobile_release(self):
        mobile = self.make_mobile_dir(include_python_wheels=True)
        result = self.check_artifacts(mobile=mobile)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("14 mobile artifacts", result.stdout)

    def test_accepts_native_only_mobile_release(self):
        mobile = self.make_mobile_dir(include_python_wheels=False)
        result = self.check_artifacts(mobile=mobile, mobile_native_only=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("6 mobile artifacts", result.stdout)

    def test_rejects_missing_or_unexpected_mobile_artifacts(self):
        mobile = self.make_mobile_dir(include_python_wheels=False)
        (mobile / "A11C-0.11.1.xcframework.zip").unlink()
        missing = self.check_artifacts(mobile=mobile, mobile_native_only=True)
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("missing mobile artifacts", missing.stderr)
        (mobile / "A11C-0.11.1.xcframework.zip").touch()

        extra = mobile / "a11-android-0.11.0.aar"
        extra.touch()
        unexpected = self.check_artifacts(
            mobile=mobile, mobile_native_only=True
        )
        self.assertNotEqual(unexpected.returncode, 0)
        self.assertIn("unexpected mobile artifacts", unexpected.stderr)
        extra.unlink()

    def test_rejects_mobile_wheel_in_desktop_dist(self):
        wheel = (
            self.dist
            / "a11_kit-0.11.1-cp314-cp314-android_28_arm64_v8a.whl"
        )
        wheel.touch()
        result = self.check_artifacts()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("desktop PyPI dist", result.stderr)
        wheel.unlink()

    def test_rejects_a_missing_platform_or_python_abi(self):
        for path in sorted(self.dist.iterdir()):
            with self.subTest(path=path.name):
                path.unlink()
                result = self.check_artifacts()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Incomplete release artifacts", result.stderr)
                path.touch()

    def test_rejects_a_missing_cpp_archive(self):
        for path in sorted(self.sdk.iterdir()):
            with self.subTest(path=path.name):
                path.unlink()
                self.assertNotEqual(self.check_artifacts().returncode, 0)
                path.touch()

    def test_rejects_unexpected_versions_and_universal_wheels(self):
        for name in (
            "a11_kit-0.11.0-cp314-cp314-win_amd64.whl",
            "a11_kit-0.11.1-cp314-cp314-macosx_14_0_universal2.whl",
            "a11_kit-0.11.1-cp314-cp314t-win_arm64.whl",
        ):
            with self.subTest(name=name):
                path = self.dist / name
                path.touch()
                result = self.check_artifacts()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("unexpected Python distributions", result.stderr)
                path.unlink()

    def test_rejects_duplicate_platform_tags(self):
        (self.dist / "a11_kit-0.11.1-cp314-cp314-macosx_15_0_arm64.whl").touch()
        result = self.check_artifacts()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("expected one", result.stderr)


if __name__ == "__main__":
    unittest.main()
