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
  copyFastBytes,
  readNodeFragment,
  writeChunk,
  writeNodeRef,
} from './bin_codec.mjs';

const HAS_NODE_BUFFER =
  typeof Buffer === 'function' && typeof Buffer.from === 'function';
const textDecoder = new TextDecoder();

let cachedNextFactories = null;
let cachedNextReader = null;
function nextBatchReaderFor(factories) {
  if (factories !== cachedNextFactories) {
    cachedNextFactories = factories;
    cachedNextReader = (heap, addr, len) => {
      const owned = copyFastBytes(heap, addr, len);
      let ownedNodeBuf = null;
      let pos = 4;
      const count = (owned[0] | (owned[1] << 8) | (owned[2] << 16) |
        (owned[3] << 24)) >>> 0;
      const out = new Array(count);
      let lastId = '';
      let lastMime = '';
      const emptyRef = '';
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
            fid = decodeAsciiOrUtf8(owned, pos, sl, null);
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
            mime = decodeAsciiOrUtf8(owned, pos, ml, null);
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
          if (ownedNodeBuf === null && HAS_NODE_BUFFER) {
            ownedNodeBuf = Buffer.from(owned.buffer, owned.byteOffset, owned.byteLength);
          }
          const r = new BinReader(owned, pos, len - pos, ownedNodeBuf, true);
          const frag = readNodeFragment(r, factories);
          pos += r.pos;
          lastId = frag.id;
          out[i] = frag;
        }
      }
      return out;
    };
  }
  return cachedNextReader;
}

function readPutManySeqs(heap, addr) {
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
}

function decodeAsciiOrUtf8(buf, start, len, nodeBuf) {
  if (len === 0) return '';
  if (len <= 64) {
    let ascii = true;
    for (let i = 0; i < len; i++) {
      if (buf[start + i] >= 0x80) { ascii = false; break; }
    }
    if (ascii) {
      if (nodeBuf !== null) return nodeBuf.toString('latin1', start, start + len);
      let s = '';
      for (let i = 0; i < len; i++) s += String.fromCharCode(buf[start + i]);
      return s;
    }
  }
  return nodeBuf !== null
    ? nodeBuf.toString('utf8', start, start + len)
    : textDecoder.decode(buf.subarray(start, start + len));
}

export function createNativeStore(command, id, scopeId, execBin = null) {
  if (typeof id !== 'string' || !id) throw new TypeError('store id is required');
  const scope = scopeId ?? '';
  let nodeHandle = 0;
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
  let curPutFragments = null;
  let curPutIsNodeRef = null;
  const writePutManyInto = w => {
    const h = nodeHandle;
    const fragments = curPutFragments;
    const isNodeRef = curPutIsNodeRef;
    w.writeU32(h);
    w.writeString(id);
    if (h === 0) w.writeString(scope);
    const count = fragments.length;
    w.writeU32(count);
    let lastMime = null;
    for (let i = 0; i < count; i++) {
      const frag = fragments[i];
      const hasSeq = frag.seq !== null && frag.seq !== undefined;
      const payload = frag.data;
      if (isNodeRef(payload)) {
        w.writeU8((frag.continued ? 1 : 0) | (hasSeq ? 2 : 0) | 4);
        if (hasSeq) w.writeU32(frag.seq);
        writeNodeRef(w, payload);
      } else {
        const meta = payload.metadata;
        const attrs = meta !== null && meta !== undefined
          ? (meta._attributes !== undefined ? meta._attributes : meta.attributes)
          : null;
        const simple = meta !== null && meta !== undefined &&
          (meta.timestamp === null || meta.timestamp === undefined) &&
          (attrs === null || attrs === undefined || attrs.size === 0) &&
          (payload.ref === undefined || payload.ref.length === 0);
        if (simple) {
          const mime = meta.mimetype ?? '';
          const sameMime = lastMime !== null && mime === lastMime;
          const data = payload.data;
          const dataLen = data !== undefined ? data.byteLength : 0;
          const hasData = dataLen > 0;
          const tag = (frag.continued ? 1 : 0) | (hasSeq ? 2 : 0) | 8 |
            (sameMime ? 16 : 0) | (hasData ? 32 : 0);
          if (sameMime) {
            w.ensure(9 + dataLen);
            const buf = w.buf;
            let p = w.pos;
            buf[p++] = tag;
            if (hasSeq) {
              const s = frag.seq >>> 0;
              buf[p] = s & 0xff;
              buf[p + 1] = (s >>> 8) & 0xff;
              buf[p + 2] = (s >>> 16) & 0xff;
              buf[p + 3] = (s >>> 24) & 0xff;
              p += 4;
            }
            if (hasData) {
              buf[p] = dataLen & 0xff;
              buf[p + 1] = (dataLen >>> 8) & 0xff;
              buf[p + 2] = (dataLen >>> 16) & 0xff;
              buf[p + 3] = (dataLen >>> 24) & 0xff;
              p += 4;
              buf.set(data, p);
              p += dataLen;
            }
            w.pos = p;
          } else {
            w.writeU8(tag);
            if (hasSeq) w.writeU32(frag.seq);
            w.writeString(mime);
            lastMime = mime;
            if (hasData) w.writeBytes(data);
          }
        } else {
          w.writeU8((frag.continued ? 1 : 0) | (hasSeq ? 2 : 0));
          if (hasSeq) w.writeU32(frag.seq);
          writeChunk(w, payload);
          if (meta !== null && meta !== undefined) {
            lastMime = meta.mimetype ?? '';
          }
        }
      }
    }
  };
  let curNextLimit = 1;
  let curNextDeadlineMs = undefined;
  const writeNextInto = w => {
    const h = nodeHandle;
    w.writeU32(h);
    if (h === 0) {
      w.writeString(id);
      w.writeString(scope);
    }
    w.writeU32(curNextLimit >>> 0);
    if (curNextDeadlineMs !== undefined) {
      w.writeU8(1);
      w.writeF64(curNextDeadlineMs);
    } else {
      w.writeU8(0);
    }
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
    putManyBinSync: (execBin?.storePutManyFastSync || execBin?.execBinSync)
      ? (fragments, isNodeRef) => {
        curPutFragments = fragments;
        curPutIsNodeRef = isNodeRef;
        const res = execBin.storePutManyFastSync
          ? execBin.storePutManyFastSync(writePutManyInto, readPutManySeqs)
          : execBin.execBinSync(
            BIN_OP.STORE_PUT_MANY_BATCH,
            writePutManyInto,
            readPutManySeqs,
          );
        curPutFragments = null;
        curPutIsNodeRef = null;
        if (nodeHandle === 0 && !(res instanceof Promise) && res !== undefined &&
            execBin.lastAsyncKey) {
          const h = execBin.lastAsyncKey();
          if (h > 0) nodeHandle = h;
        }
        return res;
      } : undefined,
    putManyBin: execBin ? (fragments, isNodeRef, options) => {
      curPutFragments = fragments;
      curPutIsNodeRef = isNodeRef;
      const res = execBin(
        BIN_OP.STORE_PUT_MANY_BATCH,
        writePutManyInto,
        readPutManySeqs,
        options,
      );
      curPutFragments = null;
      curPutIsNodeRef = null;
      return res;
    } : undefined,
    nextBinSync: (execBin?.storeNextFastSync || execBin?.execBinSync)
      ? (limit, factories, deadlineMsOrOptions) => {
        const deadlineMs = typeof deadlineMsOrOptions === 'number'
          ? deadlineMsOrOptions
          : deadlineMsOrOptions?.deadlineMs;
        curNextLimit = limit;
        curNextDeadlineMs = deadlineMs;
        const reader = nextBatchReaderFor(factories);
        const res = execBin.storeNextFastSync
          ? execBin.storeNextFastSync(writeNextInto, reader, deadlineMs)
          : execBin.execBinSync(
            BIN_OP.STORE_NEXT_BATCH,
            writeNextInto,
            reader,
            typeof deadlineMsOrOptions === 'object' ? deadlineMsOrOptions : undefined,
          );
        if (nodeHandle === 0 && !(res instanceof Promise) && res !== undefined &&
            execBin.lastAsyncKey) {
          const h = execBin.lastAsyncKey();
          if (h > 0) nodeHandle = h;
        }
        return res;
      } : undefined,
    nextBin: execBin ? (limit, factories, options) => {
      curNextLimit = limit;
      curNextDeadlineMs = options?.deadlineMs;
      return execBin(
        BIN_OP.STORE_NEXT_BATCH,
        writeNextInto,
        nextBatchReaderFor(factories),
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
