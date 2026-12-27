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

export function createNativeNode(command, id, scopeId, ownerActionId, execBin = null,
    initialHandle = 0) {
  if (typeof id !== 'string' || !id) throw new TypeError('node id is required');
  const owner = ownerActionId ?? '';
  const scope = scopeId ?? '';
  let nodeHandle = initialHandle;
  const writeTarget = w => {
    w.writeU32(nodeHandle);
    if (nodeHandle === 0) {
      w.writeString(id);
      w.writeString(owner);
      w.writeString(scope);
    }
  };
  const send = (request, options) => {
    if (scopeId) request.scopeId = scopeId;
    if (ownerActionId) request.ownerActionId = ownerActionId;
    return command(request, options);
  };
  return Object.freeze({
    id,
    ready: () => send({operation: 'node_get', id}),
    ref: (options) => {
      const req = {operation: 'node_ref', id};
      if (options !== undefined) Object.assign(req, options);
      return send(req, options);
    },
    putChunk: (chunk, options) => send({
      operation: 'node_put',
      id,
      chunk,
      sequence: options?.sequence ?? null,
      final: options?.final ?? false,
    }, options),
    putChunkFast: execBin?.putChunkFastSync ? (chunk, seq, isFinal, signal) => {
      if (nodeHandle === 0 || (chunk.ref !== undefined && chunk.ref.length > 0)) {
        return undefined;
      }
      const meta = chunk.metadata;
      if (meta !== null && meta !== undefined) {
        if (meta.timestamp !== null && meta.timestamp !== undefined) return undefined;
        const attrs = meta._attributes !== undefined ? meta._attributes : meta.attributes;
        if (attrs !== null && attrs !== undefined && attrs.size > 0) return undefined;
      }
      const hasSeq = seq !== undefined && seq !== null;
      const flags = (hasSeq ? 1 : 0) | (isFinal ? 2 : 0) |
        (meta !== null && meta !== undefined ? 4 : 0);
      return execBin.putChunkFastSync(
        nodeHandle,
        flags,
        hasSeq ? seq : 0,
        meta !== null && meta !== undefined ? (meta.mimetype ?? '') : '',
        chunk.data,
        signal,
      );
    } : undefined,
    putChunkBin: execBin ? (chunk, options) => {
      const hasSeq = options?.sequence !== undefined && options.sequence !== null;
      const isFinal = options?.final === true;
      if (nodeHandle !== 0 && execBin.putChunkFast !== undefined &&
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
          const fast = execBin.putChunkFast(
            nodeHandle,
            flags,
            hasSeq ? options.sequence : 0,
            meta !== null && meta !== undefined ? (meta.mimetype ?? '') : '',
            chunk.data,
            options,
          );
          if (fast !== null) return fast;
        }
      }
      return execBin(
        BIN_OP.NODE_PUT_CHUNK,
        w => {
          writeTarget(w);
          w.writeU8((hasSeq ? 1 : 0) | (isFinal ? 2 : 0));
          if (hasSeq) w.writeU32(options.sequence);
          writeChunk(w, chunk);
        },
        (heap, addr) => (heap[addr] | (heap[addr + 1] << 8) |
          (heap[addr + 2] << 16) | (heap[addr + 3] << 24)) >>> 0,
        options,
      );
    } : undefined,
    putFragment: (fragment, options) => send({
      operation: 'node_put_fragment',
      id,
      fragment,
    }, options),
    putFragmentBin: execBin ? (fragment, isNodeRef, options) => execBin(
      BIN_OP.NODE_PUT_FRAGMENT,
      w => {
        writeTarget(w);
        writeNodeFragment(w, fragment, isNodeRef);
      },
      (heap, addr) => new DataView(heap.buffer, addr, 4).getUint32(0, true),
      options,
    ) : undefined,
    finalize: (value = {}, options) => {
      if (value.signal && Object.keys(value).length === 1) {
        options = value;
        value = {};
      }
      if (execBin && value.chunk === undefined && value.reference === undefined) {
        const close = value.close !== false;
        const wait = value.wait !== false;
        const hasSeq = value.sequence !== undefined && value.sequence !== null;
        const res = execBin(
          BIN_OP.NODE_FINALIZE,
          w => {
            writeTarget(w);
            w.writeU8((close ? 1 : 0) | (wait ? 2 : 0) | (hasSeq ? 4 : 0));
            if (hasSeq) w.writeU32(value.sequence);
          },
          () => ({}),
          options,
        );
        if (res !== null) return res;
      }
      const req = {operation: 'node_finalize', id};
      Object.assign(req, value);
      return send(req, options);
    },
    finalizeChunkBin: execBin ? (chunk, opts, options) => {
      const close = opts?.close !== false;
      const wait = opts?.wait !== false;
      const hasSeq = opts?.sequence !== undefined && opts.sequence !== null;
      return execBin(
        BIN_OP.NODE_FINALIZE,
        w => {
          writeTarget(w);
          w.writeU8((close ? 1 : 0) | (wait ? 2 : 0) | (hasSeq ? 4 : 0) | 8);
          if (hasSeq) w.writeU32(opts.sequence);
          writeChunk(w, chunk);
        },
        () => ({}),
        options,
      );
    } : undefined,
    nextChunk: (options) => {
      const req = {operation: 'node_next', id};
      if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
      return send(req, options);
    },
    nextChunkFast: execBin?.nextChunkFastSync ? (factories, timeoutMs, signal) => {
      if (nodeHandle === 0) return undefined;
      return execBin.nextChunkFastSync(
        nodeHandle,
        (heap, addr, len, nodeBuf) => readChunkFast(heap, addr, len, nodeBuf, factories),
        timeoutMs,
        signal,
      );
    } : undefined,
    nextChunkBin: execBin ? (factories, options) => {
      if (nodeHandle !== 0 && execBin.nextChunkFast !== undefined) {
        return execBin.nextChunkFast(
          nodeHandle,
          (heap, addr, len, nodeBuf) => readChunkFast(heap, addr, len, nodeBuf, factories),
          options,
        );
      }
      const hasTimeout = options?.timeoutMs !== undefined;
      return execBin(
        BIN_OP.NODE_NEXT_CHUNK,
        w => {
          writeTarget(w);
          if (hasTimeout) {
            w.writeU8(1);
            w.writeF64(options.timeoutMs);
          } else {
            w.writeU8(0);
          }
        },
        (heap, addr, len, nodeBuf) => readChunkFast(heap, addr, len, nodeBuf, factories),
        options,
      );
    } : undefined,
    nextFragment: (options) => {
      const req = {operation: 'node_next_fragment', id};
      if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
      return send(req, options);
    },
    nextFragmentBin: execBin ? (factories, options) => {
      const hasTimeout = options?.timeoutMs !== undefined;
      return execBin(
        BIN_OP.NODE_NEXT_FRAGMENT,
        w => {
          writeTarget(w);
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
    } : undefined,
    close: options => send({operation: 'node_close', id}, options),
    clearData: sequence => send({operation: 'node_clear_data', id, sequence}),
    abortWithStatus: (status, options) => send({
      operation: 'node_abort',
      id,
      status,
    }, options),
    state: options => send({operation: 'node_state', id}, options),
    readerOptions: options => send({operation: 'node_reader_options', id}, options),
    setReaderOptions: options => send({
      operation: 'node_set_reader_options',
      id,
      options,
    }),
    resetReader: options => send({operation: 'node_reset_reader', id, options}),
    writerOptions: options => send({operation: 'node_writer_options', id}, options),
    setWriterOptions: options => send({
      operation: 'node_set_writer_options',
      id,
      options,
    }),
    isWritable: options => send({operation: 'node_is_writable', id}, options),
    waitForBufferToDrain: (options) => {
      const req = {operation: 'node_wait_for_buffer_to_drain', id};
      if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
      return send(req, options);
    },
    cancelReader: options => send({operation: 'node_cancel_reader', id}, options),
    cancelWriter: options => send({operation: 'node_cancel_writer', id}, options),
    cancel: options => send({operation: 'node_cancel', id}, options),
  });
}
