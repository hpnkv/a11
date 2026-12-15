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

"""Exercise the production OpenTelemetry fetch with unavailable submodules."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def run(*command, cwd=None):
    return subprocess.run(
        command, cwd=cwd, check=True, text=True, capture_output=True
    ).stdout


class DependencyFetchTest(unittest.TestCase):
    @unittest.skipUnless(
        shutil.which("cmake") and shutil.which("git"), "requires CMake and git"
    )
    def test_telemetry_clone_does_not_fetch_unused_submodules(self):
        declaration = re.search(
            r"FetchContent_Declare\(\s*opentelemetry-cpp\b[^)]+\)",
            (ROOT / "cpp/cmake/Dependencies.cmake").read_text(),
        )
        self.assertIsNotNone(declaration)
        with tempfile.TemporaryDirectory(
            prefix="a11-telemetry-fetch-"
        ) as temporary:
            root = Path(temporary)
            source = root / "telemetry"
            source.mkdir()
            (source / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION"
                " 3.28)\nproject(telemetry_fixture LANGUAGES NONE)\nfile(WRITE"
                ' "${CMAKE_BINARY_DIR}/telemetry-available" "ready")\n'
            )
            run("git", "init", "--quiet", str(source))
            run("git", "-C", str(source), "config", "user.name", "A11 fixture")
            run(
                "git",
                "-C",
                str(source),
                "config",
                "user.email",
                "fixture@example.invalid",
            )
            run("git", "-C", str(source), "add", "CMakeLists.txt")
            run("git", "-C", str(source), "commit", "--quiet", "-m", "fixture")
            revision = run(
                "git", "-C", str(source), "rev-parse", "HEAD"
            ).strip()
            (source / ".gitmodules").write_text(
                '[submodule "third_party/nlohmann-json"]\n'
                "path = third_party/nlohmann-json\n"
                f'url = {(root / "unavailable-json.git").as_uri()}\n'
            )
            run("git", "-C", str(source), "add", ".gitmodules")
            run(
                "git",
                "-C",
                str(source),
                "update-index",
                "--add",
                "--cacheinfo",
                "160000",
                revision,
                "third_party/nlohmann-json",
            )
            run(
                "git",
                "-C",
                str(source),
                "commit",
                "--quiet",
                "-m",
                "unavailable submodule",
            )
            run("git", "-C", str(source), "tag", "v1.16.1")
            project = root / "project"
            project.mkdir()
            fetch = declaration.group().replace(
                "https://github.com/open-telemetry/opentelemetry-cpp.git",
                source.as_uri(),
            )
            (project / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.28)\n"
                "project(fetch_fixture LANGUAGES NONE)\n"
                "include(FetchContent)\n"
                + fetch
                + "\nFetchContent_MakeAvailable(opentelemetry-cpp)\n"
            )
            build = root / "build"
            environment = dict(os.environ, GIT_ALLOW_PROTOCOL="file")
            configured = subprocess.run(
                ["cmake", "-S", str(project), "-B", str(build)],
                env=environment,
                text=True,
                capture_output=True,
            )
            self.assertEqual(
                configured.returncode, 0, configured.stdout + configured.stderr
            )
            self.assertEqual(
                (build / "telemetry-available").read_text(), "ready"
            )
            self.assertFalse(
                (
                    build
                    / "_deps/opentelemetry-cpp-src/third_party/nlohmann-json/.git"
                ).exists()
            )
            # A second configure reuses the same clone without new fetches.
            run("cmake", "-S", str(project), "-B", str(build))
            # The same fixture fails with CMake's default recursive clone.
            (project / "CMakeLists.txt").write_text(
                (project / "CMakeLists.txt")
                .read_text()
                .replace('GIT_SUBMODULES ""', "")
            )
            unbounded = subprocess.run(
                ["cmake", "-S", str(project), "-B", str(root / "unbounded")],
                env=environment,
                text=True,
                capture_output=True,
            )
            self.assertNotEqual(unbounded.returncode, 0)
            self.assertIn(
                "unavailable-json.git", unbounded.stdout + unbounded.stderr
            )


if __name__ == "__main__":
    unittest.main()
