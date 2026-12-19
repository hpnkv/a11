# Copyright 2026 The A11 Authors
# SPDX-License-Identifier: Apache-2.0

"""Round-trip an opaque native filename through real filesystem actions."""

import os

import msgpack
import pytest

import a11
from a11 import flow
from a11.status import StatusCode, StatusException


async def _invoke(registry, name, inputs):
    schema = registry.get_schema(name)
    assert not inputs.keys() - schema.inputs.keys()
    action = registry.make_action(name)
    action.run_in_background()
    for name in schema.inputs:
        node = action[name]
        if name in inputs:
            value = inputs[name]
            if isinstance(value, bytes):
                await node.put_chunk(
                    a11.Chunk(
                        metadata=a11.ChunkMetadata(
                            mimetype="application/octet-stream"
                        ),
                        data=value,
                    )
                )
                await node.finalize()
            else:
                await node.finalize(value)
        else:
            await node.finalize()
    await action.wait()
    return action


@pytest.mark.asyncio
@pytest.mark.parametrize("opaque", [False, True])
async def test_native_filename_is_listed_read_and_written(tmp_path, opaque):
    name = "unicode-λ-雪-😀.bin"
    if opaque:
        name = (
            "opaque-\ud800.bin"
            if os.name == "nt"
            else os.fsdecode(b"opaque-\xff.bin")
        )
    filename = tmp_path / name
    try:
        filename.write_bytes(b"original bytes")
    except OSError as error:
        pytest.skip(f"Native filesystem rejected the opaque name: {error}")
    registry = a11.ActionRegistry()
    flow.register_standard_actions(
        registry,
        [str(tmp_path)],
        allow_write=True,
        current_directory=str(tmp_path),
    )
    if opaque:
        with pytest.raises(StatusException) as refused:
            await _invoke(registry, "list_directory", {"path": str(tmp_path)})
        assert refused.value.status.code == StatusCode.INVALID_ARGUMENT
    else:
        await _invoke(registry, "list_directory", {"path": str(tmp_path)})
    listing = await _invoke(
        registry,
        "list_directory",
        {"path": str(tmp_path), "options": {"encoding": "msgpack"}},
    )
    chunk = await listing["entries"].next_chunk()
    assert chunk is not None
    entry = msgpack.unpackb(chunk.data, raw=True)
    path = entry[b"path"]
    assert isinstance(path, bytes)
    read = await _invoke(
        registry,
        "read_file",
        {"path": path, "options": {"encoding": "msgpack"}},
    )
    payload = await read["bytes"].next_chunk()
    assert payload is not None and payload.data == b"original bytes"
    await _invoke(
        registry,
        "write_file",
        {
            "path": path,
            "content": b"changed bytes",
            "options": {"encoding": "msgpack"},
        },
    )
    assert filename.read_bytes() == b"changed bytes"
    filename.unlink()
    with pytest.raises(StatusException) as missing:
        await _invoke(
            registry,
            "read_file",
            {"path": path, "options": {"encoding": "msgpack"}},
        )
    assert missing.value.status.code == StatusCode.NOT_FOUND
    assert str(missing.value)
    restricted = tmp_path / "restricted"
    restricted.mkdir()
    other = a11.ActionRegistry()
    flow.register_standard_actions(
        other, [str(restricted)], current_directory=str(restricted)
    )
    with pytest.raises(StatusException) as denied:
        await _invoke(
            other,
            "read_file",
            {"path": path, "options": {"encoding": "msgpack"}},
        )
    assert denied.value.status.code == StatusCode.PERMISSION_DENIED
    assert str(denied.value)
