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

"""Exercise native private-file publication, bounded reads and appends."""

import pytest

from a11._private_files import append, atomic_write, read
from a11.status import StatusCode, StatusException
from a11.tests.file_permissions import assert_private_file


def test_atomic_replacement_is_private_and_preserves_bytes(tmp_path):
    path = tmp_path / "private-λ-文件.json"
    path.write_bytes(b"public old content")
    atomic_write(path, b"private\x00bytes\r\n")
    assert path.read_bytes() == b"private\x00bytes\r\n"
    assert_private_file(path)
    assert list(tmp_path.iterdir()) == [path]


def test_read_preserves_bytes_and_enforces_the_limit(tmp_path):
    path = tmp_path / "private-λ-文件.json"
    data = b"private\x00bytes\r\n"
    atomic_write(path, data)
    assert read(path, len(data)) == data
    with pytest.raises(StatusException) as error:
        read(path, len(data) - 1)
    assert error.value.status.code == StatusCode.RESOURCE_EXHAUSTED
    assert path.read_bytes() == data
    atomic_write(path, b"")
    assert read(path, 0) == b""


def test_append_limits_leave_the_existing_record_unchanged(tmp_path):
    path = tmp_path / "records.jsonl"
    assert append(path, b"first\n", 12)
    assert append(path, b"last\n", 12)
    assert not append(path, b"overflow", 12)
    assert path.read_bytes() == b"first\nlast\n"
    assert_private_file(path)


def test_failed_publication_removes_its_temporary(tmp_path):
    destination = tmp_path / "directory"
    destination.mkdir()
    marker = destination / "keep"
    marker.write_bytes(b"unchanged")
    with pytest.raises(StatusException):
        atomic_write(destination, b"replacement")
    assert marker.read_bytes() == b"unchanged"
    assert list(tmp_path.iterdir()) == [destination]
