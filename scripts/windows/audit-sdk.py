#!/usr/bin/env python3
# Copyright 2026 The A11 Authors
# SPDX-License-Identifier: Apache-2.0

"""Inspect Windows SDK archives, PE imports and relocation metadata."""

import argparse
import importlib.util
from pathlib import Path
import re


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path)
    parser.add_argument(
        "--architecture", required=True, choices=("arm64", "x64")
    )
    parser.add_argument("--forbidden-prefix", action="append", default=[])
    options = parser.parse_args()
    prefix = options.prefix.resolve()
    spec = importlib.util.spec_from_file_location(
        "wheel_audit", Path(__file__).resolve().parents[1] / "audit_wheel.py"
    )
    audit = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(audit)
    expected = {
        "arm64": "IMAGE_FILE_MACHINE_ARM64",
        "x64": "IMAGE_FILE_MACHINE_AMD64",
    }[options.architecture]
    core = prefix / "lib/a11_core.lib"
    report = audit._llvm_readobj("--file-headers", str(core))
    machines = set(re.findall(r"^  Machine: (\S+)", report, re.MULTILINE))
    if machines != {expected}:
        raise RuntimeError(f"SDK archive has unexpected machines: {machines}")
    tag = "win_arm64" if options.architecture == "arm64" else "win_amd64"
    images = 0
    for path in prefix.rglob("*"):
        if path.suffix.lower() == ".pyd":
            raise RuntimeError(f"C++ SDK contains a Python extension: {path}")
        if path.suffix.lower() in {".exe", ".dll"}:
            audit._audit_windows(path, tag, "")
            images += 1
        if path.suffix.lower() in {".cmake", ".pc"}:
            text = (
                path.read_text(encoding="utf-8-sig").replace("\\", "/").lower()
            )
            for forbidden in options.forbidden_prefix:
                if forbidden and forbidden.replace("\\", "/").lower() in text:
                    raise RuntimeError(
                        f"SDK metadata retains {forbidden}: {path}"
                    )
    print(
        f"PASS {expected} static core, {images} PE images and relocated"
        " metadata"
    )


if __name__ == "__main__":
    main()
