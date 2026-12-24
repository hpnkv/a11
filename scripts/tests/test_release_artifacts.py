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

    def check_artifacts(self):
        return subprocess.run(
            [
                sys.executable,
                str(SCRIPT),
                "--version",
                "0.11.1",
                "--dist",
                str(self.dist),
                "--sdk",
                str(self.sdk),
            ],
            capture_output=True,
            text=True,
        )

    def test_accepts_complete_release(self):
        result = self.check_artifacts()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("20 wheels", result.stdout)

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
