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


MOBILE_CPP_TARGETS = (
    ("ios", "arm64", "tar.gz"),
    ("ios", "sim-arm64", "tar.gz"),
    ("android", "arm64-v8a", "tar.gz"),
    ("android", "x86_64", "tar.gz"),
)

MOBILE_PYTHON_PLATFORMS = (
    "ios_17_4_arm64_iphoneos",
    "ios_17_4_arm64_iphonesimulator",
    "android_28_arm64_v8a",
    "android_28_x86_64",
)


def validate_mobile_artifacts(
    version: str, mobile: Path, *, include_python_wheels: bool = True
) -> None:
    """Require the exact mobile C++, Swift, Kotlin AAR, and optional Python inventory."""
    actual = {path.name for path in mobile.iterdir() if path.is_file()}
    expected = {
        f"a11-cpp-{version}-{platform}-{arch}.{extension}"
        for platform, arch, extension in MOBILE_CPP_TARGETS
    }
    expected.add(f"A11C-{version}.xcframework.zip")
    expected.add(f"a11-android-{version}.aar")
    if include_python_wheels:
        for abi in ("313", "314"):
            for platform in MOBILE_PYTHON_PLATFORMS:
                expected.add(
                    f"a11_kit-{version}-cp{abi}-cp{abi}-{platform}.whl"
                )

    problems = []
    if expected - actual:
        problems.append(f"missing mobile artifacts: {sorted(expected - actual)}")
    if actual - expected:
        problems.append(
            f"unexpected mobile artifacts: {sorted(actual - expected)}"
        )
    if problems:
        raise ValueError(
            "Incomplete mobile release artifacts:\n" + "\n".join(problems)
        )


def validate_artifacts(
    version: str,
    dist: Path,
    sdk: Path,
    mobile: Path | None = None,
    *,
    mobile_include_python: bool = True,
) -> None:
    """Reject missing, duplicate, or unexpected release distributions."""
    distributions = {path.name for path in dist.iterdir() if path.is_file()}
    archives = {path.name for path in sdk.iterdir() if path.is_file()}
    expected_distributions = {f"a11_kit-{version}.tar.gz"}
    problems = []
    mobile_in_dist = [
        name
        for name in sorted(distributions)
        if any(tag in name for tag in ("-ios_", "-android_"))
    ]
    if mobile_in_dist:
        problems.append(
            "mobile wheels must not be placed in desktop PyPI dist: "
            f"{mobile_in_dist}"
        )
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
    if mobile is not None:
        validate_mobile_artifacts(
            version, mobile, include_python_wheels=mobile_include_python
        )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--dist", type=Path, required=True)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--mobile", type=Path, default=None)
    parser.add_argument(
        "--mobile-native-only",
        action="store_true",
        help="Validate only the 6 native mobile artifacts (C++ SDKs, XCFramework, AAR).",
    )
    args = parser.parse_args()
    try:
        validate_artifacts(
            args.version,
            args.dist,
            args.sdk,
            args.mobile,
            mobile_include_python=not args.mobile_native_only,
        )
    except (ValueError, OSError) as error:
        raise SystemExit(str(error)) from error
    if args.mobile is not None:
        mobile_count = 6 if args.mobile_native_only else 14
        print(
            "Verified 20 desktop wheels, one source distribution, four "
            f"desktop C++ archives, and {mobile_count} mobile artifacts"
        )
    else:
        print(
            "Verified 20 wheels, one source distribution, and four C++ archives"
        )


if __name__ == "__main__":
    main()
