// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import {
  BIN_OP,
  BinReader,
  readChunkFast,
  readNodeFragment,
  writeChunk,
  writeNodeFragment,
} from './bin_codec.mjs';

let cachedChunkFactories = null;
let cachedChunkReader = null;
function chunkReaderFor(factories) {
  if (factories !== cachedChunkFactories) {
    cachedChunkFactories = factories;
    cachedChunkReader = (heap, addr, len, nodeBuf) =>
      readChunkFast(heap, addr, len, nodeBuf, factories);
  }
  return cachedChunkReader;
}

const readU32LE = (heap, addr) =>
  (heap[addr] | (heap[addr + 1] << 8) | (heap[addr + 2] << 16) |
    (heap[addr + 3] << 24)) >>> 0;

const emptyObj = () => ({});

// Prototype-backed handle avoids 30 per-port closure allocations on hot paths.
class NativeNodeHandle {
  constructor(command, id, scopeId, ownerActionId, execBin, initialHandle) {
    this._command = command;
    this.id = id;
    this._scopeId = scopeId;
    this._ownerActionId = ownerActionId;
    this._owner = ownerActionId ?? '';
    this._scope = scopeId ?? '';
    this._execBin = execBin;
    this._nodeHandle = initialHandle;
    this.putChunkFast = execBin?.putChunkFastSync
      ? this._putChunkFast.bind(this)
      : undefined;
    this.putChunkBin = execBin ? this._putChunkBin.bind(this) : undefined;
    this.putFragmentBin = execBin ? this._putFragmentBin.bind(this) : undefined;
    this.finalizeChunkBin = execBin
      ? this._finalizeChunkBin.bind(this)
      : undefined;
    this.nextChunkFast = execBin?.nextChunkFastSync
      ? this._nextChunkFast.bind(this)
      : undefined;
    this.nextChunkBin = execBin ? this._nextChunkBin.bind(this) : undefined;
    this.nextFragmentBin = execBin
      ? this._nextFragmentBin.bind(this)
      : undefined;
  }

  _writeTarget(w) {
    w.writeU32(this._nodeHandle);
    if (this._nodeHandle === 0) {
      w.writeString(this.id);
      w.writeString(this._owner);
      w.writeString(this._scope);
    }
  }

  _send(request, options) {
    if (this._scopeId) request.scopeId = this._scopeId;
    if (this._ownerActionId) request.ownerActionId = this._ownerActionId;
    return this._command(request, options);
  }

  ready() {
    return this._send({operation: 'node_get', id: this.id});
  }

  ref(options) {
    const req = {operation: 'node_ref', id: this.id};
    if (options !== undefined) Object.assign(req, options);
    return this._send(req, options);
  }

  putChunk(chunk, options) {
    return this._send({
      operation: 'node_put',
      id: this.id,
      chunk,
      sequence: options?.sequence ?? null,
      final: options?.final ?? false,
    }, options);
  }

  _putChunkFast(chunk, seq, isFinal, signal) {
    if (this._nodeHandle === 0 ||
        (chunk.ref !== undefined && chunk.ref.length > 0)) {
      return undefined;
    }
    const meta = chunk.metadata;
    if (meta !== null && meta !== undefined) {
      if (meta.timestamp !== null && meta.timestamp !== undefined) {
        return undefined;
      }
      const attrs = meta._attributes !== undefined
        ? meta._attributes
        : meta.attributes;
      if (attrs !== null && attrs !== undefined && attrs.size > 0) {
        return undefined;
      }
    }
    const hasSeq = seq !== undefined && seq !== null;
    const flags = (hasSeq ? 1 : 0) | (isFinal ? 2 : 0) |
      (meta !== null && meta !== undefined ? 4 : 0);
    return this._execBin.putChunkFastSync(
      this._nodeHandle,
      flags,
      hasSeq ? seq : 0,
      meta !== null && meta !== undefined ? (meta.mimetype ?? '') : '',
      chunk.data,
      signal,
    );
  }

  _putChunkBin(chunk, options) {
    const hasSeq = options?.sequence !== undefined && options.sequence !== null;
    const isFinal = options?.final === true;
    if (this._nodeHandle !== 0 && this._execBin.putChunkFast !== undefined &&
        (chunk.ref === undefined || chunk.ref.length === 0)) {
      const meta = chunk.metadata;
      const attrs = meta !== null && meta !== undefined
        ? (meta._attributes !== undefined ? meta._attributes : meta.attributes)
        : null;
      if (meta === null || meta === undefined ||
          ((meta.timestamp === null || meta.timestamp === undefined) &&
           (attrs === null || attrs === undefined || attrs.size === 0))) {
        const flags = (hasSeq ? 1 : 0) | (isFinal ? 2 : 0) |
          (meta !== null && meta !== undefined ? 4 : 0);
        const fast = this._execBin.putChunkFast(
          this._nodeHandle,
          flags,
          hasSeq ? options.sequence : 0,
          meta !== null && meta !== undefined ? (meta.mimetype ?? '') : '',
          chunk.data,
          options,
        );
        if (fast !== null) return fast;
      }
    }
    return this._execBin(
      BIN_OP.NODE_PUT_CHUNK,
      w => {
        this._writeTarget(w);
        w.writeU8((hasSeq ? 1 : 0) | (isFinal ? 2 : 0));
        if (hasSeq) w.writeU32(options.sequence);
        writeChunk(w, chunk);
      },
      readU32LE,
      options,
    );
  }

  putFragment(fragment, options) {
    return this._send({
      operation: 'node_put_fragment',
      id: this.id,
      fragment,
    }, options);
  }

  _putFragmentBin(fragment, isNodeRef, options) {
    return this._execBin(
      BIN_OP.NODE_PUT_FRAGMENT,
      w => {
        this._writeTarget(w);
        writeNodeFragment(w, fragment, isNodeRef);
      },
      readU32LE,
      options,
    );
  }

  finalize(value = {}, options) {
    if (value.signal && Object.keys(value).length === 1) {
      options = value;
      value = {};
    }
    if (this._execBin && value.chunk === undefined &&
        value.reference === undefined) {
      const close = value.close !== false;
      const wait = value.wait !== false;
      const hasSeq = value.sequence !== undefined && value.sequence !== null;
      const res = this._execBin(
        BIN_OP.NODE_FINALIZE,
        w => {
          this._writeTarget(w);
          w.writeU8((close ? 1 : 0) | (wait ? 2 : 0) | (hasSeq ? 4 : 0));
          if (hasSeq) w.writeU32(value.sequence);
        },
        emptyObj,
        options,
      );
      if (res !== null) return res;
    }
    const req = {operation: 'node_finalize', id: this.id};
    Object.assign(req, value);
    return this._send(req, options);
  }

  _finalizeChunkBin(chunk, opts, options) {
    const close = opts?.close !== false;
    const wait = opts?.wait !== false;
    const hasSeq = opts?.sequence !== undefined && opts.sequence !== null;
    return this._execBin(
      BIN_OP.NODE_FINALIZE,
      w => {
        this._writeTarget(w);
        w.writeU8((close ? 1 : 0) | (wait ? 2 : 0) | (hasSeq ? 4 : 0) | 8);
        if (hasSeq) w.writeU32(opts.sequence);
        writeChunk(w, chunk);
      },
      emptyObj,
      options,
    );
  }

  nextChunk(options) {
    const req = {operation: 'node_next', id: this.id};
    if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
    return this._send(req, options);
  }

  _nextChunkFast(factories, timeoutMs, signal) {
    if (this._nodeHandle === 0) return undefined;
    return this._execBin.nextChunkFastSync(
      this._nodeHandle,
      chunkReaderFor(factories),
      timeoutMs,
      signal,
    );
  }

  _nextChunkBin(factories, options) {
    const reader = chunkReaderFor(factories);
    if (this._nodeHandle !== 0 && this._execBin.nextChunkFast !== undefined) {
      return this._execBin.nextChunkFast(this._nodeHandle, reader, options);
    }
    const hasTimeout = options?.timeoutMs !== undefined;
    return this._execBin(
      BIN_OP.NODE_NEXT_CHUNK,
      w => {
        this._writeTarget(w);
        if (hasTimeout) {
          w.writeU8(1);
          w.writeF64(options.timeoutMs);
        } else {
          w.writeU8(0);
        }
      },
      reader,
      options,
    );
  }

  nextFragment(options) {
    const req = {operation: 'node_next_fragment', id: this.id};
    if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
    return this._send(req, options);
  }

  _nextFragmentBin(factories, options) {
    const hasTimeout = options?.timeoutMs !== undefined;
    return this._execBin(
      BIN_OP.NODE_NEXT_FRAGMENT,
      w => {
        this._writeTarget(w);
        if (hasTimeout) {
          w.writeU8(1);
          w.writeF64(options.timeoutMs);
        } else {
          w.writeU8(0);
        }
      },
      (heap, addr, len, nodeBuf) => readNodeFragment(
        new BinReader(heap, addr, len, nodeBuf), factories),
      options,
    );
  }

  close(options) {
    return this._send({operation: 'node_close', id: this.id}, options);
  }

  clearData(sequence) {
    return this._send({operation: 'node_clear_data', id: this.id, sequence});
  }

  abortWithStatus(status, options) {
    return this._send({operation: 'node_abort', id: this.id, status}, options);
  }

  state(options) {
    return this._send({operation: 'node_state', id: this.id}, options);
  }

  readerOptions(options) {
    return this._send({operation: 'node_reader_options', id: this.id}, options);
  }

  setReaderOptions(options) {
    return this._send({
      operation: 'node_set_reader_options',
      id: this.id,
      options,
    });
  }

  resetReader(options) {
    return this._send({
      operation: 'node_reset_reader',
      id: this.id,
      options,
    });
  }

  writerOptions(options) {
    return this._send({operation: 'node_writer_options', id: this.id}, options);
  }

  setWriterOptions(options) {
    return this._send({
      operation: 'node_set_writer_options',
      id: this.id,
      options,
    });
  }

  isWritable(options) {
    return this._send({operation: 'node_is_writable', id: this.id}, options);
  }

  waitForBufferToDrain(options) {
    const req = {operation: 'node_wait_for_buffer_to_drain', id: this.id};
    if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
    return this._send(req, options);
  }

  cancelReader(options) {
    return this._send({operation: 'node_cancel_reader', id: this.id}, options);
  }

  cancelWriter(options) {
    return this._send({operation: 'node_cancel_writer', id: this.id}, options);
  }

  cancel(options) {
    return this._send({operation: 'node_cancel', id: this.id}, options);
  }
}

export function createNativeNode(command, id, scopeId, ownerActionId, execBin = null,
    initialHandle = 0) {
  if (typeof id !== 'string' || !id) throw new TypeError('node id is required');
  return new NativeNodeHandle(
    command, id, scopeId, ownerActionId, execBin, initialHandle);
}
