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

"""Persist creator-private bytes through A11's native file resources."""

from __future__ import annotations

import os

from a11 import _native


def read(path: str | os.PathLike[str], max_bytes: int) -> bytes:
    """Read bounded bytes, including a concurrently published replacement."""
    return _native._read_private_file(os.fspath(path), max_bytes)


def atomic_write(path: str | os.PathLike[str], data: bytes) -> None:
    """Publish a durable replacement accessible only to its creator."""
    _native._write_private_file(os.fspath(path), data)


def append(path: str | os.PathLike[str], data: bytes, max_bytes: int) -> bool:
    """Append within a byte limit under a caller-owned writer lock."""
    return _native._append_private_file(os.fspath(path), data, max_bytes)
