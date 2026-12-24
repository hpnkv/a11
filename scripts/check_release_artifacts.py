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

"""Require the complete Python and C++ release matrix before publishing."""

import argparse
import fnmatch
from pathlib import Path


def validate_artifacts(version: str, dist: Path, sdk: Path) -> None:
    """Reject missing, duplicate, or unexpected release distributions."""
    distributions = {path.name for path in dist.iterdir() if path.is_file()}
    archives = {path.name for path in sdk.iterdir() if path.is_file()}
    expected_distributions = {f"a11_kit-{version}.tar.gz"}
    problems = []
    for abi in ("311", "312", "313", "314"):
        for platform in (
            "manylinux_2_28_x86_64*",
            "manylinux_2_28_aarch64*",
            "macosx_*_arm64",
            "win_amd64",
            "win_arm64",
        ):
            pattern = f"a11_kit-{version}-cp{abi}-cp{abi}-{platform}.whl"
            matches = fnmatch.filter(distributions, pattern)
            if len(matches) != 1:
                problems.append(
                    f"expected one {pattern}, found {sorted(matches)}"
                )
            expected_distributions.update(matches)
    expected_archives = {
        f"a11-cpp-{version}-{platform}-{arch}.{extension}"
        for platform, arch, extension in (
            ("linux", "x86_64", "tar.gz"),
            ("macos", "arm64", "tar.gz"),
            ("windows", "x64", "zip"),
            ("windows", "arm64", "zip"),
        )
    }
    for kind, actual, expected in (
        ("Python distributions", distributions, expected_distributions),
        ("C++ archives", archives, expected_archives),
    ):
        if expected - actual:
            problems.append(f"missing {kind}: {sorted(expected - actual)}")
        if actual - expected:
            problems.append(f"unexpected {kind}: {sorted(actual - expected)}")
    if problems:
        raise ValueError(
            "Incomplete release artifacts:\n" + "\n".join(problems)
        )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--dist", type=Path, required=True)
    parser.add_argument("--sdk", type=Path, required=True)
    args = parser.parse_args()
    try:
        validate_artifacts(args.version, args.dist, args.sdk)
    except (ValueError, OSError) as error:
        raise SystemExit(str(error)) from error
    print("Verified 20 wheels, one source distribution, and four C++ archives")


if __name__ == "__main__":
    main()
