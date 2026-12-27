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

import {StatusCode} from './status.mjs';
import {
  BIN_OP,
  BinReader,
  readNodeFragment,
  writeChunk,
  writeNodeRef,
} from './bin_codec.mjs';

const HAS_NODE_BUFFER =
  typeof Buffer === 'function' && typeof Buffer.from === 'function';

export function createNativeStore(command, id, scopeId, execBin = null) {
  if (typeof id !== 'string' || !id) throw new TypeError('store id is required');
  const scope = scopeId ?? '';
  let nodeHandle = 0;
  let handleOpened = false;
  function ensureHandle() {
    if (handleOpened || !execBin) return;
    handleOpened = true;
    const res = execBin(
      BIN_OP.NODE_OPEN_HANDLE,
      w => {
        w.writeString(id);
        w.writeString('');
        w.writeString(scope);
      },
      (heap, addr) => new DataView(heap.buffer, addr, 4).getUint32(0, true),
    );
    if (res !== null) {
      res.then(h => { if (h > 0) nodeHandle = h; }, () => { handleOpened = false; });
    }
  }
  const send = (request, options) => {
    if (scopeId) request.scopeId = scopeId;
    return command(request, options);
  };
  const applyWait = (request, options) => {
    if (options === undefined) return request;
    if (options.timeoutMs !== undefined) request.timeoutMs = options.timeoutMs;
    if (options.deadlineMs !== undefined) request.deadlineMs = options.deadlineMs;
    return request;
  };
  const writePutManyBatch = (h, fragments, isNodeRef) => w => {
    w.writeU32(h);
    w.writeString(id);
    if (h === 0) w.writeString(scope);
    const count = fragments.length;
    w.writeU32(count);
    let lastMime = null;
    for (let i = 0; i < count; i++) {
      const frag = fragments[i];
      const hasSeq = frag.seq !== null && frag.seq !== undefined;
      const ref = isNodeRef(frag.data);
      if (ref) {
        w.writeU8((frag.continued ? 1 : 0) | (hasSeq ? 2 : 0) | 4);
        if (hasSeq) w.writeU32(frag.seq);
        writeNodeRef(w, frag.data);
      } else {
        const chunk = frag.data;
        const meta = chunk.metadata;
        const attrs = meta !== null && meta !== undefined
          ? (meta._attributes !== undefined ? meta._attributes : meta.attributes)
          : null;
        const simple = meta !== null && meta !== undefined &&
          (meta.timestamp === null || meta.timestamp === undefined) &&
          (attrs === null || attrs === undefined || attrs.size === 0) &&
          (chunk.ref === undefined || chunk.ref.length === 0);
        if (simple) {
          const mime = meta.mimetype ?? '';
          const sameMime = lastMime !== null && mime === lastMime;
          const hasData = chunk.data !== undefined && chunk.data.byteLength > 0;
          w.writeU8(
            (frag.continued ? 1 : 0) | (hasSeq ? 2 : 0) | 8 |
            (sameMime ? 16 : 0) | (hasData ? 32 : 0),
          );
          if (hasSeq) w.writeU32(frag.seq);
          if (!sameMime) {
            w.writeString(mime);
            lastMime = mime;
          }
          if (hasData) w.writeBytes(chunk.data);
        } else {
          w.writeU8((frag.continued ? 1 : 0) | (hasSeq ? 2 : 0));
          if (hasSeq) w.writeU32(frag.seq);
          writeChunk(w, chunk);
          if (meta !== null && meta !== undefined) {
            lastMime = meta.mimetype ?? '';
          }
        }
      }
    }
  };
  const readPutManySeqs = (heap, addr) => {
    const count = (heap[addr] | (heap[addr + 1] << 8) |
      (heap[addr + 2] << 16) | (heap[addr + 3] << 24)) >>> 0;
    const out = new Array(count);
    let off = addr + 4;
    for (let i = 0; i < count; i++) {
      out[i] = (heap[off] | (heap[off + 1] << 8) |
        (heap[off + 2] << 16) | (heap[off + 3] << 24)) >>> 0;
      off += 4;
    }
    return out;
  };
  const writeNextBatch = (h, limit, options) => w => {
    const hasDeadline = options?.deadlineMs !== undefined;
    w.writeU32(h);
    if (h === 0) {
      w.writeString(id);
      w.writeString(scope);
    }
    w.writeU32(limit >>> 0);
    if (hasDeadline) {
      w.writeU8(1);
      w.writeF64(options.deadlineMs);
    } else {
      w.writeU8(0);
    }
  };
  const readNextBatch = factories => (heap, addr, len) => {
    const owned = heap.slice(addr, addr + len);
    const ownedNodeBuf = HAS_NODE_BUFFER
      ? Buffer.from(owned.buffer, owned.byteOffset, owned.byteLength)
      : null;
    let pos = 4;
    const count = (owned[0] | (owned[1] << 8) | (owned[2] << 16) |
      (owned[3] << 24)) >>> 0;
    const out = new Array(count);
    let lastId = "";
    let lastMime = "";
    const emptyRef = "";
    const dec = ownedNodeBuf === null ? new TextDecoder() : null;
    for (let i = 0; i < count; i++) {
      const tag = owned[pos++];
      if (tag === 0) {
        out[i] = null;
      } else if ((tag & 2) !== 0) {
        const continued = (tag & 4) !== 0;
        let fid;
        if ((tag & 16) !== 0) {
          fid = lastId;
        } else {
          const sl = (owned[pos] | (owned[pos + 1] << 8) |
            (owned[pos + 2] << 16) | (owned[pos + 3] << 24)) >>> 0;
          pos += 4;
          fid = sl === 0 ? ""
            : ownedNodeBuf !== null ? ownedNodeBuf.toString("utf8", pos, pos + sl)
            : dec.decode(owned.subarray(pos, pos + sl));
          pos += sl;
          lastId = fid;
        }
        let seq = null;
        if ((tag & 8) !== 0) {
          seq = (owned[pos] | (owned[pos + 1] << 8) |
            (owned[pos + 2] << 16) | (owned[pos + 3] << 24)) >>> 0;
          pos += 4;
        }
        let mime;
        if ((tag & 32) !== 0) {
          mime = lastMime;
        } else {
          const ml = (owned[pos] | (owned[pos + 1] << 8) |
            (owned[pos + 2] << 16) | (owned[pos + 3] << 24)) >>> 0;
          pos += 4;
          mime = ml === 0 ? ""
            : ownedNodeBuf !== null ? ownedNodeBuf.toString("utf8", pos, pos + ml)
            : dec.decode(owned.subarray(pos, pos + ml));
          pos += ml;
          lastMime = mime;
        }
        let data;
        if ((tag & 64) !== 0) {
          const dl = (owned[pos] | (owned[pos + 1] << 8) |
            (owned[pos + 2] << 16) | (owned[pos + 3] << 24)) >>> 0;
          pos += 4;
          data = owned.subarray(pos, pos + dl);
          pos += dl;
        } else {
          data = new Uint8Array(0);
        }
        const chunk = factories.makeChunk(
          factories.makeChunkMetadata(mime, null, null),
          emptyRef,
          data,
        );
        out[i] = factories.makeNodeFragment(fid, chunk, seq, continued);
      } else {
        const r = new BinReader(owned, pos, len - pos, ownedNodeBuf, true);
        const frag = readNodeFragment(r, factories);
        pos += r.pos;
        lastId = frag.id;
        out[i] = frag;
      }
    }
    return out;
  };
  return Object.freeze({
    id,
    ready: () => send({operation: 'store_size', id}),
    get: (sequence, options) => send(
      applyWait({operation: 'store_get', id, sequence}, options), options),
    getByArrival: (order, options) => send(
      applyWait({operation: 'store_get_by_arrival', id, order}, options), options),
    next: (limit = 1, options) => send(
      applyWait({operation: 'store_next', id, limit}, options), options),
    putMany: (fragments, options) => send(
      {operation: 'store_put_many', id, fragments}, options),
    putManyBinSync: execBin?.execBinSync ? (fragments, isNodeRef) => {
      if (nodeHandle === 0) ensureHandle();
      return execBin.execBinSync(
        BIN_OP.STORE_PUT_MANY_BATCH,
        writePutManyBatch(nodeHandle, fragments, isNodeRef),
        readPutManySeqs,
      );
    } : undefined,
    putManyBin: execBin ? (fragments, isNodeRef, options) => {
      if (nodeHandle === 0) ensureHandle();
      return execBin(
        BIN_OP.STORE_PUT_MANY_BATCH,
        writePutManyBatch(nodeHandle, fragments, isNodeRef),
        readPutManySeqs,
        options,
      );
    } : undefined,
    nextBinSync: execBin?.execBinSync ? (limit, factories, options) => {
      if (nodeHandle === 0) ensureHandle();
      return execBin.execBinSync(
        BIN_OP.STORE_NEXT_BATCH,
        writeNextBatch(nodeHandle, limit, options),
        readNextBatch(factories),
        options,
      );
    } : undefined,
    nextBin: execBin ? (limit, factories, options) => {
      if (nodeHandle === 0) ensureHandle();
      return execBin(
        BIN_OP.STORE_NEXT_BATCH,
        writeNextBatch(nodeHandle, limit, options),
        readNextBatch(factories),
        options,
      );
    } : undefined,
    clearData: (sequence, options) => send(
      {operation: 'store_clear_data', id, sequence}, options),
    arrivalSequence: (order, options) => send(
      {operation: 'store_arrival_sequence', id, order}, options),
    finalSequence: options => send({operation: 'store_final_sequence', id}, options),
    size: options => send({operation: 'store_size', id}, options),
    close: (status = {code: StatusCode.OK, message: ''}, options) => {
      const req = {
        operation: 'store_close',
        id,
        ...status,
        returnExisting: options?.returnExisting ?? false,
      };
      return send(req, options);
    },
  });
}
