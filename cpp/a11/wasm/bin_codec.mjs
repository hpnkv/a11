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

const encoder = new TextEncoder();
const decoder = new TextDecoder();
const HAS_NODE_BUFFER =
  typeof Buffer === "function" &&
  typeof Buffer.from === "function" &&
  typeof Buffer.allocUnsafeSlow === "function";

let fastSlab = null;
let fastSlabOff = 0;
const FAST_SLAB_SIZE = 256 * 1024;

// Carve owned Uint8Array slices from a 256 KiB ArrayBuffer slab for WASM reads.
export function allocFastBytes(len) {
  if (len === 0) return new Uint8Array(0);
  if (len <= 65536) {
    if (fastSlab === null || fastSlabOff + len > FAST_SLAB_SIZE) {
      fastSlab = new ArrayBuffer(FAST_SLAB_SIZE);
      fastSlabOff = 0;
    }
    const out = new Uint8Array(fastSlab, fastSlabOff, len);
    fastSlabOff += len;
    return out;
  }
  return new Uint8Array(len);
}

export function copyFastBytes(heap, start, len) {
  if (len === 0) return new Uint8Array(0);
  const out = allocFastBytes(len);
  out.set(heap.subarray(start, start + len), 0);
  return out;
}

const INITIAL_CAP = 65536;
let sharedBuf = new Uint8Array(INITIAL_CAP);
let sharedView = new DataView(sharedBuf.buffer);
let sharedNodeBuf = HAS_NODE_BUFFER ? Buffer.from(sharedBuf.buffer) : null;
let sharedInUse = false;

export class BinWriter {
  constructor(useShared = true) {
    if (useShared && !sharedInUse) {
      sharedInUse = true;
      this._shared = true;
      this.buf = sharedBuf;
      this.view = sharedView;
      this._nodeBuf = sharedNodeBuf;
    } else {
      this._shared = false;
      this.buf = new Uint8Array(4096);
      this.view = new DataView(this.buf.buffer);
      this._nodeBuf = HAS_NODE_BUFFER ? Buffer.from(this.buf.buffer) : null;
    }
    this._base = 0;
    this._limit = this.buf.length;
    this._linear = false;
    this._spilled = false;
    this.pos = 0;
  }

  bindLinear(buf, view, nodeBuf, baseOffset, capacity) {
    this.buf = buf;
    this.view = view;
    this._nodeBuf = nodeBuf;
    this._base = baseOffset;
    this._limit = baseOffset + capacity;
    this._linear = true;
    this._spilled = false;
    this.pos = baseOffset;
  }

  isSpilled() {
    return this._spilled;
  }

  release() {
    if (this._shared) {
      sharedBuf = this.buf;
      sharedView = this.view;
      sharedNodeBuf = this._nodeBuf;
      sharedInUse = false;
      this._shared = false;
    }
  }

  ensure(extra) {
    const needed = this.pos + extra;
    if (needed <= this._limit) return;
    if (this._linear) {
      const written = this.pos - this._base;
      let cap = Math.max(8192, written + extra);
      let pow = 8192;
      while (pow < cap) pow *= 2;
      const next = new Uint8Array(pow);
      if (written > 0) next.set(this.buf.subarray(this._base, this.pos), 0);
      this.buf = next;
      this.view = new DataView(next.buffer);
      this._nodeBuf = HAS_NODE_BUFFER ? Buffer.from(next.buffer) : null;
      this._base = 0;
      this._limit = pow;
      this._linear = false;
      this._spilled = true;
      this.pos = written;
      return;
    }
    let cap = this.buf.length;
    while (cap < needed) cap *= 2;
    const next = new Uint8Array(cap);
    next.set(this.buf.subarray(0, this.pos), 0);
    this.buf = next;
    this.view = new DataView(next.buffer);
    this._nodeBuf = HAS_NODE_BUFFER ? Buffer.from(next.buffer) : null;
    this._limit = cap;
  }

  writeU8(v) {
    this.ensure(1);
    this.buf[this.pos++] = v & 0xff;
  }

  writeU32(v) {
    this.ensure(4);
    this.view.setUint32(this.pos, v >>> 0, true);
    this.pos += 4;
  }

  writeF64(v) {
    this.ensure(8);
    this.view.setFloat64(this.pos, v, true);
    this.pos += 8;
  }

  writeBytes(bytes) {
    const len = bytes.byteLength;
    this.ensure(4 + len);
    this.view.setUint32(this.pos, len >>> 0, true);
    this.pos += 4;
    if (len > 0) {
      this.buf.set(bytes, this.pos);
      this.pos += len;
    }
  }

  writeString(str) {
    const strLen = str.length;
    if (strLen === 0) {
      this.writeU32(0);
      return;
    }
    // Fast inline ASCII write for short strings.
    if (strLen <= 96) {
      this.ensure(4 + strLen * 3);
      const start = this.pos + 4;
      let i = 0;
      const buf = this.buf;
      for (; i < strLen; i++) {
        const c = str.charCodeAt(i);
        if (c >= 0x80) break;
        buf[start + i] = c;
      }
      if (i === strLen) {
        this.view.setUint32(this.pos, strLen, true);
        this.pos = start + strLen;
        return;
      }
    }
    if (HAS_NODE_BUFFER) {
      const byteLen = Buffer.byteLength(str, "utf8");
      this.ensure(4 + byteLen);
      this.view.setUint32(this.pos, byteLen, true);
      this.pos += 4;
      this._nodeBuf.write(str, this.pos, byteLen, "utf8");
      this.pos += byteLen;
      return;
    }
    if (this.buf.buffer instanceof ArrayBuffer) {
      const maxBytes = strLen * 3;
      this.ensure(4 + maxBytes);
      const { written } = encoder.encodeInto(
        str,
        this.buf.subarray(this.pos + 4, this.pos + 4 + maxBytes),
      );
      this.view.setUint32(this.pos, written, true);
      this.pos += 4 + written;
      return;
    }
    const encoded = encoder.encode(str);
    this.ensure(4 + encoded.byteLength);
    this.view.setUint32(this.pos, encoded.byteLength, true);
    this.pos += 4;
    this.buf.set(encoded, this.pos);
    this.pos += encoded.byteLength;
  }

  finishView() {
    return this.buf.subarray(this._base, this.pos);
  }
}

export class BinReader {
  constructor(bytes, byteOffset, byteLength, nodeBuf = null, ownSubarray = false) {
    this.buf = bytes;
    this.view = new DataView(bytes.buffer, byteOffset, byteLength);
    this.base = byteOffset;
    this.pos = 0;
    this.end = byteLength;
    this._nodeBuf = nodeBuf;
    this._own = ownSubarray;
    this._c0 = null;
    this._c0s = 0;
    this._c0l = 0;
    this._c1 = null;
    this._c1s = 0;
    this._c1l = 0;
  }

  readU8() {
    return this.buf[this.base + this.pos++];
  }

  readU32() {
    const v = this.view.getUint32(this.pos, true);
    this.pos += 4;
    return v;
  }

  readI32() {
    const v = this.view.getInt32(this.pos, true);
    this.pos += 4;
    return v;
  }

  readF64() {
    const v = this.view.getFloat64(this.pos, true);
    this.pos += 8;
    return v;
  }

  readBytesCopy() {
    const len = this.view.getUint32(this.pos, true);
    this.pos += 4;
    if (len === 0) return new Uint8Array(0);
    const start = this.base + this.pos;
    this.pos += len;
    return this._own
      ? this.buf.subarray(start, start + len)
      : this.buf.slice(start, start + len);
  }

  _matchCache(start, len, cStart) {
    const buf = this.buf;
    for (let i = 0; i < len; i++) {
      if (buf[start + i] !== buf[cStart + i]) return false;
    }
    return true;
  }

  readString() {
    const len = this.view.getUint32(this.pos, true);
    this.pos += 4;
    if (len === 0) return "";
    const start = this.base + this.pos;
    this.pos += len;
    if (len <= 64) {
      if (this._c0 !== null && this._c0l === len && this._matchCache(start, len, this._c0s)) {
        return this._c0;
      }
      if (this._c1 !== null && this._c1l === len && this._matchCache(start, len, this._c1s)) {
        return this._c1;
      }
    }
    let str;
    if (this._nodeBuf !== null) {
      str = this._nodeBuf.toString("utf8", start, start + len);
    } else if (this.buf.buffer instanceof ArrayBuffer) {
      str = decoder.decode(this.buf.subarray(start, start + len));
    } else {
      str = decoder.decode(this.buf.slice(start, start + len));
    }
    if (len <= 64) {
      this._c1 = this._c0;
      this._c1s = this._c0s;
      this._c1l = this._c0l;
      this._c0 = str;
      this._c0s = start;
      this._c0l = len;
    }
    return str;
  }
}

export function readPackedStatus(r) {
  const code = r.readI32();
  const message = r.readString();
  const detailsJson = r.readString();
  const details = detailsJson.length === 0 ? [] : JSON.parse(detailsJson);
  return { code, message, details };
}

export function writeByteMap(w, map) {
  w.writeU32(map.size);
  for (const [k, v] of map) {
    w.writeString(k);
    w.writeBytes(v);
  }
}

export function readByteMap(r) {
  const count = r.readU32();
  const map = new Map();
  for (let i = 0; i < count; i++) {
    const k = r.readString();
    const v = r.readBytesCopy();
    map.set(k, v);
  }
  return map;
}

export function writeChunkMetadata(w, meta) {
  const hasTs = meta.timestamp !== null && meta.timestamp !== undefined;
  const attrs = meta._attributes !== undefined ? meta._attributes : meta.attributes;
  const hasAttrs = attrs !== null && attrs !== undefined && attrs.size > 0;
  w.writeU8((hasTs ? 1 : 0) | (hasAttrs ? 2 : 0));
  w.writeString(meta.mimetype ?? "");
  if (hasTs) w.writeF64(meta.timestamp.getTime());
  if (hasAttrs) writeByteMap(w, attrs);
}

export function readChunkMetadata(r, f) {
  const flags = r.readU8();
  const mimetype = r.readString();
  const timestamp = (flags & 1) !== 0 ? new Date(r.readF64()) : null;
  const attributes = (flags & 2) !== 0 ? readByteMap(r) : null;
  return f.makeChunkMetadata(mimetype, timestamp, attributes);
}

export function writeChunk(w, chunk) {
  const hasMeta = chunk.metadata !== null && chunk.metadata !== undefined;
  const hasRef = chunk.ref !== undefined && chunk.ref.length > 0;
  const hasData = chunk.data !== undefined && chunk.data.byteLength > 0;
  w.writeU8((hasMeta ? 1 : 0) | (hasRef ? 2 : 0) | (hasData ? 4 : 0));
  if (hasMeta) writeChunkMetadata(w, chunk.metadata);
  if (hasRef) w.writeString(chunk.ref);
  if (hasData) w.writeBytes(chunk.data);
}

export function readChunk(r, f) {
  const flags = r.readU8();
  const metadata = (flags & 1) !== 0 ? readChunkMetadata(r, f) : null;
  const ref = (flags & 2) !== 0 ? r.readString() : "";
  const data = (flags & 4) !== 0 ? r.readBytesCopy() : new Uint8Array(0);
  return f.makeChunk(metadata, ref, data);
}

function writeStorageCredentials(w, creds) {
  w.writeString(creds.scheme);
  const fields = creds.fields ? Object.entries(creds.fields) : [];
  w.writeU32(fields.length);
  for (let i = 0; i < fields.length; i++) {
    w.writeString(fields[i][0]);
    w.writeString(fields[i][1]);
  }
}

function readStorageCredentials(r) {
  const scheme = r.readString();
  const count = r.readU32();
  const fields = Object.create(null);
  for (let i = 0; i < count; i++) {
    const k = r.readString();
    fields[k] = r.readString();
  }
  return { scheme, fields };
}

function writeStorageIdentity(w, storage) {
  const hasCreds = storage.credentials != null;
  const services = storage.services;
  const hasServices = Array.isArray(services) && services.length > 0;
  w.writeU8((hasCreds ? 1 : 0) | (hasServices ? 2 : 0));
  w.writeString(storage.id);
  if (hasCreds) writeStorageCredentials(w, storage.credentials);
  if (hasServices) {
    w.writeU32(services.length);
    for (let i = 0; i < services.length; i++) {
      const svc = services[i];
      const sc = svc.credentials != null;
      w.writeU8(sc ? 1 : 0);
      w.writeString(svc.role);
      w.writeString(svc.endpoint ?? "");
      if (sc) writeStorageCredentials(w, svc.credentials);
    }
  }
}

function readStorageIdentity(r) {
  const flags = r.readU8();
  const id = r.readString();
  const storage = { id };
  if ((flags & 1) !== 0) storage.credentials = readStorageCredentials(r);
  if ((flags & 2) !== 0) {
    const count = r.readU32();
    const services = new Array(count);
    for (let i = 0; i < count; i++) {
      const sflags = r.readU8();
      const role = r.readString();
      const endpoint = r.readString();
      services[i] = (sflags & 1) !== 0
        ? { credentials: readStorageCredentials(r), endpoint, role }
        : { endpoint, role };
    }
    storage.services = services;
  }
  return storage;
}

export function writeNodeRef(w, ref) {
  const hasLen = ref.length !== null && ref.length !== undefined;
  const hasStorage = ref.storage !== null && ref.storage !== undefined;
  w.writeU8((hasLen ? 1 : 0) | (hasStorage ? 2 : 0));
  w.writeString(ref.id);
  w.writeU32(ref.offset ?? 0);
  if (hasLen) w.writeF64(ref.length);
  if (hasStorage) writeStorageIdentity(w, ref.storage);
}

export function readNodeRef(r, f) {
  const flags = r.readU8();
  const id = r.readString();
  const offset = r.readU32();
  const length = (flags & 1) !== 0 ? r.readF64() : null;
  const storage = (flags & 2) !== 0 ? readStorageIdentity(r) : null;
  return f.makeNodeRef(id, offset, length, storage);
}

export function writeNodeFragment(w, frag, isNodeRef) {
  const isRef = isNodeRef(frag.data);
  const hasSeq = frag.seq !== null && frag.seq !== undefined;
  const cont = frag.continued === true;
  w.writeU8((isRef ? 1 : 0) | (hasSeq ? 2 : 0) | (cont ? 4 : 0));
  w.writeString(frag.id ?? "");
  if (hasSeq) w.writeU32(frag.seq);
  if (isRef) writeNodeRef(w, frag.data);
  else writeChunk(w, frag.data);
}

export function readNodeFragment(r, f) {
  const flags = r.readU8();
  const id = r.readString();
  const seq = (flags & 2) !== 0 ? r.readU32() : null;
  const continued = (flags & 4) !== 0;
  const data = (flags & 1) !== 0 ? readNodeRef(r, f) : readChunk(r, f);
  return f.makeNodeFragment(id, data, seq, continued);
}

export function writePort(w, port) {
  w.writeString(port.name ?? "");
  w.writeString(port.id ?? "");
}

export function readPort(r, f) {
  const name = r.readString();
  const id = r.readString();
  return f.makePort(name, id);
}

export function writeActionMessage(w, action) {
  const hasHeaders = action.headers !== undefined && action.headers.size > 0;
  w.writeU8(hasHeaders ? 1 : 0);
  w.writeString(action.id ?? "");
  w.writeString(action.name ?? "");
  const inputs = action.inputs;
  w.writeU32(inputs.length);
  for (let i = 0; i < inputs.length; i++) writePort(w, inputs[i]);
  const outputs = action.outputs;
  w.writeU32(outputs.length);
  for (let i = 0; i < outputs.length; i++) writePort(w, outputs[i]);
  if (hasHeaders) writeByteMap(w, action.headers);
}

export function readActionMessage(r, f) {
  const flags = r.readU8();
  const id = r.readString();
  const name = r.readString();
  const inCount = r.readU32();
  const inputs = new Array(inCount);
  for (let i = 0; i < inCount; i++) inputs[i] = readPort(r, f);
  const outCount = r.readU32();
  const outputs = new Array(outCount);
  for (let i = 0; i < outCount; i++) outputs[i] = readPort(r, f);
  const headers = (flags & 1) !== 0 ? readByteMap(r) : new Map();
  return f.makeActionMessage(id, name, inputs, outputs, headers);
}

export function writeWireMessage(w, msg, isNodeRef) {
  const hasHeaders = msg.headers !== undefined && msg.headers.size > 0;
  w.writeU8(hasHeaders ? 1 : 0);
  const frags = msg.nodeFragments;
  w.writeU32(frags.length);
  for (let i = 0; i < frags.length; i++) writeNodeFragment(w, frags[i], isNodeRef);
  const actions = msg.actions;
  w.writeU32(actions.length);
  for (let i = 0; i < actions.length; i++) writeActionMessage(w, actions[i]);
  if (hasHeaders) writeByteMap(w, msg.headers);
}

export function readWireMessage(r, f) {
  const flags = r.readU8();
  const fragCount = r.readU32();
  const frags = new Array(fragCount);
  for (let i = 0; i < fragCount; i++) frags[i] = readNodeFragment(r, f);
  const actionCount = r.readU32();
  const actions = new Array(actionCount);
  for (let i = 0; i < actionCount; i++) actions[i] = readActionMessage(r, f);
  const headers = (flags & 1) !== 0 ? readByteMap(r) : new Map();
  return f.makeWireMessage(frags, actions, headers);
}

export const DATA_KIND_ID = {
  chunk_metadata: 0,
  chunk: 1,
  node_ref: 2,
  node_fragment: 3,
  port: 4,
  action_message: 5,
  wire_message: 6,
};

let lastFastMimeStr = "";
let lastFastMimeBytes = null;

function readU32LE(buf, off) {
  return (buf[off] | (buf[off + 1] << 8) | (buf[off + 2] << 16) |
    (buf[off + 3] << 24)) >>> 0;
}

export function readChunkFast(heap, addr, len, nodeBuf, f) {
  if (len >= 6 && heap[addr] === 5 && heap[addr + 1] === 0) {
    const mimeLen = readU32LE(heap, addr + 2);
    const dataLenOff = addr + 6 + mimeLen;
    if (dataLenOff + 4 <= addr + len) {
      const dataLen = readU32LE(heap, dataLenOff);
      const dataStart = dataLenOff + 4;
      if (dataStart + dataLen === addr + len) {
        let mimetype;
        if (mimeLen === 0) {
          mimetype = "";
        } else if (lastFastMimeBytes !== null &&
            lastFastMimeBytes.length === mimeLen) {
          let match = true;
          const mStart = addr + 6;
          for (let i = 0; i < mimeLen; i++) {
            if (heap[mStart + i] !== lastFastMimeBytes[i]) {
              match = false;
              break;
            }
          }
          if (match) {
            mimetype = lastFastMimeStr;
          } else {
            mimetype = nodeBuf !== null
              ? nodeBuf.toString("utf8", mStart, mStart + mimeLen)
              : heap.buffer instanceof ArrayBuffer
                ? decoder.decode(heap.subarray(mStart, mStart + mimeLen))
                : decoder.decode(heap.slice(mStart, mStart + mimeLen));
            if (mimeLen <= 64) {
              lastFastMimeStr = mimetype;
              lastFastMimeBytes = heap.slice(mStart, mStart + mimeLen);
            }
          }
        } else {
          const mStart = addr + 6;
          mimetype = nodeBuf !== null
            ? nodeBuf.toString("utf8", mStart, mStart + mimeLen)
            : heap.buffer instanceof ArrayBuffer
              ? decoder.decode(heap.subarray(mStart, mStart + mimeLen))
              : decoder.decode(heap.slice(mStart, mStart + mimeLen));
          if (mimeLen <= 64) {
            lastFastMimeStr = mimetype;
            lastFastMimeBytes = heap.slice(mStart, mStart + mimeLen);
          }
        }
        const data = copyFastBytes(heap, dataStart, dataLen);
        return f.makeChunk(
          f.makeChunkMetadata(mimetype, null, null),
          "",
          data,
        );
      }
    }
  }
  return readChunk(new BinReader(heap, addr, len, nodeBuf), f);
}

export const BIN_OP = {
  STORE_PUT_MANY: 1,
  STORE_NEXT: 2,
  NODE_PUT_CHUNK: 3,
  NODE_NEXT_CHUNK: 4,
  NODE_PUT_FRAGMENT: 5,
  NODE_NEXT_FRAGMENT: 6,
  NODE_FINALIZE: 7,
  ACTION_CREATE: 8,
  ACTION_PORT: 9,
  ACTION_RUN: 10,
  ACTION_CALL: 11,
  ACTION_WAIT: 12,
  ACTION_RELEASE: 13,
  NODE_OPEN_HANDLE: 14,
  ACTION_WAIT_DISPATCH: 15,
  STORE_PUT_MANY_BATCH: 16,
  STORE_NEXT_BATCH: 17,
  FLOW_RUN: 18,
};
