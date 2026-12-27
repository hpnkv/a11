/**
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import type { ByteMap } from '../bytes.js';
import type {
  ActionMessage,
  Chunk,
  ChunkMetadata,
  NodeFragment,
  NodeRef,
  Port,
  WireMessage,
} from '../data.js';
import { StatusCode, type Status } from '../status.js';
import {
  isNodeRefValue,
  isValidAsciiName,
  makeOwnedActionMessage,
  makeOwnedChunk,
  makeOwnedChunkMetadata,
  makeOwnedNodeFragment,
  makeOwnedNodeRef,
  makeOwnedPort,
  makeOwnedWireMessage,
} from './data_fast.js';

const utf8Encoder = new TextEncoder();
const utf8Decoder = new TextDecoder('utf-8', { fatal: true });
const UINT32_MAX = 0xffff_ffff;
const UINT32_RANGE = 0x1_0000_0000;
const STATUS_MAX_DEPTH = 16;
const HAS_NODE_BUFFER =
  typeof Buffer === 'function' &&
  typeof Buffer.allocUnsafe === 'function' &&
  typeof Buffer.allocUnsafeSlow === 'function';

// Carve Uint8Array slices from a 512 KiB slab (unzeroed Buffer in Node,
// ArrayBuffer in browsers) to avoid zero-fill and mmap churn on framing bursts.
let ownedSlab: ArrayBuffer | null = null;
let ownedSlabOff = 0;
const OWNED_SLAB_SIZE = 512 * 1024;

export function allocOwnedBytes(len: number): Uint8Array {
  if (len === 0) return new Uint8Array(0);
  if (len <= 131072) {
    if (ownedSlab === null || ownedSlabOff + len > OWNED_SLAB_SIZE) {
      if (HAS_NODE_BUFFER) {
        const b = Buffer.allocUnsafe(OWNED_SLAB_SIZE);
        ownedSlab = b.buffer as ArrayBuffer;
        ownedSlabOff = b.byteOffset;
      } else {
        ownedSlab = new ArrayBuffer(OWNED_SLAB_SIZE);
        ownedSlabOff = 0;
      }
    }
    const out = new Uint8Array(ownedSlab, ownedSlabOff, len);
    ownedSlabOff += len;
    return out;
  }
  if (HAS_NODE_BUFFER) {
    const b = Buffer.allocUnsafe(len);
    return new Uint8Array(b.buffer, b.byteOffset, len);
  }
  return new Uint8Array(len);
}

export function copyOwnedBytes(
  src: Uint8Array,
  start: number,
  end: number,
): Uint8Array {
  const len = end - start;
  if (len === 0) return new Uint8Array(0);
  const out = allocOwnedBytes(len);
  out.set(start === 0 && end === src.byteLength ? src : src.subarray(start, end), 0);
  return out;
}

// Reusable scratch buffer for status encoding (always ArrayBuffer-backed).
let statusScratch = new Uint8Array(4096);
let statusScratchView = new DataView(statusScratch.buffer);

function ensureStatusScratch(needed: number): void {
  if (needed <= statusScratch.byteLength) return;
  let cap = statusScratch.byteLength;
  while (cap < needed) cap *= 2;
  const next = new Uint8Array(cap);
  next.set(statusScratch);
  statusScratch = next;
  statusScratchView = new DataView(next.buffer);
}

// --- MessagePack sizing helpers ---------------------------------------------

function uintSize(v: number): number {
  if (v < 0x80) return 1;
  if (v <= 0xff) return 2;
  if (v <= 0xffff) return 3;
  if (v <= UINT32_MAX) return 5;
  return 9;
}

function intSize(v: number): number {
  if (v >= 0) return uintSize(v);
  if (v >= -32) return 1;
  if (v >= -128) return 2;
  if (v >= -32768) return 3;
  if (v >= -2147483648) return 5;
  return 9;
}

function strHeaderSize(byteLen: number): number {
  if (byteLen < 32) return 1;
  if (byteLen <= 0xff) return 2;
  if (byteLen <= 0xffff) return 3;
  return 5;
}

function binHeaderSize(byteLen: number): number {
  if (byteLen <= 0xff) return 2;
  if (byteLen <= 0xffff) return 3;
  return 5;
}

function arrayHeaderSize(len: number): number {
  if (len < 16) return 1;
  if (len <= 0xffff) return 3;
  return 5;
}

function mapHeaderSize(len: number): number {
  if (len < 16) return 1;
  if (len <= 0xffff) return 3;
  return 5;
}

function isAsciiString(s: string): boolean {
  const len = s.length;
  for (let i = 0; i < len; i += 1) {
    if (s.charCodeAt(i) >= 0x80) return false;
  }
  return true;
}

// Returns -1 if any string is non-ASCII or unsupported (caller falls back).
function byteMapSize(map: ByteMap | null): number {
  if (map === null || map.size === 0) return 1;
  let total = mapHeaderSize(map.size);
  for (const [key, value] of map) {
    if (!isAsciiString(key)) return -1;
    total += strHeaderSize(key.length) + key.length;
    total += binHeaderSize(value.byteLength) + value.byteLength;
  }
  return total;
}

function metadataSize(meta: ChunkMetadata): number {
  if (!isAsciiString(meta.mimetype)) return -1;
  let total = strHeaderSize(meta.mimetype.length) + meta.mimetype.length;
  if (meta.timestamp !== null) {
    const micros = meta.timestamp.getTime() * 1000;
    if (!Number.isSafeInteger(micros)) return -1;
    total += intSize(micros);
  } else {
    total += 1;
  }
  const mapSz = byteMapSize(meta._attributes);
  if (mapSz < 0) return -1;
  return total + mapSz;
}

function nodeRefSize(ref: NodeRef): number {
  if (ref.storage !== null || !isAsciiString(ref.id)) return -1;
  let total = strHeaderSize(ref.id.length) + ref.id.length;
  total += uintSize(ref.offset);
  total += ref.length !== null ? uintSize(ref.length) : 1;
  total += 1; // nil storage
  return total;
}

function portSize(port: Port): number {
  if (!isAsciiString(port.name) || !isAsciiString(port.id)) return -1;
  return strHeaderSize(port.name.length) + port.name.length +
    strHeaderSize(port.id.length) + port.id.length;
}

function actionMessageSize(action: ActionMessage): number {
  if (!isAsciiString(action.id) || !isAsciiString(action.name)) return -1;
  let total = strHeaderSize(action.id.length) + action.id.length +
    strHeaderSize(action.name.length) + action.name.length;
  total += arrayHeaderSize(action.inputs.length);
  for (let i = 0; i < action.inputs.length; i += 1) {
    const pSz = portSize(action.inputs[i]!);
    if (pSz < 0) return -1;
    total += binHeaderSize(pSz) + pSz;
  }
  total += arrayHeaderSize(action.outputs.length);
  for (let i = 0; i < action.outputs.length; i += 1) {
    const pSz = portSize(action.outputs[i]!);
    if (pSz < 0) return -1;
    total += binHeaderSize(pSz) + pSz;
  }
  const hdrSz = byteMapSize(action.headers);
  if (hdrSz < 0) return -1;
  return total + hdrSz;
}

// --- Direct MessagePack writers ---------------------------------------------

function writeUint(out: Uint8Array, pos: number, v: number): number {
  if (v < 0x80) {
    out[pos] = v;
    return pos + 1;
  }
  if (v <= 0xff) {
    out[pos] = 0xcc;
    out[pos + 1] = v;
    return pos + 2;
  }
  if (v <= 0xffff) {
    out[pos] = 0xcd;
    out[pos + 1] = v >>> 8;
    out[pos + 2] = v & 0xff;
    return pos + 3;
  }
  if (v <= UINT32_MAX) {
    out[pos] = 0xce;
    out[pos + 1] = (v >>> 24) & 0xff;
    out[pos + 2] = (v >>> 16) & 0xff;
    out[pos + 3] = (v >>> 8) & 0xff;
    out[pos + 4] = v & 0xff;
    return pos + 5;
  }
  out[pos] = 0xcf;
  const hi = Math.floor(v / UINT32_RANGE);
  const lo = v >>> 0;
  out[pos + 1] = (hi >>> 24) & 0xff;
  out[pos + 2] = (hi >>> 16) & 0xff;
  out[pos + 3] = (hi >>> 8) & 0xff;
  out[pos + 4] = hi & 0xff;
  out[pos + 5] = (lo >>> 24) & 0xff;
  out[pos + 6] = (lo >>> 16) & 0xff;
  out[pos + 7] = (lo >>> 8) & 0xff;
  out[pos + 8] = lo & 0xff;
  return pos + 9;
}

function writeInt(out: Uint8Array, pos: number, v: number): number {
  if (v >= 0) return writeUint(out, pos, v);
  if (v >= -32) {
    out[pos] = v & 0xff;
    return pos + 1;
  }
  if (v >= -128) {
    out[pos] = 0xd0;
    out[pos + 1] = v & 0xff;
    return pos + 2;
  }
  if (v >= -32768) {
    out[pos] = 0xd1;
    out[pos + 1] = (v >>> 8) & 0xff;
    out[pos + 2] = v & 0xff;
    return pos + 3;
  }
  if (v >= -2147483648) {
    out[pos] = 0xd2;
    out[pos + 1] = (v >>> 24) & 0xff;
    out[pos + 2] = (v >>> 16) & 0xff;
    out[pos + 3] = (v >>> 8) & 0xff;
    out[pos + 4] = v & 0xff;
    return pos + 5;
  }
  out[pos] = 0xd3;
  const hi = Math.floor(v / UINT32_RANGE);
  const lo = v >>> 0;
  out[pos + 1] = (hi >>> 24) & 0xff;
  out[pos + 2] = (hi >>> 16) & 0xff;
  out[pos + 3] = (hi >>> 8) & 0xff;
  out[pos + 4] = hi & 0xff;
  out[pos + 5] = (lo >>> 24) & 0xff;
  out[pos + 6] = (lo >>> 16) & 0xff;
  out[pos + 7] = (lo >>> 8) & 0xff;
  out[pos + 8] = lo & 0xff;
  return pos + 9;
}

function writeAsciiString(out: Uint8Array, pos: number, s: string): number {
  const len = s.length;
  if (len < 32) {
    out[pos++] = 0xa0 | len;
  } else if (len <= 0xff) {
    out[pos++] = 0xd9;
    out[pos++] = len;
  } else if (len <= 0xffff) {
    out[pos++] = 0xda;
    out[pos++] = len >>> 8;
    out[pos++] = len & 0xff;
  } else {
    out[pos++] = 0xdb;
    out[pos++] = (len >>> 24) & 0xff;
    out[pos++] = (len >>> 16) & 0xff;
    out[pos++] = (len >>> 8) & 0xff;
    out[pos++] = len & 0xff;
  }
  for (let i = 0; i < len; i += 1) {
    out[pos + i] = s.charCodeAt(i);
  }
  return pos + len;
}

function writeBinHeader(out: Uint8Array, pos: number, len: number): number {
  if (len <= 0xff) {
    out[pos] = 0xc4;
    out[pos + 1] = len;
    return pos + 2;
  }
  if (len <= 0xffff) {
    out[pos] = 0xc5;
    out[pos + 1] = len >>> 8;
    out[pos + 2] = len & 0xff;
    return pos + 3;
  }
  out[pos] = 0xc6;
  out[pos + 1] = (len >>> 24) & 0xff;
  out[pos + 2] = (len >>> 16) & 0xff;
  out[pos + 3] = (len >>> 8) & 0xff;
  out[pos + 4] = len & 0xff;
  return pos + 5;
}

function writeBinary(out: Uint8Array, pos: number, data: Uint8Array): number {
  const len = data.byteLength;
  pos = writeBinHeader(out, pos, len);
  if (len > 0) {
    out.set(data, pos);
    pos += len;
  }
  return pos;
}

function writeArrayHeader(out: Uint8Array, pos: number, len: number): number {
  if (len < 16) {
    out[pos] = 0x90 | len;
    return pos + 1;
  }
  if (len <= 0xffff) {
    out[pos] = 0xdc;
    out[pos + 1] = len >>> 8;
    out[pos + 2] = len & 0xff;
    return pos + 3;
  }
  out[pos] = 0xdd;
  out[pos + 1] = (len >>> 24) & 0xff;
  out[pos + 2] = (len >>> 16) & 0xff;
  out[pos + 3] = (len >>> 8) & 0xff;
  out[pos + 4] = len & 0xff;
  return pos + 5;
}

function writeMapHeader(out: Uint8Array, pos: number, len: number): number {
  if (len < 16) {
    out[pos] = 0x80 | len;
    return pos + 1;
  }
  if (len <= 0xffff) {
    out[pos] = 0xde;
    out[pos + 1] = len >>> 8;
    out[pos + 2] = len & 0xff;
    return pos + 3;
  }
  out[pos] = 0xdf;
  out[pos + 1] = (len >>> 24) & 0xff;
  out[pos + 2] = (len >>> 16) & 0xff;
  out[pos + 3] = (len >>> 8) & 0xff;
  out[pos + 4] = len & 0xff;
  return pos + 5;
}

function writeByteMap(out: Uint8Array, pos: number, map: ByteMap | null): number {
  if (map === null || map.size === 0) {
    out[pos] = 0x80;
    return pos + 1;
  }
  if (map.size === 1) {
    out[pos++] = 0x81;
    for (const [k, v] of map) {
      pos = writeAsciiString(out, pos, k);
      pos = writeBinary(out, pos, v);
    }
    return pos;
  }
  const keys = Array.from(map.keys()).sort();
  pos = writeMapHeader(out, pos, keys.length);
  for (let i = 0; i < keys.length; i += 1) {
    const k = keys[i]!;
    pos = writeAsciiString(out, pos, k);
    pos = writeBinary(out, pos, map.get(k)!);
  }
  return pos;
}

function writeMetadataInto(out: Uint8Array, pos: number, meta: ChunkMetadata): number {
  pos = writeAsciiString(out, pos, meta.mimetype);
  if (meta.timestamp !== null) {
    pos = writeInt(out, pos, meta.timestamp.getTime() * 1000);
  } else {
    out[pos++] = 0xc0;
  }
  return writeByteMap(out, pos, meta._attributes);
}

function writeChunkIntoWithMetaSize(
  out: Uint8Array,
  pos: number,
  chunk: Chunk,
  mSz: number,
): number {
  if (chunk.metadata !== null) {
    pos = writeBinHeader(out, pos, mSz);
    pos = writeMetadataInto(out, pos, chunk.metadata);
  } else {
    out[pos++] = 0xc0;
  }
  pos = writeAsciiString(out, pos, chunk.ref);
  return writeBinary(out, pos, chunk.data);
}

function writeNodeRefInto(out: Uint8Array, pos: number, ref: NodeRef): number {
  pos = writeAsciiString(out, pos, ref.id);
  pos = writeUint(out, pos, ref.offset);
  if (ref.length !== null) {
    pos = writeUint(out, pos, ref.length);
  } else {
    out[pos++] = 0xc0;
  }
  out[pos++] = 0xc0; // nil storage
  return pos;
}

function writeFragmentInto(
  out: Uint8Array,
  pos: number,
  frag: NodeFragment,
  payloadSz: number,
  metaSz: number,
): number {
  pos = writeAsciiString(out, pos, frag.id);
  const isRef = isNodeRefValue(frag.data);
  out[pos++] = isRef ? 1 : 0;
  pos = writeBinHeader(out, pos, payloadSz);
  if (isRef) {
    pos = writeNodeRefInto(out, pos, frag.data as NodeRef);
  } else {
    pos = writeChunkIntoWithMetaSize(out, pos, frag.data as Chunk, metaSz);
  }
  if (frag.seq !== null) {
    pos = writeUint(out, pos, frag.seq);
  } else {
    out[pos++] = 0xc0;
  }
  out[pos++] = frag.continued ? 0xc3 : 0xc2;
  return pos;
}

function writePortInto(out: Uint8Array, pos: number, port: Port): number {
  pos = writeAsciiString(out, pos, port.name);
  return writeAsciiString(out, pos, port.id);
}

function writeActionInto(out: Uint8Array, pos: number, action: ActionMessage): number {
  pos = writeAsciiString(out, pos, action.id);
  pos = writeAsciiString(out, pos, action.name);
  pos = writeArrayHeader(out, pos, action.inputs.length);
  for (let i = 0; i < action.inputs.length; i += 1) {
    const port = action.inputs[i]!;
    pos = writeBinHeader(out, pos, portSize(port));
    pos = writePortInto(out, pos, port);
  }
  pos = writeArrayHeader(out, pos, action.outputs.length);
  for (let i = 0; i < action.outputs.length; i += 1) {
    const port = action.outputs[i]!;
    pos = writeBinHeader(out, pos, portSize(port));
    pos = writePortInto(out, pos, port);
  }
  return writeByteMap(out, pos, action.headers);
}

export function encodeChunkMetadataMsgpack(meta: ChunkMetadata): Uint8Array | null {
  const sz = metadataSize(meta);
  if (sz < 0) return null;
  const out = allocOwnedBytes(sz);
  writeMetadataInto(out, 0, meta);
  return out;
}

export function encodeChunkMsgpack(chunk: Chunk): Uint8Array | null {
  if (!isAsciiString(chunk.ref)) return null;
  let mSz = 0;
  let total = 0;
  if (chunk.metadata !== null) {
    mSz = metadataSize(chunk.metadata);
    if (mSz < 0) return null;
    total = binHeaderSize(mSz) + mSz;
  } else {
    total = 1;
  }
  total += strHeaderSize(chunk.ref.length) + chunk.ref.length +
    binHeaderSize(chunk.data.byteLength) + chunk.data.byteLength;
  const out = allocOwnedBytes(total);
  writeChunkIntoWithMetaSize(out, 0, chunk, mSz);
  return out;
}

export function encodeNodeRefMsgpack(ref: NodeRef): Uint8Array | null {
  const sz = nodeRefSize(ref);
  if (sz < 0) return null;
  const out = allocOwnedBytes(sz);
  writeNodeRefInto(out, 0, ref);
  return out;
}

export function encodeNodeFragmentMsgpack(frag: NodeFragment): Uint8Array | null {
  if (!isAsciiString(frag.id)) return null;
  const isRef = isNodeRefValue(frag.data);
  let metaSz = 0;
  let payloadSz: number;
  if (isRef) {
    payloadSz = nodeRefSize(frag.data as NodeRef);
  } else {
    const ch = frag.data as Chunk;
    if (!isAsciiString(ch.ref)) return null;
    if (ch.metadata !== null) {
      metaSz = metadataSize(ch.metadata);
      if (metaSz < 0) return null;
      payloadSz = binHeaderSize(metaSz) + metaSz;
    } else {
      payloadSz = 1;
    }
    payloadSz += strHeaderSize(ch.ref.length) + ch.ref.length +
      binHeaderSize(ch.data.byteLength) + ch.data.byteLength;
  }
  if (payloadSz < 0) return null;
  const sz = strHeaderSize(frag.id.length) + frag.id.length + 1 +
    binHeaderSize(payloadSz) + payloadSz +
    (frag.seq !== null ? uintSize(frag.seq) : 1) + 1;
  const out = allocOwnedBytes(sz);
  writeFragmentInto(out, 0, frag, payloadSz, metaSz);
  return out;
}

export function encodePortMsgpack(port: Port): Uint8Array | null {
  const sz = portSize(port);
  if (sz < 0) return null;
  const out = allocOwnedBytes(sz);
  writePortInto(out, 0, port);
  return out;
}

export function encodeActionMessageMsgpack(action: ActionMessage): Uint8Array | null {
  const sz = actionMessageSize(action);
  if (sz < 0) return null;
  const out = allocOwnedBytes(sz);
  writeActionInto(out, 0, action);
  return out;
}

// Per-fragment cached sizes for WireMessage encoding (no recomputation).
let fragSizeCache = new Int32Array(64);
let payloadSizeCache = new Int32Array(64);
let metaSizeCache = new Int32Array(64);

function ensureFragCaches(n: number): void {
  if (n <= fragSizeCache.length) return;
  let cap = fragSizeCache.length;
  while (cap < n) cap *= 2;
  fragSizeCache = new Int32Array(cap);
  payloadSizeCache = new Int32Array(cap);
  metaSizeCache = new Int32Array(cap);
}

export function encodeWireMessageMsgpack(msg: WireMessage): Uint8Array | null {
  const frags = msg.nodeFragments;
  const fragCount = frags.length;
  ensureFragCaches(fragCount);
  let total = 1 + arrayHeaderSize(fragCount);
  let lastMeta: ChunkMetadata | null = null;
  let lastMetaSz = 0;

  for (let i = 0; i < fragCount; i += 1) {
    const frag = frags[i]!;
    if (!isAsciiString(frag.id)) return null;
    const isRef = isNodeRefValue(frag.data);
    let mSz = 0;
    let pSz: number;
    if (isRef) {
      pSz = nodeRefSize(frag.data as NodeRef);
      if (pSz < 0) return null;
    } else {
      const ch = frag.data as Chunk;
      if (ch.ref.length > 0 && !isAsciiString(ch.ref)) return null;
      const meta = ch.metadata;
      if (meta !== null) {
        if (meta === lastMeta) {
          mSz = lastMetaSz;
        } else {
          mSz = metadataSize(meta);
          if (mSz < 0) return null;
          lastMeta = meta;
          lastMetaSz = mSz;
        }
        pSz = binHeaderSize(mSz) + mSz;
      } else {
        pSz = 1;
      }
      pSz += strHeaderSize(ch.ref.length) + ch.ref.length +
        binHeaderSize(ch.data.byteLength) + ch.data.byteLength;
    }
    const fSz = strHeaderSize(frag.id.length) + frag.id.length + 1 +
      binHeaderSize(pSz) + pSz +
      (frag.seq !== null ? uintSize(frag.seq) : 1) + 1;
    fragSizeCache[i] = fSz;
    payloadSizeCache[i] = pSz;
    metaSizeCache[i] = mSz;
    total += binHeaderSize(fSz) + fSz;
  }

  const actions = msg.actions;
  total += arrayHeaderSize(actions.length);
  for (let i = 0; i < actions.length; i += 1) {
    const aSz = actionMessageSize(actions[i]!);
    if (aSz < 0) return null;
    total += binHeaderSize(aSz) + aSz;
  }
  const hdrSz = byteMapSize(msg.headers);
  if (hdrSz < 0) return null;
  total += hdrSz;

  const out = allocOwnedBytes(total);
  let pos = 0;
  out[pos++] = 1; // version
  pos = writeArrayHeader(out, pos, fragCount);
  for (let i = 0; i < fragCount; i += 1) {
    pos = writeBinHeader(out, pos, fragSizeCache[i]!);
    pos = writeFragmentInto(
      out,
      pos,
      frags[i]!,
      payloadSizeCache[i]!,
      metaSizeCache[i]!,
    );
  }
  pos = writeArrayHeader(out, pos, actions.length);
  for (let i = 0; i < actions.length; i += 1) {
    const act = actions[i]!;
    pos = writeBinHeader(out, pos, actionMessageSize(act));
    pos = writeActionInto(out, pos, act);
  }
  writeByteMap(out, pos, msg.headers);
  return out;
}

// --- Direct MessagePack decoders --------------------------------------------

// Mutable cursor shared by decode helpers; reset on each entry.
let rBuf: Uint8Array;
let rPos = 0;
let rEnd = 0;

// Tiny 1-entry cache for repeated ASCII strings (e.g. mimetype across chunks).
const MIME_OCTET = 'application/octet-stream';
const MIME_OCTET_CODES = Uint8Array.from(MIME_OCTET, (c) => c.charCodeAt(0));

function decodeUtf8Slice(buf: Uint8Array, start: number, len: number): string | null {
  if (len === 0) return '';
  if (len === MIME_OCTET_CODES.length && buf[start] === 0x61) {
    let same = true;
    for (let i = 1; i < len; i += 1) {
      if (buf[start + i] !== MIME_OCTET_CODES[i]) {
        same = false;
        break;
      }
    }
    if (same) return MIME_OCTET;
  }
  if (len <= 64) {
    let ascii = true;
    for (let i = 0; i < len; i += 1) {
      if (buf[start + i]! >= 0x80) { ascii = false; break; }
    }
    if (ascii) {
      if (len === 6) {
        return String.fromCharCode(
          buf[start]!, buf[start + 1]!, buf[start + 2]!,
          buf[start + 3]!, buf[start + 4]!, buf[start + 5]!,
        );
      }
      if (len === 7) {
        return String.fromCharCode(
          buf[start]!, buf[start + 1]!, buf[start + 2]!,
          buf[start + 3]!, buf[start + 4]!, buf[start + 5]!,
          buf[start + 6]!,
        );
      }
      if (HAS_NODE_BUFFER) {
        return Buffer.from(buf.buffer, buf.byteOffset + start, len).toString('latin1');
      }
      let str = '';
      for (let i = 0; i < len; i += 1) str += String.fromCharCode(buf[start + i]!);
      return str;
    }
  }
  try {
    const slice = buf.buffer instanceof ArrayBuffer
      ? buf.subarray(start, start + len)
      : buf.slice(start, start + len);
    return utf8Decoder.decode(slice);
  } catch {
    return null;
  }
}

function readStr(): string | null {
  if (rPos >= rEnd) return null;
  const m = rBuf[rPos++]!;
  let len: number;
  if ((m & 0xe0) === 0xa0) {
    len = m & 0x1f;
  } else if (m === 0xd9) {
    if (rPos >= rEnd) return null;
    len = rBuf[rPos++]!;
  } else if (m === 0xda) {
    if (rPos + 2 > rEnd) return null;
    len = (rBuf[rPos]! << 8) | rBuf[rPos + 1]!;
    rPos += 2;
  } else if (m === 0xdb) {
    if (rPos + 4 > rEnd) return null;
    len = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    rPos += 4;
  } else {
    return null;
  }
  if (rPos + len > rEnd) return null;
  const start = rPos;
  rPos += len;
  return decodeUtf8Slice(rBuf, start, len);
}

function readBinLen(): number {
  if (rPos >= rEnd) return -1;
  const m = rBuf[rPos++]!;
  let len: number;
  if (m === 0xc4) {
    if (rPos >= rEnd) return -1;
    len = rBuf[rPos++]!;
  } else if (m === 0xc5) {
    if (rPos + 2 > rEnd) return -1;
    len = (rBuf[rPos]! << 8) | rBuf[rPos + 1]!;
    rPos += 2;
  } else if (m === 0xc6) {
    if (rPos + 4 > rEnd) return -1;
    len = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    rPos += 4;
  } else {
    return -1;
  }
  if (rPos + len > rEnd) return -1;
  return len;
}

function readUint(): number {
  if (rPos >= rEnd) return -1;
  const m = rBuf[rPos++]!;
  if (m <= 0x7f) return m;
  if (m === 0xcc) {
    if (rPos >= rEnd) return -1;
    return rBuf[rPos++]!;
  }
  if (m === 0xcd) {
    if (rPos + 2 > rEnd) return -1;
    const v = (rBuf[rPos]! << 8) | rBuf[rPos + 1]!;
    rPos += 2;
    return v;
  }
  if (m === 0xce) {
    if (rPos + 4 > rEnd) return -1;
    const v = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    rPos += 4;
    return v;
  }
  if (m === 0xcf) {
    if (rPos + 8 > rEnd) return -1;
    const hi = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    const lo = ((rBuf[rPos + 4]! << 24) | (rBuf[rPos + 5]! << 16) |
      (rBuf[rPos + 6]! << 8) | rBuf[rPos + 7]!) >>> 0;
    rPos += 8;
    const v = hi * UINT32_RANGE + lo;
    return Number.isSafeInteger(v) ? v : -1;
  }
  return -1;
}

function readSafeInt(): number | null {
  if (rPos >= rEnd) return null;
  const m = rBuf[rPos++]!;
  if (m <= 0x7f) return m;
  if (m >= 0xe0) return m - 256;
  if (m === 0xcc) {
    if (rPos >= rEnd) return null;
    return rBuf[rPos++]!;
  }
  if (m === 0xcd) {
    if (rPos + 2 > rEnd) return null;
    const v = (rBuf[rPos]! << 8) | rBuf[rPos + 1]!;
    rPos += 2;
    return v;
  }
  if (m === 0xce) {
    if (rPos + 4 > rEnd) return null;
    const v = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    rPos += 4;
    return v;
  }
  if (m === 0xcf) {
    if (rPos + 8 > rEnd) return null;
    const hi = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    const lo = ((rBuf[rPos + 4]! << 24) | (rBuf[rPos + 5]! << 16) |
      (rBuf[rPos + 6]! << 8) | rBuf[rPos + 7]!) >>> 0;
    rPos += 8;
    const v = hi * UINT32_RANGE + lo;
    return Number.isSafeInteger(v) ? v : null;
  }
  if (m === 0xd0) {
    if (rPos >= rEnd) return null;
    const b = rBuf[rPos++]!;
    return b >= 0x80 ? b - 256 : b;
  }
  if (m === 0xd1) {
    if (rPos + 2 > rEnd) return null;
    const u = (rBuf[rPos]! << 8) | rBuf[rPos + 1]!;
    rPos += 2;
    return u >= 0x8000 ? u - 0x10000 : u;
  }
  if (m === 0xd2) {
    if (rPos + 4 > rEnd) return null;
    const v = (rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!;
    rPos += 4;
    return v;
  }
  if (m === 0xd3) {
    if (rPos + 8 > rEnd) return null;
    const hi = (rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!;
    const lo = ((rBuf[rPos + 4]! << 24) | (rBuf[rPos + 5]! << 16) |
      (rBuf[rPos + 6]! << 8) | rBuf[rPos + 7]!) >>> 0;
    rPos += 8;
    const v = hi * UINT32_RANGE + lo;
    return Number.isSafeInteger(v) ? v : null;
  }
  return null;
}

function readArrayLen(): number {
  if (rPos >= rEnd) return -1;
  const m = rBuf[rPos++]!;
  if ((m & 0xf0) === 0x90) return m & 0x0f;
  if (m === 0xdc) {
    if (rPos + 2 > rEnd) return -1;
    const n = (rBuf[rPos]! << 8) | rBuf[rPos + 1]!;
    rPos += 2;
    return n;
  }
  if (m === 0xdd) {
    if (rPos + 4 > rEnd) return -1;
    const n = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    rPos += 4;
    return n;
  }
  return -1;
}

function readMapLen(): number {
  if (rPos >= rEnd) return -1;
  const m = rBuf[rPos++]!;
  if ((m & 0xf0) === 0x80) return m & 0x0f;
  if (m === 0xde) {
    if (rPos + 2 > rEnd) return -1;
    const n = (rBuf[rPos]! << 8) | rBuf[rPos + 1]!;
    rPos += 2;
    return n;
  }
  if (m === 0xdf) {
    if (rPos + 4 > rEnd) return -1;
    const n = ((rBuf[rPos]! << 24) | (rBuf[rPos + 1]! << 16) |
      (rBuf[rPos + 2]! << 8) | rBuf[rPos + 3]!) >>> 0;
    rPos += 4;
    return n;
  }
  return -1;
}

function readByteMap(allowNullWhenEmpty: boolean): ByteMap | null | undefined {
  const count = readMapLen();
  if (count < 0) return undefined;
  if (count === 0) return allowNullWhenEmpty ? null : new Map();
  const map: ByteMap = new Map();
  for (let i = 0; i < count; i += 1) {
    const key = readStr();
    if (key === null || !isValidAsciiName(key)) return undefined;
    const len = readBinLen();
    if (len < 0) return undefined;
    const data = copyOwnedBytes(rBuf, rPos, rPos + len);
    rPos += len;
    map.set(key, data);
  }
  return map;
}

function readMetadataSpan(end: number): ChunkMetadata | null {
  const savedEnd = rEnd;
  rEnd = end;
  const mimetype = readStr();
  if (mimetype === null) { rEnd = savedEnd; return null; }
  let timestamp: Date | null = null;
  if (rPos < rEnd && rBuf[rPos] === 0xc0) {
    rPos += 1;
  } else {
    const micros = readSafeInt();
    if (micros === null) { rEnd = savedEnd; return null; }
    // Floor-divide microseconds to milliseconds for JS Date.
    const ms = Math.floor(micros / 1000);
    const d = new Date(ms);
    if (!Number.isFinite(d.getTime())) { rEnd = savedEnd; return null; }
    timestamp = d;
  }
  const attrs = readByteMap(true);
  if (attrs === undefined || rPos !== rEnd) { rEnd = savedEnd; return null; }
  rEnd = savedEnd;
  return makeOwnedChunkMetadata(mimetype, timestamp, attrs);
}

function readChunkSpan(end: number): Chunk | null {
  const savedEnd = rEnd;
  rEnd = end;
  let metadata: ChunkMetadata | null = null;
  if (rPos < rEnd && rBuf[rPos] === 0xc0) {
    rPos += 1;
  } else {
    const mLen = readBinLen();
    if (mLen < 0) { rEnd = savedEnd; return null; }
    metadata = readMetadataSpan(rPos + mLen);
    if (metadata === null) { rEnd = savedEnd; return null; }
  }
  const ref = readStr();
  if (ref === null) { rEnd = savedEnd; return null; }
  const dataLen = readBinLen();
  if (dataLen < 0) { rEnd = savedEnd; return null; }
  const dataStart = rPos;
  rPos += dataLen;
  if (rPos !== rEnd || (ref.length > 0 && dataLen > 0)) {
    rEnd = savedEnd;
    return null;
  }
  const data = copyOwnedBytes(rBuf, dataStart, dataStart + dataLen);
  rEnd = savedEnd;
  return makeOwnedChunk(metadata, ref, data);
}

function readNodeRefSpan(end: number): NodeRef | null {
  const savedEnd = rEnd;
  rEnd = end;
  const id = readStr();
  if (id === null || !isValidAsciiName(id)) { rEnd = savedEnd; return null; }
  const offset = readUint();
  if (offset < 0 || offset > UINT32_MAX) { rEnd = savedEnd; return null; }
  let length: number | null = null;
  if (rPos < rEnd && rBuf[rPos] === 0xc0) {
    rPos += 1;
  } else {
    const parsed = readUint();
    if (parsed < 0 || parsed > UINT32_RANGE || offset + parsed > UINT32_RANGE) {
      rEnd = savedEnd;
      return null;
    }
    length = parsed;
  }
  // Storage-qualified NodeRefs fall back to WASM.
  if (rPos >= rEnd || rBuf[rPos] !== 0xc0) { rEnd = savedEnd; return null; }
  rPos += 1;
  if (rPos !== rEnd) { rEnd = savedEnd; return null; }
  rEnd = savedEnd;
  return makeOwnedNodeRef(id, offset, length, null);
}

function readFragmentSpan(end: number): NodeFragment | null {
  const savedEnd = rEnd;
  rEnd = end;
  const id = readStr();
  if (id === null || (id.length > 0 && !isValidAsciiName(id))) {
    rEnd = savedEnd;
    return null;
  }
  const unionIdx = readUint();
  if (unionIdx !== 0 && unionIdx !== 1) { rEnd = savedEnd; return null; }
  const pLen = readBinLen();
  if (pLen < 0) { rEnd = savedEnd; return null; }
  const data = unionIdx === 0
    ? readChunkSpan(rPos + pLen)
    : readNodeRefSpan(rPos + pLen);
  if (data === null) { rEnd = savedEnd; return null; }
  let seq: number | null = null;
  if (rPos < rEnd && rBuf[rPos] === 0xc0) {
    rPos += 1;
  } else {
    const parsed = readUint();
    if (parsed < 0 || parsed > UINT32_MAX) { rEnd = savedEnd; return null; }
    seq = parsed;
  }
  if (rPos >= rEnd) { rEnd = savedEnd; return null; }
  const b = rBuf[rPos++]!;
  if (b !== 0xc2 && b !== 0xc3) { rEnd = savedEnd; return null; }
  if (rPos !== rEnd) { rEnd = savedEnd; return null; }
  rEnd = savedEnd;
  return makeOwnedNodeFragment(id, data, seq, b === 0xc3);
}

function readPortSpan(end: number): Port | null {
  const savedEnd = rEnd;
  rEnd = end;
  const name = readStr();
  if (name === null || (name.length > 0 && !isValidAsciiName(name))) {
    rEnd = savedEnd;
    return null;
  }
  const id = readStr();
  if (id === null || (id.length > 0 && !isValidAsciiName(id))) {
    rEnd = savedEnd;
    return null;
  }
  if (rPos !== rEnd) { rEnd = savedEnd; return null; }
  rEnd = savedEnd;
  return makeOwnedPort(name, id);
}

function readActionSpan(end: number): ActionMessage | null {
  const savedEnd = rEnd;
  rEnd = end;
  const id = readStr();
  if (id === null || (id.length > 0 && !isValidAsciiName(id))) {
    rEnd = savedEnd;
    return null;
  }
  const name = readStr();
  if (name === null || (name.length > 0 && !isValidAsciiName(name))) {
    rEnd = savedEnd;
    return null;
  }
  const inCount = readArrayLen();
  if (inCount < 0) { rEnd = savedEnd; return null; }
  const inputs = new Array<Port>(inCount);
  for (let i = 0; i < inCount; i += 1) {
    const pLen = readBinLen();
    if (pLen < 0) { rEnd = savedEnd; return null; }
    const port = readPortSpan(rPos + pLen);
    if (port === null) { rEnd = savedEnd; return null; }
    inputs[i] = port;
  }
  const outCount = readArrayLen();
  if (outCount < 0) { rEnd = savedEnd; return null; }
  const outputs = new Array<Port>(outCount);
  for (let i = 0; i < outCount; i += 1) {
    const pLen = readBinLen();
    if (pLen < 0) { rEnd = savedEnd; return null; }
    const port = readPortSpan(rPos + pLen);
    if (port === null) { rEnd = savedEnd; return null; }
    outputs[i] = port;
  }
  const headers = readByteMap(false);
  if (headers === undefined || headers === null || rPos !== rEnd) {
    rEnd = savedEnd;
    return null;
  }
  rEnd = savedEnd;
  return makeOwnedActionMessage(id, name, inputs, outputs, headers);
}

export function decodeChunkMetadataMsgpack(bytes: Uint8Array): ChunkMetadata | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  return readMetadataSpan(rEnd);
}

export function decodeChunkMsgpack(bytes: Uint8Array): Chunk | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  return readChunkSpan(rEnd);
}

export function decodeNodeRefMsgpack(bytes: Uint8Array): NodeRef | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  return readNodeRefSpan(rEnd);
}

export function decodeNodeFragmentMsgpack(bytes: Uint8Array): NodeFragment | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  return readFragmentSpan(rEnd);
}

export function decodePortMsgpack(bytes: Uint8Array): Port | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  return readPortSpan(rEnd);
}

export function decodeActionMessageMsgpack(bytes: Uint8Array): ActionMessage | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  return readActionSpan(rEnd);
}

export function decodeWireMessageMsgpack(bytes: Uint8Array): WireMessage | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  const version = readUint();
  if (version !== 1) return null;
  const fragCount = readArrayLen();
  if (fragCount < 0) return null;
  const fragments = new Array<NodeFragment>(fragCount);
  for (let i = 0; i < fragCount; i += 1) {
    const fLen = readBinLen();
    if (fLen < 0) return null;
    const frag = readFragmentSpan(rPos + fLen);
    if (frag === null) return null;
    fragments[i] = frag;
  }
  const actCount = readArrayLen();
  if (actCount < 0) return null;
  const actions = new Array<ActionMessage>(actCount);
  for (let i = 0; i < actCount; i += 1) {
    const aLen = readBinLen();
    if (aLen < 0) return null;
    const act = readActionSpan(rPos + aLen);
    if (act === null) return null;
    actions[i] = act;
  }
  const headers = readByteMap(false);
  if (headers === undefined || headers === null || rPos !== rEnd) return null;
  return makeOwnedWireMessage(fragments, actions, headers);
}

// --- Direct concatenated MessagePack Status encoder / decoder ---------------

function writeUtf8ToScratch(pos: number, str: string): number {
  const len = str.length;
  if (len === 0) {
    ensureStatusScratch(pos + 1);
    statusScratch[pos] = 0xa0;
    return pos + 1;
  }
  if (isAsciiString(str)) {
    const hdr = strHeaderSize(len);
    ensureStatusScratch(pos + hdr + len);
    return writeAsciiString(statusScratch, pos, str);
  }
  const encoded = utf8Encoder.encode(str);
  const byteLen = encoded.byteLength;
  const hdr = strHeaderSize(byteLen);
  ensureStatusScratch(pos + hdr + byteLen);
  if (byteLen < 32) {
    statusScratch[pos++] = 0xa0 | byteLen;
  } else if (byteLen <= 0xff) {
    statusScratch[pos++] = 0xd9;
    statusScratch[pos++] = byteLen;
  } else if (byteLen <= 0xffff) {
    statusScratch[pos++] = 0xda;
    statusScratch[pos++] = byteLen >>> 8;
    statusScratch[pos++] = byteLen & 0xff;
  } else {
    statusScratch[pos++] = 0xdb;
    statusScratch[pos++] = (byteLen >>> 24) & 0xff;
    statusScratch[pos++] = (byteLen >>> 16) & 0xff;
    statusScratch[pos++] = (byteLen >>> 8) & 0xff;
    statusScratch[pos++] = byteLen & 0xff;
  }
  statusScratch.set(encoded, pos);
  return pos + byteLen;
}

function isPlainObject(value: unknown): value is Record<string, unknown> {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    return false;
  }
  const proto = Object.getPrototypeOf(value);
  return proto === Object.prototype || proto === null;
}

// Returns new position, or -1 if value needs WASM fallback.
function writeJsonValueToScratch(pos: number, value: unknown, depth: number): number {
  if (depth > STATUS_MAX_DEPTH) return -1;
  if (value === null) {
    ensureStatusScratch(pos + 1);
    statusScratch[pos] = 0xc0;
    return pos + 1;
  }
  const t = typeof value;
  if (t === 'boolean') {
    ensureStatusScratch(pos + 1);
    statusScratch[pos] = value ? 0xc3 : 0xc2;
    return pos + 1;
  }
  if (t === 'string') {
    return writeUtf8ToScratch(pos, value as string);
  }
  if (t === 'number') {
    const n = value as number;
    if (!Number.isFinite(n)) return -1;
    if (Number.isSafeInteger(n) && !Object.is(n, -0)) {
      ensureStatusScratch(pos + 9);
      return writeInt(statusScratch, pos, n);
    }
    ensureStatusScratch(pos + 9);
    statusScratch[pos] = 0xcb;
    statusScratchView.setFloat64(pos + 1, n, false);
    return pos + 9;
  }
  if (Array.isArray(value)) {
    const len = value.length;
    ensureStatusScratch(pos + 5);
    pos = writeArrayHeader(statusScratch, pos, len);
    for (let i = 0; i < len; i += 1) {
      pos = writeJsonValueToScratch(pos, value[i], depth + 1);
      if (pos < 0) return -1;
    }
    return pos;
  }
  if (!isPlainObject(value)) return -1;
  // Bail out on getters/proxies or exotic descriptors; WASM handles errors.
  const keys = Object.keys(value);
  if (keys.length > 1) keys.sort();
  ensureStatusScratch(pos + 5);
  pos = writeMapHeader(statusScratch, pos, keys.length);
  for (let i = 0; i < keys.length; i += 1) {
    const k = keys[i]!;
    const desc = Object.getOwnPropertyDescriptor(value, k);
    if (desc === undefined || desc.get !== undefined) return -1;
    pos = writeUtf8ToScratch(pos, k);
    pos = writeJsonValueToScratch(pos, desc.value, depth + 1);
    if (pos < 0) return -1;
  }
  return pos;
}

export function packStatusFast(status: Status): Uint8Array | null {
  if (typeof status !== 'object' || status === null) return null;
  if ((status as unknown as { payloads?: unknown }).payloads !== undefined) {
    return null;
  }
  const code = status.code;
  const message = status.message;
  if (
    !Number.isInteger(code) ||
    code < StatusCode.OK ||
    code > StatusCode.UNAUTHENTICATED ||
    typeof message !== 'string'
  ) {
    return null;
  }
  const details = status.details;
  if (details === undefined || (Array.isArray(details) && details.length === 0)) {
    let pos = 0;
    ensureStatusScratch(1);
    statusScratch[pos++] = code;
    pos = writeUtf8ToScratch(pos, code === StatusCode.OK ? '' : message);
    ensureStatusScratch(pos + 1);
    statusScratch[pos++] = 0x90;
    return copyOwnedBytes(statusScratch, 0, pos);
  }
  if (code === StatusCode.OK || !Array.isArray(details)) return null;
  for (let i = 0; i < details.length; i += 1) {
    const d = details[i];
    if (!isPlainObject(d)) return null;
    const typeDesc = Object.getOwnPropertyDescriptor(d, 'type');
    if (typeDesc !== undefined &&
        (typeDesc.get !== undefined || typeDesc.value === 'a11.status.payload')) {
      return null;
    }
  }
  let pos = 0;
  ensureStatusScratch(1);
  statusScratch[pos++] = code;
  pos = writeUtf8ToScratch(pos, message);
  ensureStatusScratch(pos + 5);
  pos = writeArrayHeader(statusScratch, pos, details.length);
  for (let i = 0; i < details.length; i += 1) {
    pos = writeJsonValueToScratch(pos, details[i], 1);
    if (pos < 0) return null;
  }
  return copyOwnedBytes(statusScratch, 0, pos);
}

const F64_SCRATCH = new ArrayBuffer(8);
const F64_BYTES = new Uint8Array(F64_SCRATCH);
const F64_VIEW = new DataView(F64_SCRATCH);

function readJsonValue(depth: number): unknown {
  if (depth > STATUS_MAX_DEPTH || rPos >= rEnd) return undefined;
  const m = rBuf[rPos]!;
  if (m <= 0x7f) { rPos += 1; return m; }
  if (m >= 0xe0) { rPos += 1; return m - 256; }
  if ((m & 0xe0) === 0xa0) {
    rPos += 1;
    const len = m & 0x1f;
    if (rPos + len > rEnd) return undefined;
    const s = decodeUtf8Slice(rBuf, rPos, len);
    rPos += len;
    return s === null ? undefined : s;
  }
  if ((m & 0xf0) === 0x80) {
    rPos += 1;
    return readJsonMap(m & 0x0f, depth);
  }
  if ((m & 0xf0) === 0x90) {
    rPos += 1;
    return readJsonArray(m & 0x0f, depth);
  }
  if (m === 0xc0) { rPos += 1; return null; }
  if (m === 0xc2) { rPos += 1; return false; }
  if (m === 0xc3) { rPos += 1; return true; }
  if (m === 0xd9 || m === 0xda || m === 0xdb) {
    const s = readStr();
    return s === null ? undefined : s;
  }
  if ((m >= 0xcc && m <= 0xd3)) {
    const n = readSafeInt();
    return n === null ? undefined : n;
  }
  if (m === 0xcb) {
    if (rPos + 9 > rEnd) return undefined;
    for (let i = 0; i < 8; i += 1) F64_BYTES[i] = rBuf[rPos + 1 + i]!;
    rPos += 9;
    return F64_VIEW.getFloat64(0, false);
  }
  if (m === 0xca) {
    if (rPos + 5 > rEnd) return undefined;
    for (let i = 0; i < 4; i += 1) F64_BYTES[i] = rBuf[rPos + 1 + i]!;
    rPos += 5;
    return F64_VIEW.getFloat32(0, false);
  }
  if (m === 0xdc || m === 0xdd) {
    const n = readArrayLen();
    return n < 0 ? undefined : readJsonArray(n, depth);
  }
  if (m === 0xde || m === 0xdf) {
    const n = readMapLen();
    return n < 0 ? undefined : readJsonMap(n, depth);
  }
  return undefined;
}

function readJsonArray(count: number, depth: number): unknown[] | undefined {
  const arr = new Array<unknown>(count);
  for (let i = 0; i < count; i += 1) {
    const v = readJsonValue(depth + 1);
    if (v === undefined) return undefined;
    arr[i] = v;
  }
  return arr;
}

function readJsonMap(count: number, depth: number): Record<string, unknown> | undefined {
  const obj: Record<string, unknown> = {};
  for (let i = 0; i < count; i += 1) {
    const k = readStr();
    if (k === null || k === '__proto__') return undefined;
    const v = readJsonValue(depth + 1);
    if (v === undefined) return undefined;
    obj[k] = v;
  }
  return obj;
}

export function decodeStatusFast(bytes: Uint8Array): Status | null {
  rBuf = bytes;
  rPos = 0;
  rEnd = bytes.byteLength;
  const code = readSafeInt();
  if (code === null || code < StatusCode.OK || code > StatusCode.UNAUTHENTICATED) {
    return null;
  }
  const message = readStr();
  if (message === null) return null;
  const count = readArrayLen();
  if (count < 0) return null;
  if (count === 0) {
    if (rPos !== rEnd) return null;
    return { code, message: code === StatusCode.OK ? '' : message, details: [] };
  }
  if (code === StatusCode.OK) return null;
  const details = new Array<Record<string, unknown>>(count);
  for (let i = 0; i < count; i += 1) {
    const n = readMapLen();
    if (n < 0) return null;
    const obj = readJsonMap(n, 1);
    if (obj === undefined || obj.type === 'a11.status.payload') return null;
    details[i] = obj;
  }
  return rPos === rEnd ? { code, message, details } : null;
}
