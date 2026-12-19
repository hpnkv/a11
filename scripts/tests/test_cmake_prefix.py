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

"""Verify relocatable dependency metadata and unchanged-file timestamps."""

from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "relocate_cmake_prefix.cmake"


class CMakePrefixTest(unittest.TestCase):
    def test_relocation_preserves_unchanged_files(self):
        with tempfile.TemporaryDirectory() as temporary:
            prefix = Path(temporary) / "prefix with spaces"
            prefix_text = prefix.as_posix()
            metadata = prefix / "lib/cmake/example/Targets.cmake"
            metadata.parent.mkdir(parents=True)
            metadata.write_text(
                f'set(includes "{prefix_text}/include")\n'
                'set(frameworks "/Applications/Xcode.app/Contents/Developer/'
                "Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk/System/"
                'Library/Frameworks/CoreAudio.framework")\n'
            )
            pkgconfig = prefix / "lib/pkgconfig/example.pc"
            pkgconfig.parent.mkdir(parents=True)
            pkgconfig.write_text(f"prefix={prefix_text}\n")
            build = prefix / ".a11-build/build.cmake"
            build.parent.mkdir()
            build.write_text(f'set(build_prefix "{prefix_text}")\n')
            command = [
                "cmake",
                f"-DA11_RELOCATE_PREFIX={prefix}",
                "-P",
                str(SCRIPT),
            ]
            subprocess.run(command, check=True)
            self.assertIn(
                "${CMAKE_CURRENT_LIST_DIR}/../../../include",
                metadata.read_text(),
            )
            self.assertIn("-framework CoreAudio", metadata.read_text())
            self.assertEqual(
                pkgconfig.read_text(), "prefix=${pcfiledir}/../..\n"
            )
            self.assertIn(prefix_text, build.read_text())
            timestamps = [
                path.stat().st_mtime_ns for path in (metadata, pkgconfig)
            ]
            subprocess.run(command, check=True)
            self.assertEqual(
                [path.stat().st_mtime_ns for path in (metadata, pkgconfig)],
                timestamps,
            )


if __name__ == "__main__":
    unittest.main()
