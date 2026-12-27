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
  typeof Buffer === "function" && typeof Buffer.from === "function";
const SCRATCH_CAPACITY = 512 * 1024;
const MIME_CACHE_SIZE = 256;

import {A11WasmError, normalizeStatus} from './status.mjs';
import {BinWriter} from './bin_codec.mjs';

export {A11WasmError} from './status.mjs';

export function createBridge(module) {
  let heap = module.HEAPU8;
  let heapU32 = new Uint32Array(heap.buffer);
  let heapI32 = new Int32Array(heap.buffer);
  let heapView = new DataView(heap.buffer);
  let heapBuf = HAS_NODE_BUFFER ? Buffer.from(heap.buffer) : null;
  let scratchBase = 0;
  let scratchTop = MIME_CACHE_SIZE;
  let outHeaderIndex = -1;
  let cachedMimeStr = null;
  let cachedMimeLen = 0;
  let linearWriter = new BinWriter(false);
  let linearInUse = false;

  function heapBytes() {
    // Another WASM thread can grow memory without updating this JS worker's
    // exported HEAPU8. Reuse a view until the actual memory buffer changes.
    const buffer = module.wasmMemory?.buffer ?? module.HEAPU8.buffer;
    if (heap.buffer !== buffer || heap.byteLength !== buffer.byteLength) {
      heap = new Uint8Array(buffer);
      heapU32 = new Uint32Array(buffer);
      heapI32 = new Int32Array(buffer);
      heapView = new DataView(buffer);
      if (HAS_NODE_BUFFER) heapBuf = Buffer.from(buffer);
    }
    return heap;
  }

  function ensureOutHeader() {
    if (outHeaderIndex < 0) {
      const ptr = module._a11_wasm_out_header();
      if (!ptr) throw new Error("WASM out header unavailable");
      outHeaderIndex = ptr >>> 2;
    }
    return outHeaderIndex;
  }

  function throwFastError(code) {
    const idx = ensureOutHeader();
    const bytes = heapBytes();
    const address = heapU32[idx];
    const length = heapU32[idx + 1];
    const message = decodeUtf8FromHeap(bytes, address, length);
    let status;
    try { status = normalizeStatus(JSON.parse(message), message); }
    catch { status = {code, message, details: []}; }
    throw new A11WasmError(status);
  }

  function fastBytes(code) {
    if (code !== 0) throwFastError(code);
    const idx = ensureOutHeader();
    const bytes = heapBytes();
    if (heapU32[idx + 3] === 0) return null;
    const length = heapU32[idx + 1];
    if (length === 0) return new Uint8Array(0);
    const address = heapU32[idx];
    return bytes.slice(address, address + length);
  }

  function getOutRc() {
    const idx = ensureOutHeader();
    heapBytes();
    return heapI32[idx + 4];
  }

  function fastView(code, readFn) {
    if (code !== 0) throwFastError(code);
    const idx = ensureOutHeader();
    const bytes = heapBytes();
    if (heapU32[idx + 3] === 0) return null;
    const address = heapU32[idx];
    const length = heapU32[idx + 1];
    return readFn(bytes, address, length, heapBuf);
  }

  function ensureScratch() {
    if (scratchBase === 0) {
      scratchBase = module._malloc(SCRATCH_CAPACITY);
      if (!scratchBase) throw new Error("WASM allocation failed");
    }
    return scratchBase;
  }

  function decodeUtf8FromHeap(bytes, address, length) {
    if (length === 0) return "";
    if (HAS_NODE_BUFFER) {
      return heapBuf.toString("utf8", address, address + length);
    }
    if (bytes.buffer instanceof ArrayBuffer) {
      return decoder.decode(bytes.subarray(address, address + length));
    }
    return decoder.decode(bytes.slice(address, address + length));
  }

  function input(bytes, use) {
    if (!(bytes instanceof Uint8Array)) throw new TypeError("expected Uint8Array");
    const pointer = module._malloc(Math.max(1, bytes.length));
    if (!pointer) throw new Error("WASM allocation failed");
    try {
      heapBytes().set(bytes, pointer);
      return use(pointer, bytes.length);
    } finally {
      module._free(pointer);
    }
  }

  function scratchInput(bytes, use) {
    if (!(bytes instanceof Uint8Array)) throw new TypeError("expected Uint8Array");
    const length = bytes.length;
    const aligned = (Math.max(1, length) + 7) & ~7;
    if (aligned <= SCRATCH_CAPACITY - scratchTop) {
      const base = ensureScratch();
      const pointer = base + scratchTop;
      const savedTop = scratchTop;
      scratchTop = savedTop + aligned;
      try {
        if (length > 0) heapBytes().set(bytes, pointer);
        return use(pointer, length);
      } finally {
        scratchTop = savedTop;
      }
    }
    return input(bytes, use);
  }

  function scratchString(value, use) {
    const strLen = value.length;
    if (strLen === 0) {
      const base = ensureScratch();
      return use(base, 0);
    }
    const maxBytes = strLen * 3;
    const avail = SCRATCH_CAPACITY - scratchTop;
    if (HAS_NODE_BUFFER) {
      const byteLen = maxBytes <= avail
        ? maxBytes
        : Buffer.byteLength(value, "utf8");
      if (byteLen <= avail) {
        const base = ensureScratch();
        const pointer = base + scratchTop;
        heapBytes();
        const written = heapBuf.write(value, pointer, avail, "utf8");
        const aligned = (Math.max(1, written) + 7) & ~7;
        const savedTop = scratchTop;
        scratchTop = savedTop + aligned;
        try {
          return use(pointer, written);
        } finally {
          scratchTop = savedTop;
        }
      }
      const encoded = Buffer.from(value, "utf8");
      return input(
        new Uint8Array(encoded.buffer, encoded.byteOffset, encoded.byteLength),
        use,
      );
    }
    if (maxBytes <= avail) {
      const base = ensureScratch();
      const pointer = base + scratchTop;
      const view = heapBytes();
      if (view.buffer instanceof ArrayBuffer) {
        const { written } = encoder.encodeInto(
          value,
          view.subarray(pointer, pointer + avail),
        );
        const aligned = (Math.max(1, written) + 7) & ~7;
        const savedTop = scratchTop;
        scratchTop = savedTop + aligned;
        try {
          return use(pointer, written);
        } finally {
          scratchTop = savedTop;
        }
      }
    }
    return scratchInput(encoder.encode(value), use);
  }

  function cachedMime(value) {
    const base = ensureScratch();
    if (value === cachedMimeStr) {
      return cachedMimeLen;
    }
    const strLen = value.length;
    if (strLen === 0) {
      cachedMimeStr = "";
      cachedMimeLen = 0;
      return 0;
    }
    if (strLen * 3 > MIME_CACHE_SIZE) return -1;
    const bytes = heapBytes();
    let written = 0;
    if (HAS_NODE_BUFFER) {
      written = heapBuf.write(value, base, MIME_CACHE_SIZE, "utf8");
    } else if (bytes.buffer instanceof ArrayBuffer) {
      written = encoder.encodeInto(value, bytes.subarray(base, base + MIME_CACHE_SIZE)).written;
    } else {
      const encoded = encoder.encode(value);
      if (encoded.byteLength > MIME_CACHE_SIZE) return -1;
      bytes.set(encoded, base);
      written = encoded.byteLength;
    }
    cachedMimeStr = value;
    cachedMimeLen = written;
    return written;
  }

  function writeScratch(writeFn, use) {
    const avail = SCRATCH_CAPACITY - scratchTop;
    if (!linearInUse && avail >= 4096) {
      const base = ensureScratch();
      const pointer = base + scratchTop;
      const savedTop = scratchTop;
      const bytes = heapBytes();
      linearInUse = true;
      linearWriter.bindLinear(bytes, heapView, heapBuf, pointer, avail);
      let spilled = false;
      let length = 0;
      let spillView = null;
      try {
        writeFn(linearWriter);
        spilled = linearWriter.isSpilled();
        if (spilled) {
          spillView = linearWriter.finishView();
        } else {
          length = linearWriter.pos - pointer;
        }
      } finally {
        linearInUse = false;
      }
      if (!spilled) {
        const aligned = (Math.max(1, length) + 7) & ~7;
        scratchTop = savedTop + aligned;
        try {
          return use(pointer, length);
        } finally {
          scratchTop = savedTop;
        }
      }
      return input(spillView, use);
    }
    const w = new BinWriter(true);
    try {
      writeFn(w);
      return scratchInput(w.finishView(), use);
    } finally {
      w.release();
    }
  }

  function jsonInput(value, use) {
    return scratchString(JSON.stringify(value), use);
  }

  function string(value, use) {
    return input(encoder.encode(value), use);
  }

  async function asyncInput(bytes, use) {
    if (!(bytes instanceof Uint8Array)) throw new TypeError("expected Uint8Array");
    const pointer = module._malloc(Math.max(1, bytes.length));
    if (!pointer) throw new Error("WASM allocation failed");
    try {
      heapBytes().set(bytes, pointer);
      return await use(pointer, bytes.length);
    } finally {
      module._free(pointer);
    }
  }

  function throwResultError(pointer, code) {
    const address = module._a11_wasm_result_data(pointer);
    const length = module._a11_wasm_result_size(pointer);
    const message = decodeUtf8FromHeap(heapBytes(), address, length);
    let status;
    try { status = normalizeStatus(JSON.parse(message), message); }
    catch { status = {code, message, details: []}; }
    throw new A11WasmError(status);
  }

  function result(pointer) {
    if (!pointer) throw new Error("WASM result allocation failed");
    try {
      const code = module._a11_wasm_result_code(pointer);
      if (code) throwResultError(pointer, code);
      if (!module._a11_wasm_result_ready(pointer)) return null;
      const length = module._a11_wasm_result_size(pointer);
      if (length === 0) return new Uint8Array(0);
      const address = module._a11_wasm_result_data(pointer);
      return heapBytes().slice(address, address + length);
    } finally {
      module._a11_wasm_result_free(pointer);
    }
  }

  function textResult(pointer) {
    if (!pointer) throw new Error("WASM result allocation failed");
    try {
      const code = module._a11_wasm_result_code(pointer);
      if (code) throwResultError(pointer, code);
      if (!module._a11_wasm_result_ready(pointer)) return null;
      const length = module._a11_wasm_result_size(pointer);
      if (length === 0) return "";
      const address = module._a11_wasm_result_data(pointer);
      return decodeUtf8FromHeap(heapBytes(), address, length);
    } finally {
      module._a11_wasm_result_free(pointer);
    }
  }

  function jsonResult(pointer) {
    return JSON.parse(textResult(pointer));
  }

  return {
    input,
    asyncInput,
    string,
    scratchInput,
    scratchString,
    jsonInput,
    result,
    textResult,
    jsonResult,
    fastBytes,
    fastView,
    getOutRc,
    heapBytes,
    getHeapU32: () => { heapBytes(); return heapU32; },
    getHeapI32: () => { heapBytes(); return heapI32; },
    getHeapBuf: () => { heapBytes(); return heapBuf; },
    ensureScratch,
    cachedMime,
    writeScratch,
    encoder,
    decoder,
  };
}
