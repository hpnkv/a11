"""Verify private native file access across Windows users."""

from __future__ import annotations

import argparse
import json
import platform
import sys
from pathlib import Path

from a11 import _native
from a11._private_files import atomic_write


def denied(path: Path) -> None:
    """Require an actual read denial on an existing file."""
    try:
        path.read_bytes()
    except PermissionError:
        return
    raise AssertionError(f"Another user's private file was readable: {path}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("role", choices=("owner", "client", "verify"))
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    root = args.root
    if args.role == "owner":
        atomic_write(root / "owner-private.bin", b"A11 owner private bytes")
        (root / "public.bin").write_bytes(b"A11 public control")
    elif args.role == "client":
        assert (root / "public.bin").read_bytes() == b"A11 public control"
        denied(root / "owner-private.bin")
        path = root / "client" / "client-private.bin"
        atomic_write(path, b"A11 client private bytes")
        assert path.read_bytes() == b"A11 client private bytes"
        result = {
            "python": sys.version,
            "architecture": platform.machine(),
            "extension": _native.__file__,
            "public_control": "read",
            "other_user_private": "permission_denied",
            "own_private": "read_write",
        }
        (root / "client" / "result.json").write_text(
            json.dumps(result, indent=2)
        )
    else:
        assert (
            root / "owner-private.bin"
        ).read_bytes() == b"A11 owner private bytes"
        denied(root / "client" / "client-private.bin")
    print(f"PASS private-file {args.role}")


if __name__ == "__main__":
    main()
