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

import { A11WasmError, createBridge } from "./bridge.mjs";
import {
  BinReader,
  BinWriter,
  DATA_KIND_ID,
  readActionMessage,
  readChunk,
  readChunkMetadata,
  readNodeFragment,
  readNodeRef,
  readPort,
  readWireMessage,
  writeActionMessage,
  writeChunk,
  writeChunkMetadata,
  writeNodeFragment,
  writeNodeRef,
  writePort,
  writeWireMessage,
} from "./bin_codec.mjs";
import {StatusCode} from "./status.mjs";

export { A11WasmError } from "./bridge.mjs";

const PACKET_TYPE_SIZE = 1;
const PACKET_ID_OFFSET = PACKET_TYPE_SIZE;
const PACKET_SEQUENCE_OFFSET = PACKET_ID_OFFSET + BigUint64Array.BYTES_PER_ELEMENT;
const PACKET_COUNT_OFFSET = PACKET_SEQUENCE_OFFSET + Uint32Array.BYTES_PER_ELEMENT;
const PACKET_PAYLOAD_OFFSET = PACKET_COUNT_OFFSET + Uint32Array.BYTES_PER_ELEMENT;

export async function createA11Wasm(options = {}) {
  const factory = options.factory ??
    (await import(new URL("./build/a11.mjs", import.meta.url))).default;
  const module = await factory(options.locateFile ? { locateFile: options.locateFile } : {});

  const {
    scratchInput: input,
    scratchString: string,
    jsonInput,
    result,
    textResult,
    jsonResult,
    fastBytes,
    fastView,
    writeScratch,
    decoder,
  } = createBridge(module);

  const hasFastOut = typeof module._a11_wasm_out_header === "function";
  const hasBinCodec = hasFastOut &&
    typeof module._a11_wasm_data_encode_bin === "function" &&
    typeof module._a11_wasm_data_decode_bin === "function";
  const hasFastStatus = hasFastOut &&
    typeof module._a11_wasm_status_pack_fast === "function" &&
    typeof module._a11_wasm_status_unpack_fast === "function";
  const hasFastFraming = hasFastOut &&
    typeof module._a11_wasm_frame_parse_fast === "function" &&
    typeof module._a11_wasm_frame_split_fast === "function" &&
    typeof module._a11_wasm_reassembler_feed_fast === "function";

  const wire = {
    encode(value) {
      return jsonInput(value, (p, n) =>
        result(module._a11_wasm_wire_encode(p, n)));
    },
    decode(bytes) {
      return input(bytes, (p, n) => jsonResult(module._a11_wasm_wire_decode(p, n)));
    },
    decodeFragment(bytes) {
      return input(bytes, (p, n) => jsonResult(module._a11_wasm_fragment_decode(p, n)));
    },
  };

  const status = {
    pack(value) {
      if (hasFastStatus && value && typeof value === "object" &&
          Number.isInteger(value.code) && typeof value.message === "string" &&
          value.payloads === undefined) {
        const details = value.details;
        if (details === undefined || (Array.isArray(details) && details.length === 0)) {
          return string(value.message, (mp, ml) =>
            fastBytes(module._a11_wasm_status_pack_fast(value.code, mp, ml, 0, 0, 0)));
        }
        if (Array.isArray(details)) {
          let trusted = value.code !== 0 ? 1 : 0;
          if (trusted) {
            for (let i = 0; i < details.length; i++) {
              const d = details[i];
              if (!d || typeof d !== "object" || Array.isArray(d) ||
                  d.type === "a11.status.payload") {
                trusted = 0;
                break;
              }
            }
          }
          const detailsJson = JSON.stringify(details);
          return string(value.message, (mp, ml) =>
            string(detailsJson, (dp, dl) =>
              fastBytes(module._a11_wasm_status_pack_fast(
                value.code, mp, ml, dp, dl, trusted))));
        }
      }
      return jsonInput(value, (p, n) =>
        result(module._a11_wasm_status_pack(p, n)));
    },
    unpack(bytes) {
      if (hasFastStatus) {
        return input(bytes, (p, n) =>
          fastView(module._a11_wasm_status_unpack_fast(p, n),
            (heap, addr, len, nodeBuf) => {
              const code = (heap[addr] | (heap[addr + 1] << 8) |
                (heap[addr + 2] << 16) | (heap[addr + 3] << 24)) | 0;
              const msgLen = (heap[addr + 4] | (heap[addr + 5] << 8) |
                (heap[addr + 6] << 16) | (heap[addr + 7] << 24)) >>> 0;
              const msgStart = addr + 8;
              const message = msgLen === 0 ? ""
                : nodeBuf !== null ? nodeBuf.toString("utf8", msgStart, msgStart + msgLen)
                : heap.buffer instanceof ArrayBuffer
                  ? decoder.decode(heap.subarray(msgStart, msgStart + msgLen))
                  : decoder.decode(heap.slice(msgStart, msgStart + msgLen));
              const detOff = msgStart + msgLen;
              const detLen = (heap[detOff] | (heap[detOff + 1] << 8) |
                (heap[detOff + 2] << 16) | (heap[detOff + 3] << 24)) >>> 0;
              let details = [];
              if (detLen > 0) {
                const detStart = detOff + 4;
                const detailsJson = nodeBuf !== null
                  ? nodeBuf.toString("utf8", detStart, detStart + detLen)
                  : heap.buffer instanceof ArrayBuffer
                    ? decoder.decode(heap.subarray(detStart, detStart + detLen))
                    : decoder.decode(heap.slice(detStart, detStart + detLen));
                details = JSON.parse(detailsJson);
              }
              return { code, message, details };
            }));
      }
      return input(bytes, (p, n) =>
        jsonResult(module._a11_wasm_status_unpack(p, n)));
    },
    chunk(value, closing = false) {
      return jsonInput(value, (p, n) =>
        result(module._a11_wasm_status_chunk(p, n, closing ? 1 : 0)));
    },
    fromChunk(bytes) {
      return input(bytes, (p, n) =>
        jsonResult(module._a11_wasm_status_from_chunk(p, n)));
    },
  };

  const data = {
    validateName(value) {
      return string(value, (p, n) =>
        result(module._a11_wasm_name_validate(p, n)));
    },
    encode(kind, value) {
      return string(kind, (kp, kn) =>
        jsonInput(value, (p, n) =>
          result(module._a11_wasm_data_encode(kp, kn, p, n))));
    },
    decode(kind, bytes) {
      return string(kind, (kp, kn) =>
        input(bytes, (p, n) =>
          jsonResult(module._a11_wasm_data_decode(kp, kn, p, n))));
    },
    encodeNative: hasBinCodec ? (kind, value, isNodeRef) => {
      const kindId = DATA_KIND_ID[kind];
      if (kindId === undefined) throw new RangeError(`Unknown kind: ${kind}`);
      return writeScratch(
        w => {
          if (kindId === 0) writeChunkMetadata(w, value);
          else if (kindId === 1) writeChunk(w, value);
          else if (kindId === 2) writeNodeRef(w, value);
          else if (kindId === 3) writeNodeFragment(w, value, isNodeRef);
          else if (kindId === 4) writePort(w, value);
          else if (kindId === 5) writeActionMessage(w, value);
          else writeWireMessage(w, value, isNodeRef);
        },
        (p, n) => fastBytes(module._a11_wasm_data_encode_bin(kindId, p, n)),
      );
    } : undefined,
    decodeNative: hasBinCodec ? (kind, bytes, factories) => {
      const kindId = DATA_KIND_ID[kind];
      if (kindId === undefined) throw new RangeError(`Unknown kind: ${kind}`);
      return input(bytes, (p, n) =>
        fastView(module._a11_wasm_data_decode_bin(kindId, p, n),
          (heap, addr, len, nodeBuf) => {
            const r = new BinReader(heap, addr, len, nodeBuf);
            if (kindId === 0) return readChunkMetadata(r, factories);
            if (kindId === 1) return readChunk(r, factories);
            if (kindId === 2) return readNodeRef(r, factories);
            if (kindId === 3) return readNodeFragment(r, factories);
            if (kindId === 4) return readPort(r, factories);
            if (kindId === 5) return readActionMessage(r, factories);
            return readWireMessage(r, factories);
          }));
    } : undefined,
  };

  const schema = {
    validate(value) {
      return jsonInput(value, (p, n) =>
        result(module._a11_wasm_schema_validate(p, n)));
    },
    describe(value, runnable, allPorts) {
      return jsonInput(value, (p, n) =>
        jsonResult(module._a11_wasm_schema_describe(
          p, n, runnable ? 1 : 0, allPorts ? 1 : 0)));
    },
    parse(value) {
      return jsonInput(value, (p, n) =>
        jsonResult(module._a11_wasm_schema_parse(p, n)));
    },
    entries(value) {
      return jsonInput(value, (p, n) =>
        jsonResult(module._a11_wasm_schema_entries(p, n)));
    },
  };

  const streamReference = {
    toChunk(value) {
      return jsonInput(value, (p, n) =>
        result(module._a11_wasm_stream_reference_to_chunk(p, n)));
    },
    fromChunk(bytes) {
      return input(bytes, (p, n) =>
        jsonResult(module._a11_wasm_stream_reference_from_chunk(p, n)));
    },
  };

  const authorization = {
    encode(value) {
      return jsonInput(value, (p, n) =>
        result(module._a11_wasm_authorization_encode(p, n)));
    },
    decode(bytes) {
      return input(bytes, (p, n) =>
        jsonResult(module._a11_wasm_authorization_decode(p, n)));
    },
    toText(value) {
      return jsonInput(value, (p, n) =>
        textResult(module._a11_wasm_authorization_to_text(p, n)));
    },
    fromText(value) {
      return string(value, (p, n) =>
        jsonResult(module._a11_wasm_authorization_from_text(p, n)));
    },
  };

  const serialization = {
    jsonToChunk(value, mimetype = '') {
      return string(mimetype, (mp, mn) =>
        jsonInput(value, (p, n) =>
          result(module._a11_wasm_json_to_chunk(p, n, mp, mn))));
    },
    jsonFromChunk(bytes, patterns = []) {
      return input(bytes, (p, n) =>
        jsonInput(patterns, (sp, sn) =>
          jsonResult(module._a11_wasm_json_from_chunk(p, n, sp, sn))));
    },
    bytesToChunk(bytes, mimetype) {
      return string(mimetype, (mp, mn) =>
        input(bytes, (p, n) =>
          result(module._a11_wasm_bytes_to_chunk(p, n, mp, mn))));
    },
    bytesFromChunk(bytes) {
      return input(bytes, (p, n) =>
        result(module._a11_wasm_bytes_from_chunk(p, n)));
    },
  };

  const framing = {
    validateOptions(options) {
      result(module._a11_wasm_frame_options_validate(options.packetSize,
        options.maxMessageSize, options.maxPendingMessages,
        options.maxPendingBytes));
    },
    parse(bytes) {
      const packed = hasFastFraming
        ? input(bytes, (p, n) => fastBytes(module._a11_wasm_frame_parse_fast(p, n)))
        : input(bytes, (p, n) => result(module._a11_wasm_frame_parse(p, n)));
      const view = new DataView(packed.buffer, packed.byteOffset,
        packed.byteLength);
      return {
        type: view.getUint8(0),
        transientId: view.getBigUint64(PACKET_ID_OFFSET, true),
        sequence: view.getUint32(PACKET_SEQUENCE_OFFSET, true),
        packetCount: view.getUint32(PACKET_COUNT_OFFSET, true),
        payload: packed.subarray(PACKET_PAYLOAD_OFFSET),
      };
    },
    split(bytes, transientId, packetSize = 64 * 1024) {
      const id = typeof transientId === "bigint" ? transientId : BigInt(transientId);
      const packed = hasFastFraming
        ? input(bytes, (p, n) => fastBytes(
            module._a11_wasm_frame_split_fast(p, n, id, packetSize)))
        : input(bytes, (p, n) => result(
            module._a11_wasm_frame_split(p, n, id, packetSize)));
      const packets = [];
      const view = new DataView(packed.buffer, packed.byteOffset, packed.byteLength);
      for (let offset = 0; offset < packed.length;) {
        if (offset + 4 > packed.length) throw new Error("invalid packet list");
        const length = view.getUint32(offset, true);
        offset += 4;
        if (offset + length > packed.length) throw new Error("invalid packet length");
        packets.push(packed.subarray(offset, offset + length));
        offset += length;
      }
      return packets;
    },
    reassembler(options = {}) {
      const handle = module._a11_wasm_reassembler_new(
        options.packetSize ?? 64 * 1024,
        options.maxMessageSize ?? 16 * 1024 * 1024,
        options.maxPendingMessages ?? 32,
        options.maxPendingBytes ?? 32 * 1024 * 1024);
      if (!handle) throw new RangeError("invalid reassembler limits");
      let disposed = false;
      return {
        get pendingMessageCount() {
          if (disposed) throw new Error("reassembler is disposed");
          return module._a11_wasm_reassembler_pending_messages(handle);
        },
        get pendingByteCount() {
          if (disposed) throw new Error("reassembler is disposed");
          return module._a11_wasm_reassembler_pending_bytes(handle);
        },
        clear() {
          if (disposed) throw new Error("reassembler is disposed");
          module._a11_wasm_reassembler_clear(handle);
        },
        feed(packet) {
          if (disposed) throw new Error("reassembler is disposed");
          return hasFastFraming
            ? input(packet, (p, n) => fastBytes(
                module._a11_wasm_reassembler_feed_fast(handle, p, n)))
            : input(packet, (p, n) => result(
                module._a11_wasm_reassembler_feed(handle, p, n)));
        },
        dispose() {
          if (!disposed) module._a11_wasm_reassembler_free(handle);
          disposed = true;
        },
      };
    },
  };

  function runtime(storageId = "local", options = {}) {
    const handle = string(storageId, (p, n) => module._a11_wasm_runtime_new(p, n));
    if (!handle) throw new Error("WASM runtime allocation failed");
    let disposed = false;
    const listeners = new Map();
    function live() {
      if (disposed) throw new Error("runtime is disposed");
    }
    function wake(id, error = null) {
      const waiting = listeners.get(id);
      if (!waiting) return;
      listeners.delete(id);
      for (const done of waiting) done(error);
    }
    function wakeAll(error = null) {
      for (const id of listeners.keys()) wake(id, error);
    }
    function waitForChange(id, signal, deadline) {
      return new Promise((resolve, reject) => {
        const end = deadline instanceof Date ? deadline.getTime() : (deadline ?? undefined);
        if (end !== undefined && (!Number.isFinite(end) || end < 0)) {
          reject(new RangeError("deadline must be an epoch millisecond value"));
          return;
        }
        const timeout = end === undefined ? null : Math.max(0, end - Date.now());
        if (signal?.aborted) {
          reject(new A11WasmError(StatusCode.CANCELLED, "node read cancelled"));
          return;
        }
        if (timeout === 0) {
          reject(new A11WasmError(StatusCode.DEADLINE_EXCEEDED, "node read deadline exceeded"));
          return;
        }
        const waiting = listeners.get(id) ?? new Set();
        listeners.set(id, waiting);
        let timer = null;
        let settled = false;
        const done = (error) => {
          if (settled) return;
          settled = true;
          waiting.delete(done);
          if (waiting.size === 0) listeners.delete(id);
          if (timer !== null) clearTimeout(timer);
          signal?.removeEventListener("abort", onAbort);
          if (error) reject(error);
          else resolve();
        };
        const onAbort = () => done(new A11WasmError(StatusCode.CANCELLED, "node read cancelled"));
        waiting.add(done);
        signal?.addEventListener("abort", onAbort, { once: true });
        if (timeout !== null) {
          timer = setTimeout(() => done(new A11WasmError(StatusCode.DEADLINE_EXCEEDED, "node read deadline exceeded")), timeout);
        }
      });
    }
    const api = {
      register(name) {
        live();
        string(name, (p, n) => result(module._a11_wasm_runtime_register(handle, p, n)));
      },
      invoke(action) {
        live();
        jsonInput(action, (p, n) =>
          result(module._a11_wasm_runtime_invoke(handle, p, n)));
        wakeAll();
      },
      nextAction() {
        live();
        return jsonResult(module._a11_wasm_runtime_next_action(handle));
      },
      finishAction(id, code = 0, message = "") {
        live();
        string(id, (ip, il) => string(message, (mp, ml) =>
          result(module._a11_wasm_runtime_finish_action(handle, ip, il, code, mp, ml))));
        wakeAll();
      },
      append(id, bytes, mimetype = "") {
        live();
        string(id, (ip, il) => input(bytes, (dp, dl) => string(mimetype, (mp, ml) =>
          result(module._a11_wasm_runtime_node_append(handle, ip, il, dp, dl, mp, ml)))));
        wake(id);
      },
      appendRef(id, ref) {
        live();
        string(id, (ip, il) => jsonInput(ref, (rp, rl) =>
          result(module._a11_wasm_runtime_node_append_ref(handle, ip, il, rp, rl))));
        wake(id);
      },
      putFragment(fragment) {
        live();
        const seq = Number(jsonInput(fragment, (p, n) =>
          textResult(module._a11_wasm_runtime_node_put_fragment(handle, p, n))));
        wake(fragment.id);
        return seq;
      },
      putMany(fragments) {
        live();
        const seqs = jsonInput(fragments, (p, n) =>
          jsonResult(module._a11_wasm_runtime_node_put_many(handle, p, n)));
        for (const fragment of fragments) wake(fragment.id);
        return seqs;
      },
      close(id, code = 0, message = "") {
        live();
        string(id, (ip, il) => string(message, (mp, ml) =>
          result(module._a11_wasm_runtime_node_close(handle, ip, il, code, mp, ml))));
        wake(id);
      },
      readBytes(id, index) {
        live();
        return string(id, (p, n) => result(module._a11_wasm_runtime_node_read(handle, p, n, index)));
      },
      readData(id, index) {
        live();
        return string(id, (p, n) => result(
          module._a11_wasm_runtime_node_read_data(handle, p, n, index)));
      },
      read(id, index) {
        return wire.decodeFragment(api.readBytes(id, index));
      },
      readByArrival(id, arrival) {
        live();
        const bytes = string(id, (p, n) => result(
          module._a11_wasm_runtime_node_read_arrival(handle, p, n, arrival)));
        return wire.decodeFragment(bytes);
      },
      clearData(id, seq) {
        live();
        const bytes = string(id, (p, n) => result(
          module._a11_wasm_runtime_node_clear_data(handle, p, n, seq)));
        return wire.decodeFragment(bytes);
      },
      arrivalSeq(id, arrival) {
        live();
        return Number(string(id, (p, n) => textResult(
          module._a11_wasm_runtime_node_arrival_seq(handle, p, n, arrival))));
      },
      finalSeq(id) {
        live();
        return string(id, (p, n) => jsonResult(
          module._a11_wasm_runtime_node_final_seq(handle, p, n)));
      },
      async waitForFragment(id, index, wait = {}) {
        live();
        for (;;) {
          if (wait.signal?.aborted) throw new A11WasmError(StatusCode.CANCELLED, "node read cancelled");
          try {
            return api.read(id, index);
          } catch (error) {
            if (!(error instanceof A11WasmError) || (error.code !== 5 && error.code !== 14)) {
              throw error;
            }
          }
          await waitForChange(id, wait.signal, wait.deadline);
        }
      },
      waitForChange(id, wait = {}) {
        live();
        return waitForChange(id, wait.signal, wait.deadline);
      },
      async *stream(id, wait = {}) {
        let index = wait.from ?? 0;
        for (;;) {
          try {
            yield await api.waitForFragment(id, index++, wait);
          } catch (error) {
            if (error instanceof A11WasmError && error.code === 11) return;
            throw error;
          }
        }
      },
      count(id) {
        live();
        return Number(string(id, (p, n) => textResult(
          module._a11_wasm_runtime_node_count(handle, p, n))));
      },
      closed(id) {
        live();
        return string(id, (p, n) => textResult(
          module._a11_wasm_runtime_node_closed(handle, p, n))) === "true";
      },
      resolve(ref, limits = {}) {
        live();
        const bytes = jsonInput(ref, (p, n) =>
          result(module._a11_wasm_runtime_resolve(handle, p, n,
            limits.maxDepth ?? 8, limits.maxChunks ?? 1024)));
        return wire.decode(bytes).node_fragments ?? [];
      },
      async resolveAsync(ref, limits = {}) {
        if (ref.storage && ref.storage.id !== storageId) {
          if (!options.resolveStorage) {
            throw new A11WasmError(StatusCode.UNAVAILABLE, "reference storage needs a host resolver");
          }
          return options.resolveStorage(ref.storage, ref, limits);
        }
        return api.resolve(ref, limits);
      },
      exportSnapshot() {
        live();
        return result(module._a11_wasm_runtime_export_snapshot(handle));
      },
      importSnapshot(bytes) {
        live();
        input(bytes, (p, n) => result(module._a11_wasm_runtime_import_snapshot(handle, p, n)));
        wakeAll();
      },
      async runPending(handlers) {
        live();
        for (;;) {
          const action = api.nextAction();
          if (action === null) return;
          const handler = handlers[action.name];
          if (!handler) {
            api.finishAction(action.id, 5, `action ${action.name} has no handler`);
            continue;
          }
          try {
            await handler(action, api);
            api.finishAction(action.id);
          } catch (error) {
            api.finishAction(action.id, 13, String(error));
            throw error;
          }
        }
      },
      dispose() {
        wakeAll(new A11WasmError(StatusCode.CANCELLED, "runtime disposed"));
        if (!disposed) module._a11_wasm_runtime_free(handle);
        disposed = true;
      },
    };
    return api;
  }

  return {
    flow(request) {
      return jsonInput(request, (p, n) =>
        jsonResult(module._a11_wasm_flow_request(p, n)));
    },
    wire,
    data,
    schema,
    streamReference,
    authorization,
    serialization,
    status,
    framing,
    runtime,
    async openPersistentRuntime(adapter, storageId = "local", options = {}) {
      const rt = runtime(storageId, options);
      try {
        const saved = await adapter.load();
        if (saved !== null) rt.importSnapshot(saved);
      } catch (error) {
        rt.dispose();
        throw error;
      }
      let saveQueue = Promise.resolve();
      const save = () => {
        const snapshot = rt.exportSnapshot();
        saveQueue = saveQueue.catch(() => {}).then(() => adapter.save(snapshot));
        return saveQueue;
      };
      Object.assign(rt, {
        flush: save,
        async appendDurable(id, bytes, mimetype = "") {
          rt.append(id, bytes, mimetype);
          await save();
        },
        async appendRefDurable(id, ref) {
          rt.appendRef(id, ref);
          await save();
        },
        async closeDurable(id, code = 0, message = "") {
          rt.close(id, code, message);
          await save();
        },
        async finishActionDurable(id, code = 0, message = "") {
          rt.finishAction(id, code, message);
          await save();
        },
        async disposeDurable() {
          await saveQueue;
          rt.dispose();
        },
      });
      return rt;
    },
  };
}
