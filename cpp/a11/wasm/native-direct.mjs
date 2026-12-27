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
import { BIN_OP, BinReader, BinWriter, readChunk, writeChunk } from "./bin_codec.mjs";
import { normalizeStatus, statusFromThrown, StatusCode } from "./status.mjs";

const DEFAULT_HOST_ACTION_TIMEOUT_MS = 30_000;

export async function createDirectTransport({
  moduleUrl,
  wasmUrl,
  host,
  hostActions,
  sessionCallbacks,
  activeCallbacks,
  hostStreams,
  locallyDetached,
  hostChannels,
  channelCallbacks,
  channelDoneListeners,
  attachedChannelStreams,
  releaseHostStream,
  getApi,
}) {
  const createModule = (await import(moduleUrl)).default;
  const module = await createModule({
    locateFile: name => (name.endsWith(".wasm") ? wasmUrl : name),
  });
  const bridge = createBridge(module);
  const {
    scratchInput,
    scratchString,
    jsonInput,
    textResult,
    fastView,
    getOutRc,
    heapBytes,
    getHeapU32,
    getHeapI32,
    getHeapBuf,
    ensureScratch,
    cachedMime,
    writeScratch,
    decoder,
  } = bridge;

  const objects = module._a11_wasm_native_objects_new();
  if (!objects) throw new Error("native object state allocation failed");
  const outAsyncKeyPtr = module._malloc(4);
  if (!outAsyncKeyPtr) throw new Error("WASM async key allocation failed");

  if (typeof module._a11_wasm_enable_fast_binary_channel === "function") {
    module._a11_wasm_enable_fast_binary_channel(1);
  }

  let disposed = false;
  let drainingSends = false;
  let drainingDone = false;
  let drainingFlowOutputs = false;
  let flowStreamSerial = 0;
  const pendingFlowOutputs = new Map();
  let lastSendIdBytes = null;
  let lastSendIdStr = "";
  const hasPendingSendsIdx =
    typeof module._a11_wasm_has_pending_sends_ptr === "function"
      ? (module._a11_wasm_has_pending_sends_ptr() >>> 2)
      : -1;
  function maybeDrainSends() {
    if (hasPendingSendsIdx >= 0) {
      if (getHeapI32()[hasPendingSendsIdx] !== 0) drainSends();
    } else {
      drainSends();
    }
  }

  function drainFlowOutputs() {
    if (disposed || drainingFlowOutputs) return;
    if (typeof module._a11_wasm_flow_drain_outputs !== "function") return;
    drainingFlowOutputs = true;
    try {
      for (;;) {
        const packed = fastView(
          module._a11_wasm_flow_drain_outputs(),
          (heap, addr, len) => heap.slice(addr, addr + len),
        );
        if (packed === null || packed.byteLength < 4) return;
        const count = (packed[0] | (packed[1] << 8) | (packed[2] << 16) |
          (packed[3] << 24)) >>> 0;
        const packedNodeBuf = typeof Buffer === "function"
          ? Buffer.from(packed.buffer, packed.byteOffset, packed.byteLength)
          : null;
        let pos = 4;
        for (let i = 0; i < count; i++) {
          const streamId = (packed[pos] | (packed[pos + 1] << 8) |
            (packed[pos + 2] << 16) | (packed[pos + 3] << 24)) >>> 0;
          const portLen = (packed[pos + 4] | (packed[pos + 5] << 8) |
            (packed[pos + 6] << 16) | (packed[pos + 7] << 24)) >>> 0;
          pos += 8;
          const port = decoder.decode(packed.subarray(pos, pos + portLen));
          pos += portLen;
          const dataLen = (packed[pos] | (packed[pos + 1] << 8) |
            (packed[pos + 2] << 16) | (packed[pos + 3] << 24)) >>> 0;
          pos += 4;
          const start = pos;
          pos += dataLen;
          const item = pendingFlowOutputs.get(streamId);
          if (item) {
            try {
              const chunk = readChunk(
                new BinReader(packed, start, dataLen, packedNodeBuf),
                item.factories,
              );
              item.onOutput(port, chunk);
            } catch (error) {
              item.onError(error);
            }
          }
        }
      }
    } finally {
      drainingFlowOutputs = false;
    }
  }

  function drainSends() {
    if (disposed || drainingSends) return;
    drainingSends = true;
    try {
      for (;;) {
        const packed = fastView(
          module._a11_wasm_channel_drain_sends(),
          (heap, addr, len) => heap.slice(addr, addr + len),
        );
        if (packed === null || packed.byteLength < 4) return;
        const count = (packed[0] | (packed[1] << 8) | (packed[2] << 16) |
          (packed[3] << 24)) >>> 0;
        let pos = 4;
        for (let i = 0; i < count; i++) {
          const idLen = (packed[pos] | (packed[pos + 1] << 8) |
            (packed[pos + 2] << 16) | (packed[pos + 3] << 24)) >>> 0;
          pos += 4;
          let streamId;
          if (lastSendIdBytes !== null && lastSendIdBytes.length === idLen) {
            let same = true;
            for (let k = 0; k < idLen; k++) {
              if (packed[pos + k] !== lastSendIdBytes[k]) { same = false; break; }
            }
            if (same) {
              streamId = lastSendIdStr;
            } else {
              streamId = decoder.decode(packed.subarray(pos, pos + idLen));
              lastSendIdStr = streamId;
              lastSendIdBytes = packed.slice(pos, pos + idLen);
            }
          } else {
            streamId = decoder.decode(packed.subarray(pos, pos + idLen));
            lastSendIdStr = streamId;
            lastSendIdBytes = packed.slice(pos, pos + idLen);
          }
          pos += idLen;
          const dataLen = (packed[pos] | (packed[pos + 1] << 8) |
            (packed[pos + 2] << 16) | (packed[pos + 3] << 24)) >>> 0;
          pos += 4;
          const packet = dataLen > 0
            ? packed.subarray(pos, pos + dataLen)
            : new Uint8Array(0);
          pos += dataLen;
          dispatchBinarySend(streamId, packet);
        }
      }
    } finally {
      drainingSends = false;
    }
  }

  function drainBinDone() {
    if (disposed || drainingDone) return;
    drainingDone = true;
    try {
      for (;;) {
        const packed = fastView(
          module._a11_wasm_native_drain_bin_done(),
          (heap, addr, len) => heap.slice(addr, addr + len),
        );
        if (packed === null || packed.byteLength < 4) return;
        const count = (packed[0] | (packed[1] << 8) | (packed[2] << 16) |
          (packed[3] << 24)) >>> 0;
        const packedNodeBuf = typeof Buffer === "function"
          ? Buffer.from(packed.buffer, packed.byteOffset, packed.byteLength)
          : null;
        let pos = 4;
        for (let i = 0; i < count; i++) {
          const key = (packed[pos] | (packed[pos + 1] << 8) |
            (packed[pos + 2] << 16) | (packed[pos + 3] << 24)) >>> 0;
          const code = (packed[pos + 4] | (packed[pos + 5] << 8) |
            (packed[pos + 6] << 16) | (packed[pos + 7] << 24)) | 0;
          const ready = (packed[pos + 8] | (packed[pos + 9] << 8) |
            (packed[pos + 10] << 16) | (packed[pos + 11] << 24)) >>> 0;
          const len = (packed[pos + 12] | (packed[pos + 13] << 8) |
            (packed[pos + 14] << 16) | (packed[pos + 15] << 24)) >>> 0;
          pos += 16;
          const start = pos;
          pos += len;
          deliverBinDone(key, code, ready, packed, start, len, packedNodeBuf);
        }
      }
    } finally {
      drainingDone = false;
    }
  }

  function drainAll() {
    if (disposed) return;
    module._a11_wasm_native_drain_all();
    drainSends();
    drainFlowOutputs();
    drainBinDone();
  }

  let futexSeqIdx = -1;
  if (typeof Atomics.waitAsync === "function" &&
      typeof module._a11_wasm_drain_seq_ptr === "function" &&
      typeof module._a11_wasm_enable_futex_drain === "function" &&
      heapBytes().buffer instanceof SharedArrayBuffer) {
    const seqPtr = module._a11_wasm_drain_seq_ptr();
    if (seqPtr) {
      futexSeqIdx = seqPtr >>> 2;
      module._a11_wasm_enable_futex_drain(1);
      const waitLoop = () => {
        if (disposed) return;
        for (;;) {
          const i32 = getHeapI32();
          const seen = Atomics.load(i32, futexSeqIdx);
          drainAll();
          if (disposed) return;
          const res = Atomics.waitAsync(getHeapI32(), futexSeqIdx, seen);
          if (!res.async) continue;
          res.value.then(waitLoop);
          return;
        }
      };
      waitLoop();
    }
  }
  let serial = 0;
  const runningTasks = new Map();
  const readyWaiters = new Map();
  const pendingFlows = new Map();
  const pendingBinOps = new Map();

  // Emscripten unrefs pthread pool workers in Node; keep the event loop alive
  // whenever an async WASM task or pending binary op is awaiting pthread work.
  let activeAsync = 0;
  let loopRefd = false;
  let unrefPending = false;
  let keepalive = setInterval(() => {}, 1 << 30);
  keepalive.unref?.();
  function retainLoop() {
    if (activeAsync++ === 0 && !loopRefd && keepalive !== null) {
      loopRefd = true;
      keepalive.ref?.();
    }
  }
  function releaseLoop() {
    if (activeAsync > 0 && --activeAsync === 0 && !unrefPending && keepalive !== null) {
      unrefPending = true;
      const defer = typeof setImmediate === "function" ? setImmediate : queueMicrotask;
      defer(() => {
        unrefPending = false;
        if (activeAsync === 0 && loopRefd && keepalive !== null) {
          loopRefd = false;
          keepalive.unref?.();
        }
      });
    }
  }

  // Shared deadline sweeper avoids per-chunk/per-action setTimeout churn
  // when callers pass large timeouts (e.g. 10_000 ms or 30_000 ms).
  let sweepTimer = null;
  let sweepNow = 0;
  let timedCount = 0;
  let idleSweeps = 0;
  const timedActions = new Set();
  function ensureSweeper() {
    idleSweeps = 0;
    if (sweepTimer !== null) return;
    sweepNow = Date.now();
    sweepTimer = setInterval(() => {
      if (disposed) {
        clearInterval(sweepTimer);
        sweepTimer = null;
        return;
      }
      if (timedCount === 0 && timedActions.size === 0) {
        if (++idleSweeps >= 2) {
          clearInterval(sweepTimer);
          sweepTimer = null;
        }
        return;
      }
      idleSweeps = 0;
      const now = Date.now();
      sweepNow = now;
      for (const [key, entry] of pendingBinOps) {
        if (entry.deadlineAt !== undefined && now >= entry.deadlineAt) {
          pendingBinOps.delete(key);
          timedCount--;
          releaseLoop();
          if (entry.signal !== undefined) {
            entry.signal.removeEventListener("abort", entry.abort);
          }
          if (entry.op !== BIN_OP.ACTION_WAIT && entry.op !== BIN_OP.ACTION_WAIT_DISPATCH) {
            module._a11_wasm_native_bin_cancel(objects, key);
          }
          entry.reject(new A11WasmError(
            StatusCode.DEADLINE_EXCEEDED,
            "native operation deadline exceeded",
          ));
        }
      }
      for (const act of timedActions) {
        if (now >= act.deadlineAt) {
          timedActions.delete(act);
          act.onTimeout();
        }
      }
    }, 25);
    sweepTimer.unref?.();
  }

  let cachedU32 = new Uint32Array(heapBytes().buffer);
  function heapU32() {
    const h = heapBytes();
    if (cachedU32.buffer !== h.buffer || cachedU32.byteLength !== h.byteLength) {
      cachedU32 = new Uint32Array(h.buffer);
    }
    return cachedU32;
  }

  function deliverBinDone(key, code, ready, bytes, addr, len, nodeBuf) {
    const item = pendingBinOps.get(key);
    if (item === undefined) return;
    pendingBinOps.delete(key);
    releaseLoop();
    if (item.deadlineAt !== undefined) timedCount--;
    if (item.timer !== undefined) clearTimeout(item.timer);
    if (item.signal !== undefined) {
      item.signal.removeEventListener("abort", item.abort);
      if (item.signal.aborted) {
        item.reject(new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"));
        return;
      }
    }
    if (code === 0) {
      try {
        item.resolve(ready === 0 ? null : item.readFn(bytes, addr, len, nodeBuf));
      } catch (error) {
        item.reject(error);
      }
      return;
    }
    try {
      const message = len === 0 ? ""
        : nodeBuf !== null ? nodeBuf.toString("utf8", addr, addr + len)
        : bytes.buffer instanceof ArrayBuffer
          ? decoder.decode(bytes.subarray(addr, addr + len))
          : decoder.decode(bytes.slice(addr, addr + len));
      let status;
      try { status = normalizeStatus(JSON.parse(message), message); }
      catch { status = { code, message, details: [] }; }
      item.reject(new A11WasmError(status));
    } catch (error) {
      item.reject(error);
    }
  }

  module.__a11WasmCompletion = pointer =>
    module._a11_wasm_completion_notify(pointer);

  module.__a11WasmTaskReady = key => {
    const finish = readyWaiters.get(key);
    if (finish !== undefined) finish();
  };

  module.__a11WasmDrainBinDone = () => { drainBinDone(); };
  module.__a11WasmDrainBinarySends = () => { drainSends(); };
  module.__a11WasmDrainAll = () => { drainAll(); };

  module.__a11WasmBinDone = (key, code, ready, ptr, len) => {
    const heap = heapBytes();
    deliverBinDone(key, code, ready, heap, ptr, len, getHeapBuf());
  };

  module.__a11WasmActionCancelled = id => {
    queueMicrotask(() => activeCallbacks.get(id)?.abort());
  };

  module.__a11WasmFlowOutput = (idStr, port, chunk) => {
    const id = Number(idStr);
    const flow = pendingFlows.get(id);
    if (flow?.onOutput) {
      try {
        flow.onOutput(port, chunk);
      } catch (error) {
        flow.fail(error);
      }
    }
  };

  function completeHostAction(pendingPtr, status) {
    if (disposed) return;
    const code = Number.isInteger(status?.code) ? status.code : StatusCode.INTERNAL;
    if (code === 0) {
      module._a11_wasm_host_action_complete(pendingPtr, 0, 0, 0, 0, 0);
      return;
    }
    const msg = typeof status?.message === "string" ? status.message : "";
    const details = Array.isArray(status?.details) && status.details.length > 0
      ? JSON.stringify(status.details)
      : "";
    if (details.length === 0) {
      scratchString(msg, (mp, ml) =>
        module._a11_wasm_host_action_complete(pendingPtr, code, mp, ml, 0, 0));
    } else {
      scratchString(msg, (mp, ml) =>
        scratchString(details, (dp, dl) =>
          module._a11_wasm_host_action_complete(pendingPtr, code, mp, ml, dp, dl)));
    }
  }

  module.__a11WasmInvokeActionAsync = (pendingPtr, actionId, name, flowId) => {
    const registered = hostActions.get(name);
    const flow = flowId ? pendingFlows.get(Number(flowId)) : undefined;
    const signal = flow?.signal;
    const callbackController = new AbortController();
    activeCallbacks.set(actionId, callbackController);
    const remaining = Math.max(
      0,
      (flow?.deadlineAt ?? Date.now() + DEFAULT_HOST_ACTION_TIMEOUT_MS) - Date.now(),
    );
    let settled = false;
    let timer = null;
    let sweepEntry = null;
    const onAbort = () => callbackController.abort();
    const finish = status => {
      if (settled) return;
      settled = true;
      if (timer !== null) clearTimeout(timer);
      if (sweepEntry !== null) timedActions.delete(sweepEntry);
      signal?.removeEventListener("abort", onAbort);
      activeCallbacks.delete(actionId);
      completeHostAction(pendingPtr, status);
    };
    const onTimeout = () => {
      callbackController.abort();
      finish({
        code: StatusCode.DEADLINE_EXCEEDED,
        message: "Host action deadline exceeded",
        details: [],
      });
    };
    if (remaining >= 100) {
      sweepEntry = { deadlineAt: Date.now() + remaining, onTimeout };
      timedActions.add(sweepEntry);
      ensureSweeper();
    } else {
      timer = setTimeout(onTimeout, remaining);
    }
    callbackController.signal.addEventListener("abort", () => {
      finish({
        code: StatusCode.CANCELLED,
        message: "Host action cancelled",
        details: [],
      });
    }, { once: true });
    if (signal?.aborted) onAbort();
    else signal?.addEventListener("abort", onAbort, { once: true });

    Promise.resolve().then(async () => {
      if (!registered) {
        return {
          code: StatusCode.NOT_FOUND,
          message: `Host action ${name} is not registered`,
          details: [],
        };
      }
      const api = getApi();
      const result = await registered.handler(
        api.action(name, actionId),
        { signal: callbackController.signal },
      );
      return result === undefined
        ? { code: StatusCode.OK, message: "", details: [] }
        : normalizeStatus(result, "Host action returned an invalid status");
    }).catch(error => statusFromThrown(error, "Host action failed"))
      .then(finish);
  };

  module.__a11WasmInvokeSession = (sessionId, eventJson) => {
    const event = JSON.parse(eventJson);
    const callbacks = sessionCallbacks.get(sessionId);
    const stream = hostStreams.get(event?.streamId) ??
      attachedChannelStreams.get(`${sessionId}\0${event?.streamId}`);
    const invoked = Promise.resolve().then(async () => {
      if (!callbacks || !stream) {
        return {
          code: StatusCode.NOT_FOUND,
          message: "Session callback or stream is unavailable",
          details: [],
        };
      }
      const callback = event.kind === "message"
        ? callbacks.onMessage
        : event.kind === "done"
          ? callbacks.onDone
          : null;
      if (callback === null) {
        return {
          code: StatusCode.UNIMPLEMENTED,
          message: "Unknown session callback event",
          details: [],
        };
      }
      if (!callback) return { code: StatusCode.OK, message: "", details: [] };
      const result = event.kind === "message"
        ? await callback(event.message, stream.host ?? stream)
        : await callback(stream.host ?? stream);
      return result === undefined
        ? { code: StatusCode.OK, message: "", details: [] }
        : normalizeStatus(result, "Session callback returned an invalid status");
    }).catch(error => statusFromThrown(error, "Session callback failed"));
    let timer;
    const timed = new Promise(resolve => {
      timer = setTimeout(() => resolve({
        code: StatusCode.DEADLINE_EXCEEDED,
        message: "Session callback deadline exceeded",
        details: [],
      }), DEFAULT_HOST_ACTION_TIMEOUT_MS);
    });
    return Promise.race([invoked, timed]).finally(() => clearTimeout(timer));
  };

  module.__a11WasmChannelDone = (streamId, statusJson) => {
    const cb = channelDoneListeners.get(streamId);
    if (!cb) return;
    channelDoneListeners.delete(streamId);
    try { cb(JSON.parse(statusJson)); } catch {}
  };

  module.__a11WasmWireEvent = async (streamId, kind, payload) => {
    try {
      const callbacks = channelCallbacks.get(streamId);
      if (callbacks) {
        if (kind === "message") {
          return normalizeStatus(
            await callbacks.onMessage(payload),
            "Invalid channel message callback status",
          );
        }
        if (kind === "half_close") {
          return normalizeStatus(
            await callbacks.onMessage(null, payload),
            "Invalid channel half-close callback status",
          );
        }
        if (kind === "done") {
          return normalizeStatus(
            await callbacks.onDone(payload),
            "Invalid channel done callback status",
          );
        }
      }
      const stream = hostStreams.get(streamId);
      if (kind === "done" && (!stream || locallyDetached.has(stream))) {
        return { code: StatusCode.OK, message: "", details: [] };
      }
      if (!stream) {
        return {
          code: StatusCode.NOT_FOUND,
          message: "Host wire stream is not attached",
          details: [],
        };
      }
      let result;
      if (kind === "message") result = await stream.send(payload);
      else if (kind === "half_close") result = await stream.halfClose(payload);
      else if (kind === "done") {
        if (payload.code !== StatusCode.OK) result = await stream.abort(payload);
      } else {
        return {
          code: StatusCode.UNIMPLEMENTED,
          message: `Unknown host wire event ${kind}`,
          details: [],
        };
      }
      const out = result === undefined
        ? { code: StatusCode.OK, message: "", details: [] }
        : normalizeStatus(result, "Host wire stream returned an invalid status");
      if (kind === "done") void releaseHostStream(streamId).catch(() => {});
      return out;
    } catch (error) {
      if (kind === "done") void releaseHostStream(streamId).catch(() => {});
      return statusFromThrown(error, "Host wire stream operation failed");
    }
  };

  module.__a11WasmBinaryEvent = async (streamId, kind, payload) => {
    if (!disposed && kind !== "open") {
      drainSends();
    }
    try {
      const channel = hostChannels.get(streamId);
      if (!channel) {
        return {
          status: {
            code: StatusCode.NOT_FOUND,
            message: "Host binary channel is unknown",
            details: [],
          },
        };
      }
      let value;
      let status;
      if (kind === "open") status = await channel.open();
      else if (kind === "buffered_amount") {
        const result = channel.bufferedAmount();
        if (result && typeof result === "object" && typeof result.code === "number") {
          status = result;
        } else {
          value = result;
        }
      } else if (kind === "is_open") {
        value = channel.isOpen();
      } else if (kind === "close") status = channel.close();
      else if (kind === "abort") {
        status = channel.abort ? channel.abort(payload) : channel.close();
      } else if (kind === "reset") status = channel.resetCallbacks();
      else {
        return {
          status: {
            code: StatusCode.UNIMPLEMENTED,
            message: `Unknown binary event ${kind}`,
            details: [],
          },
        };
      }
      return {
        status: status === undefined
          ? { code: StatusCode.OK, message: "", details: [] }
          : normalizeStatus(status, "Invalid BinaryChannel status"),
        value,
      };
    } catch (error) {
      return {
        status: statusFromThrown(error, "Host binary channel operation failed"),
      };
    }
  };

  function reportSendError(streamId, status) {
    if (disposed) return;
    const code = Number.isInteger(status?.code) && status.code > 0
      ? status.code
      : StatusCode.INTERNAL;
    const msg = typeof status?.message === "string"
      ? status.message
      : "Host binary channel send failed";
    scratchString(streamId, (ip, il) =>
      scratchString(msg, (mp, ml) =>
        module._a11_wasm_channel_emit_error(objects, ip, il, code, mp, ml)));
  }

  function dispatchBinarySend(streamId, packet) {
    if (disposed) return StatusCode.CANCELLED;
    const channel = hostChannels.get(streamId);
    if (!channel) {
      reportSendError(streamId, {
        code: StatusCode.NOT_FOUND,
        message: "Host binary channel is unknown",
      });
      return StatusCode.NOT_FOUND;
    }
    try {
      const raw = channel.send(packet);
      if (raw === undefined || raw === null) return 0;
      const status = normalizeStatus(raw, "Invalid BinaryChannel status");
      if (status.code !== StatusCode.OK) {
        reportSendError(streamId, status);
        return status.code;
      }
      return 0;
    } catch (error) {
      const status = statusFromThrown(error, "Host binary channel send failed");
      reportSendError(streamId, status);
      return status.code;
    }
  }

  module.__a11WasmBinarySend = (streamId, ptr, len, heapStringPtr) => {
    let packet;
    try {
      packet = len > 0 ? heapBytes().slice(ptr, ptr + len) : new Uint8Array(0);
    } finally {
      if (heapStringPtr !== 0) module._a11_wasm_string_free(heapStringPtr);
    }
    return dispatchBinarySend(streamId, packet);
  };

  module.__a11WasmBinaryIsOpen = streamId => {
    if (disposed) return 2 + StatusCode.CANCELLED;
    const channel = hostChannels.get(streamId);
    if (!channel) return 2 + StatusCode.NOT_FOUND;
    try {
      const value = channel.isOpen();
      if (typeof value !== "boolean") return 2 + StatusCode.INTERNAL;
      return value ? 1 : 0;
    } catch {
      return 2 + StatusCode.INTERNAL;
    }
  };

  module.__a11WasmBinaryBufferedAmount = (streamId, outPtr) => {
    if (disposed) return StatusCode.CANCELLED;
    drainSends();
    const channel = hostChannels.get(streamId);
    if (!channel) return StatusCode.NOT_FOUND;
    try {
      const value = channel.bufferedAmount();
      if (value && typeof value === "object" && typeof value.code === "number") {
        return value.code > 0 ? value.code : StatusCode.INTERNAL;
      }
      if (!Number.isSafeInteger(value) || value < 0) return StatusCode.INTERNAL;
      const view = new DataView(heapBytes().buffer);
      view.setBigUint64(outPtr, BigInt(value), true);
      return 0;
    } catch {
      return StatusCode.INTERNAL;
    }
  };

  function emitChannelMessage(streamId, packet) {
    if (disposed) return;
    scratchString(streamId, (ip, il) =>
      scratchInput(packet, (dp, dl) =>
        module._a11_wasm_channel_emit_message(objects, ip, il, dp, dl)));
    maybeDrainSends();
  }

  function attachPendingBinOp(op, readFn, options) {
    return attachPendingBinOpFast(
      op,
      readFn,
      options?.timeoutMs,
      options?.deadlineMs,
      options?.signal,
    );
  }

  function attachPendingBinOpFast(op, readFn, timeoutMs, deadlineMs, signal) {
    const key = getHeapU32()[outAsyncKeyPtr >>> 2];
    // Fast path for the common streaming read (timeoutMs >= 100, no signal).
    if (signal === undefined && deadlineMs === undefined &&
        timeoutMs !== undefined && timeoutMs >= 100) {
      retainLoop();
      ensureSweeper();
      timedCount++;
      const deadlineAt = sweepNow + timeoutMs;
      return new Promise((resolve, reject) => {
        pendingBinOps.set(key, { resolve, reject, readFn, op, deadlineAt });
      });
    }
    const now = (deadlineMs !== undefined || (timeoutMs !== undefined && timeoutMs >= 100))
      ? Date.now()
      : 0;
    const waitMs = timeoutMs !== undefined
      ? timeoutMs
      : deadlineMs !== undefined
        ? Math.max(0, deadlineMs - now)
        : undefined;
    if (waitMs !== undefined && waitMs <= 0) {
      if (op !== BIN_OP.ACTION_WAIT && op !== BIN_OP.ACTION_WAIT_DISPATCH) {
        module._a11_wasm_native_bin_cancel(objects, key);
      }
      return Promise.reject(
        new A11WasmError(StatusCode.DEADLINE_EXCEEDED, "native operation deadline exceeded"),
      );
    }
    retainLoop();
    if (signal !== undefined || waitMs !== undefined) {
      return new Promise((resolve, reject) => {
        const entry = {
          resolve,
          reject,
          readFn,
          op,
          signal,
          abort: undefined,
          timer: undefined,
          deadlineAt: undefined,
        };
        if (signal !== undefined) {
          entry.abort = () => {
            if (!pendingBinOps.has(key)) return;
            module._a11_wasm_native_bin_cancel(objects, key);
          };
          signal.addEventListener("abort", entry.abort, { once: true });
        }
        if (waitMs !== undefined) {
          if (waitMs >= 100) {
            entry.deadlineAt = deadlineMs !== undefined ? deadlineMs : now + waitMs;
            timedCount++;
            ensureSweeper();
          } else {
            entry.timer = setTimeout(() => {
              if (!pendingBinOps.has(key)) return;
              pendingBinOps.delete(key);
              releaseLoop();
              if (entry.signal !== undefined) {
                entry.signal.removeEventListener("abort", entry.abort);
              }
              if (op !== BIN_OP.ACTION_WAIT && op !== BIN_OP.ACTION_WAIT_DISPATCH) {
                module._a11_wasm_native_bin_cancel(objects, key);
              }
              reject(new A11WasmError(
                StatusCode.DEADLINE_EXCEEDED,
                "native operation deadline exceeded",
              ));
            }, waitMs);
          }
        }
        pendingBinOps.set(key, entry);
      });
    }
    return new Promise((resolve, reject) => {
      pendingBinOps.set(key, { resolve, reject, readFn, op });
    });
  }

  function execBin(op, writeFn, readFn, options) {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    const signal = options?.signal;
    if (signal !== undefined && signal.aborted) {
      return Promise.reject(
        new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"),
      );
    }
    writeScratch(writeFn, (p, n) =>
      module._a11_wasm_native_bin_exec(objects, op, p, n, outAsyncKeyPtr));
    const rc = getOutRc();
    if (rc === -2) {
      maybeDrainSends();
      return null;
    }
    if (rc === 0) {
      let value;
      try {
        value = fastView(0, readFn);
      } catch (error) {
        maybeDrainSends();
        return Promise.reject(error);
      }
      maybeDrainSends();
      return Promise.resolve(value);
    }
    if (rc > 0) {
      try {
        fastView(rc, readFn);
      } catch (error) {
        maybeDrainSends();
        return Promise.reject(error);
      }
    }
    const pending = attachPendingBinOp(op, readFn, options);
    maybeDrainSends();
    return pending;
  }

  const readU32Result = (heap, addr) =>
    (heap[addr] | (heap[addr + 1] << 8) | (heap[addr + 2] << 16) |
      (heap[addr + 3] << 24)) >>> 0;

  execBin.lastAsyncKey = () => getHeapU32()[outAsyncKeyPtr >>> 2];

  execBin.putChunkFastSync = (handle, flags, seq, mime, data, signal) => {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    if (signal !== undefined && signal.aborted) {
      return Promise.reject(
        new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"),
      );
    }
    const hasMeta = (flags & 4) !== 0;
    let mimePtr = 0;
    let mimeLen = 0;
    if (hasMeta && mime.length > 0) {
      const cachedLen = cachedMime(mime);
      if (cachedLen < 0) return undefined;
      mimePtr = ensureScratch();
      mimeLen = cachedLen;
    }
    if (data.byteLength === 0) {
      module._a11_wasm_node_put_chunk_fast(
        objects, handle, flags, seq >>> 0, mimePtr, mimeLen, 0, 0, outAsyncKeyPtr);
    } else {
      scratchInput(data, (dp, dl) =>
        module._a11_wasm_node_put_chunk_fast(
          objects, handle, flags, seq >>> 0, mimePtr, mimeLen, dp, dl, outAsyncKeyPtr));
    }
    const rc = getOutRc();
    if (rc === 0) {
      const seqOut = getHeapU32()[outAsyncKeyPtr >>> 2];
      if (hasPendingSendsIdx >= 0 && getHeapI32()[hasPendingSendsIdx] !== 0) {
        drainSends();
      }
      return seqOut;
    }
    if (hasPendingSendsIdx >= 0 && getHeapI32()[hasPendingSendsIdx] !== 0) {
      drainSends();
    }
    if (rc > 0) {
      fastView(rc, readU32Result);
    }
    return attachPendingBinOpFast(
      BIN_OP.NODE_PUT_CHUNK,
      readU32Result,
      undefined,
      undefined,
      signal,
    );
  };

  execBin.nextChunkFastSync = (handle, readFn, timeoutMs, signal) => {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    if (signal !== undefined && signal.aborted) {
      return Promise.reject(
        new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"),
      );
    }
    module._a11_wasm_node_next_chunk_fast(
      objects, handle, outAsyncKeyPtr);
    const rc = getOutRc();
    if (rc === -2) return undefined;
    if (rc === 0) {
      return fastView(0, readFn);
    }
    if (rc > 0) {
      fastView(rc, readFn);
    }
    return attachPendingBinOpFast(
      BIN_OP.NODE_NEXT_CHUNK,
      readFn,
      timeoutMs,
      undefined,
      signal,
    );
  };

  const hasStoreFast =
    typeof module._a11_wasm_store_put_many_fast === "function" &&
    typeof module._a11_wasm_store_next_fast === "function";

  execBin.storePutManyFastSync = (writeFn, readFn) => {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    if (hasStoreFast) {
      writeScratch(writeFn, (p, n) =>
        module._a11_wasm_store_put_many_fast(objects, p, n, outAsyncKeyPtr));
    } else {
      writeScratch(writeFn, (p, n) =>
        module._a11_wasm_native_bin_exec(
          objects, BIN_OP.STORE_PUT_MANY_BATCH, p, n, outAsyncKeyPtr));
    }
    const rc = getOutRc();
    if (rc === -2) return undefined;
    if (rc === 0) {
      const value = fastView(0, readFn);
      if (hasPendingSendsIdx >= 0 && getHeapI32()[hasPendingSendsIdx] !== 0) {
        drainSends();
      }
      return value;
    }
    if (hasPendingSendsIdx >= 0 && getHeapI32()[hasPendingSendsIdx] !== 0) {
      drainSends();
    }
    if (rc > 0) {
      fastView(rc, readFn);
    }
    return attachPendingBinOpFast(
      BIN_OP.STORE_PUT_MANY_BATCH, readFn, undefined, undefined, undefined);
  };

  execBin.storeNextFastSync = (writeFn, readFn, deadlineMs) => {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    if (hasStoreFast) {
      writeScratch(writeFn, (p, n) =>
        module._a11_wasm_store_next_fast(objects, p, n, outAsyncKeyPtr));
    } else {
      writeScratch(writeFn, (p, n) =>
        module._a11_wasm_native_bin_exec(
          objects, BIN_OP.STORE_NEXT_BATCH, p, n, outAsyncKeyPtr));
    }
    const rc = getOutRc();
    if (rc === -2) return undefined;
    if (rc === 0) {
      return fastView(0, readFn);
    }
    if (rc > 0) {
      fastView(rc, readFn);
    }
    return attachPendingBinOpFast(
      BIN_OP.STORE_NEXT_BATCH, readFn, undefined, deadlineMs, undefined);
  };

  execBin.execBinSync = (op, writeFn, readFn, options) => {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    const signal = options?.signal;
    if (signal !== undefined && signal.aborted) {
      return Promise.reject(
        new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"),
      );
    }
    writeScratch(writeFn, (p, n) =>
      module._a11_wasm_native_bin_exec(objects, op, p, n, outAsyncKeyPtr));
    const rc = getOutRc();
    if (rc === -2) return undefined;
    if (rc === 0) {
      const value = fastView(0, readFn);
      if (hasPendingSendsIdx >= 0 && getHeapI32()[hasPendingSendsIdx] !== 0) {
        drainSends();
      }
      return value;
    }
    if (hasPendingSendsIdx >= 0 && getHeapI32()[hasPendingSendsIdx] !== 0) {
      drainSends();
    }
    if (rc > 0) {
      fastView(rc, readFn);
    }
    return attachPendingBinOp(op, readFn, options);
  };

  execBin.putChunkFast = (handle, flags, seq, mime, data, options) => {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    const signal = options?.signal;
    if (signal !== undefined && signal.aborted) {
      return Promise.reject(
        new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"),
      );
    }
    const hasMeta = (flags & 4) !== 0;
    let mimePtr = 0;
    let mimeLen = 0;
    if (hasMeta && mime.length > 0) {
      const cachedLen = cachedMime(mime);
      if (cachedLen < 0) return null;
      mimePtr = ensureScratch();
      mimeLen = cachedLen;
    }
    if (data.byteLength === 0) {
      module._a11_wasm_node_put_chunk_fast(
        objects, handle, flags, seq >>> 0, mimePtr, mimeLen, 0, 0, outAsyncKeyPtr);
    } else {
      scratchInput(data, (dp, dl) =>
        module._a11_wasm_node_put_chunk_fast(
          objects, handle, flags, seq >>> 0, mimePtr, mimeLen, dp, dl, outAsyncKeyPtr));
    }
    const rc = getOutRc();
    if (rc === 0) {
      return Promise.resolve(getHeapU32()[outAsyncKeyPtr >>> 2]);
    }
    if (rc > 0) {
      try {
        fastView(rc, readU32Result);
      } catch (error) {
        return Promise.reject(error);
      }
    }
    return attachPendingBinOp(BIN_OP.NODE_PUT_CHUNK, readU32Result, options);
  };

  execBin.nextChunkFast = (handle, readFn, options) => {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    const signal = options?.signal;
    if (signal !== undefined && signal.aborted) {
      return Promise.reject(
        new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"),
      );
    }
    module._a11_wasm_node_next_chunk_fast(
      objects, handle, outAsyncKeyPtr);
    const rc = getOutRc();
    if (rc === 0) {
      try {
        return Promise.resolve(fastView(0, readFn));
      } catch (error) {
        return Promise.reject(error);
      }
    }
    if (rc > 0) {
      try {
        fastView(rc, readFn);
      } catch (error) {
        return Promise.reject(error);
      }
    }
    return attachPendingBinOp(BIN_OP.NODE_NEXT_CHUNK, readFn, options);
  };

  function runTask(startFn, options, flowMeta) {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    const signal = options?.signal;
    if (signal !== undefined && signal.aborted) {
      return Promise.reject(
        new A11WasmError(StatusCode.CANCELLED, "native operation cancelled"),
      );
    }
    const id = ++serial;
    return new Promise((resolve, reject) => {
      let handle = 0;
      let key = 0;
      let finished = false;
      let abortTimer = null;
      let retained = false;
      const cleanup = () => {
        if (retained) {
          retained = false;
          releaseLoop();
        }
        if (key) readyWaiters.delete(key);
        runningTasks.delete(id);
        if (flowMeta) pendingFlows.delete(id);
        if (signal !== undefined) signal.removeEventListener("abort", onAbort);
        if (abortTimer !== null) clearTimeout(abortTimer);
        if (handle) {
          const h = handle;
          handle = 0;
          if (!disposed) module._a11_wasm_task_free(h);
        }
      };
      const fail = error => {
        if (finished) return;
        finished = true;
        if (handle && !disposed) module._a11_wasm_task_cancel(handle);
        cleanup();
        reject(error);
      };
      const finish = () => {
        if (finished) return;
        finished = true;
        try {
          if (signal?.aborted) {
            throw new A11WasmError(
              StatusCode.CANCELLED,
              flowMeta ? "Flow run cancelled" : "native operation cancelled",
            );
          }
          const outputJson = textResult(module._a11_wasm_task_take(handle));
          resolve(JSON.parse(outputJson));
        } catch (error) {
          reject(error instanceof A11WasmError ? error : new A11WasmError(statusFromThrown(error)));
        } finally {
          cleanup();
        }
      };
      const onAbort = () => {
        if (finished) return;
        if (handle && !disposed) module._a11_wasm_task_cancel(handle);
        if (flowMeta) {
          abortTimer = setTimeout(() => {
            if (!finished) {
              fail(new A11WasmError(StatusCode.CANCELLED, "Flow run cancelled"));
            }
          }, 1000);
        }
      };
      if (flowMeta) {
        pendingFlows.set(id, { ...flowMeta, signal, fail });
      }
      try {
        handle = startFn(id);
        if (!handle) throw new Error("WASM task allocation failed");
        key = module._a11_wasm_task_key(handle);
        if (!key) throw new Error("WASM task has no notification key");
        runningTasks.set(id, { handle, fail });
        readyWaiters.set(key, finish);
        retained = true;
        retainLoop();
        if (signal !== undefined) {
          signal.addEventListener("abort", onAbort, { once: true });
        }
        module._a11_wasm_task_launch(handle);
      } catch (error) {
        if (!finished) {
          finished = true;
          cleanup();
          reject(error instanceof A11WasmError ? error : new A11WasmError(statusFromThrown(error)));
        }
      }
    });
  }

  function command(request, options) {
    let commandJson;
    try {
      commandJson = JSON.stringify(request);
    } catch (error) {
      return Promise.reject(new A11WasmError(statusFromThrown(error)));
    }
    return runTask(
      () => scratchString(commandJson, (p, n) =>
        module._a11_wasm_native_command_start(objects, p, n)),
      options,
      null,
    );
  }

  function runFlowBin(request, { signal, onOutput, factories } = {}) {
    if (disposed) {
      return Promise.reject(new Error("native WASM runtime is disposed"));
    }
    const hasCustomHostActions = [...hostActions.keys()].some(
      name => name !== "make_http_request" && name !== "web-fetch",
    );
    if (hasCustomHostActions || request.retainNodes) {
      return null;
    }
    const source = request.source;
    const flowName = request.flow;
    if (typeof source !== "string" || typeof flowName !== "string" ||
        source.includes("make_http_request") || source.includes("web-fetch")) {
      return null;
    }
    const streamId = typeof onOutput === "function"
      ? (++flowStreamSerial >>> 0 || ++flowStreamSerial)
      : 0;
    let callbackError = null;
    const timeoutMs = request.timeoutMs ?? DEFAULT_HOST_ACTION_TIMEOUT_MS;
    const maxChunks = request.maxOutputChunks ?? 4096;
    const maxBytes = request.maxOutputBytes ?? (8 * 1024 * 1024);
    const inputs = request.inputs ?? {};
    const portEntries = Object.entries(inputs);
    if (streamId !== 0) {
      pendingFlowOutputs.set(streamId, {
        onOutput,
        factories,
        onError(error) {
          if (callbackError === null) callbackError = error;
        },
      });
    }
    const readResult = (heap, addr, len, nodeBuf) => {
      const r = new BinReader(heap, addr, len, nodeBuf);
      const portCount = r.readU32();
      const out = Object.create(null);
      for (let i = 0; i < portCount; i++) {
        const port = r.readString();
        const count = r.readU32();
        const chunks = new Array(count);
        for (let j = 0; j < count; j++) {
          chunks[j] = readChunk(r, factories);
        }
        out[port] = chunks;
      }
      return out;
    };
    const promise = execBin(
      BIN_OP.FLOW_RUN,
      w => {
        w.writeString(source);
        w.writeString(flowName);
        w.writeF64(timeoutMs);
        w.writeU32(maxChunks >>> 0);
        w.writeU32(maxBytes >>> 0);
        w.writeU32(streamId);
        w.writeU32(portEntries.length >>> 0);
        for (let i = 0; i < portEntries.length; i++) {
          const [portName, chunks] = portEntries[i];
          w.writeString(portName);
          w.writeU32(chunks.length >>> 0);
          for (let j = 0; j < chunks.length; j++) {
            writeChunk(w, chunks[j]);
          }
        }
      },
      readResult,
      { signal, timeoutMs },
    );
    return promise.then(
      value => {
        if (streamId !== 0) {
          drainFlowOutputs();
          pendingFlowOutputs.delete(streamId);
        }
        if (callbackError !== null) throw callbackError;
        return value;
      },
      error => {
        if (streamId !== 0) pendingFlowOutputs.delete(streamId);
        throw callbackError ?? error;
      },
    );
  }

  function runFlow(request, { signal, onOutput } = {}) {
    return runTask(
      id => jsonInput(
        {
          ...request,
          host,
          hostFlowId: String(id),
          ...(onOutput ? { streamOutputs: true, streamId: String(id) } : {}),
          hostActions: [...hostActions.values()].flatMap(value =>
            value.schema ? [value.schema] : []),
        },
        (p, n) => module._a11_wasm_native_flow_start(objects, p, n),
      ),
      { signal },
      {
        onOutput,
        deadlineAt: Date.now() + (request.timeoutMs ?? DEFAULT_HOST_ACTION_TIMEOUT_MS),
      },
    );
  }

  function terminate(error) {
    if (disposed) return Promise.resolve();
    disposed = true;
    if (futexSeqIdx >= 0) {
      try {
        module._a11_wasm_enable_futex_drain(0);
        const i32 = getHeapI32();
        Atomics.add(i32, futexSeqIdx, 1);
        Atomics.notify(i32, futexSeqIdx, 1);
      } catch {}
    }
    if (keepalive !== null) {
      clearInterval(keepalive);
      keepalive = null;
    }
    if (sweepTimer !== null) {
      clearInterval(sweepTimer);
      sweepTimer = null;
    }
    timedActions.clear();
    activeAsync = 0;
    loopRefd = false;
    timedCount = 0;
    for (const [, task] of runningTasks) {
      task.fail(error);
    }
    runningTasks.clear();
    readyWaiters.clear();
    pendingFlows.clear();
    pendingFlowOutputs.clear();
    for (const [key, item] of pendingBinOps) {
      pendingBinOps.delete(key);
      if (item.timer !== undefined) clearTimeout(item.timer);
      item.signal?.removeEventListener("abort", item.abort);
      item.reject(error);
    }
    try {
      module.PThread?.terminateAllThreads?.();
    } catch {}
    return Promise.resolve();
  }

  return {
    direct: true,
    command,
    execBin,
    emitChannelMessage,
    runFlow,
    runFlowBin,
    terminate,
  };
}
