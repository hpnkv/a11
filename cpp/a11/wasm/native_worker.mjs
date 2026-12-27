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

import { createBridge } from "./bridge.mjs";
import {statusFromThrown} from './status.mjs';

let send;
let listen;
if (typeof process !== "undefined" && process.versions?.node) {
  const { parentPort } = await import("node:worker_threads");
  send = message => parentPort.postMessage(message);
  listen = callback => parentPort.on("message", callback);
} else {
  send = message => postMessage(message);
  listen = callback => addEventListener("message", event => callback(event.data));
}

async function initialize({ moduleUrl, wasmUrl, host }) {
try {
  const createModule = (await import(moduleUrl)).default;
  const module = await createModule({ locateFile: name =>
    name.endsWith(".wasm") ? wasmUrl : name });
  const { scratchString, jsonInput, textResult } = createBridge(module);
  module.__a11WasmCompletion = globalThis.__a11WasmCompletion = pointer =>
    module._a11_wasm_completion_notify(pointer);
  const running = new Map();
  const readyWaiters = new Map();
  module.__a11WasmTaskReady = globalThis.__a11WasmTaskReady = id => {
    const finish = readyWaiters.get(id);
    if (finish !== undefined) finish();
  };
  const hostCalls = new Map();
  const wireCalls = new Map();
  const binaryCalls = new Map();
  let hostCallId = 0;
  module.__a11WasmInvokeAction = globalThis.__a11WasmInvokeAction = (actionId, name, flowId) =>
    new Promise(resolve => {
      const id = ++hostCallId;
      hostCalls.set(id, resolve);
      send({invokeAction: {id, actionId, name, flowId}});
    });
  module.__a11WasmInvokeActionAsync = (pendingPtr, actionId, name, flowId) => {
    const complete = status => {
      const code = Number.isInteger(status?.code) ? status.code : 13;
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
    };
    Promise.resolve().then(() => module.__a11WasmInvokeAction(actionId, name, flowId))
      .then(complete, err => complete({ code: 13, message: String(err?.message ?? err), details: [] }));
  };
  module.__a11WasmInvokeSession = globalThis.__a11WasmInvokeSession = (sessionId, eventJson) =>
    new Promise(resolve => {
      const id = ++hostCallId;
      hostCalls.set(id, resolve);
      send({invokeSession: {id, sessionId, event: JSON.parse(eventJson)}});
    });
  module.__a11WasmFlowOutput = globalThis.__a11WasmFlowOutput = (id, port, chunk) =>
    send({flowOutput: {id, port, chunk}});
  module.__a11WasmActionCancelled = globalThis.__a11WasmActionCancelled = id =>
    send({actionCancelled: id});
  module.__a11WasmChannelDone = globalThis.__a11WasmChannelDone = (streamId, statusJson) =>
    send({channelDone: {streamId, status: JSON.parse(statusJson)}});
  module.__a11WasmWireEvent = globalThis.__a11WasmWireEvent = (streamId, kind, payload) =>
    new Promise(resolve => {
      const id = ++hostCallId;
      wireCalls.set(id, resolve);
      send({wireEvent: {id, streamId, kind, payload}});
    });
  module.__a11WasmBinaryEvent = globalThis.__a11WasmBinaryEvent = (streamId, kind, payload) =>
    new Promise(resolve => {
      const id = ++hostCallId;
      binaryCalls.set(id, resolve);
      send({binaryEvent: {id, streamId, kind, payload}});
    });
  const objects = await module._a11_wasm_native_objects_new();
  if (!objects) throw new Error("native object state allocation failed");
  listen(message => {
    if (message.binaryResult !== undefined) {
      const res = message.binaryResult;
      const resolve = binaryCalls.get(res.id);
      if (resolve !== undefined) {
        binaryCalls.delete(res.id);
        resolve(res.answer);
      }
      return;
    }
    if (message.callbackResult !== undefined) {
      const res = message.callbackResult;
      const resolve = hostCalls.get(res.id);
      if (resolve !== undefined) {
        hostCalls.delete(res.id);
        resolve(res.status);
      }
      return;
    }
    if (message.wireResult !== undefined) {
      const res = message.wireResult;
      const resolve = wireCalls.get(res.id);
      if (resolve !== undefined) {
        wireCalls.delete(res.id);
        resolve(res.status);
      }
      return;
    }
    const id = message.id;
    if (message.cancel) {
      const handle = running.get(id);
      if (handle) module._a11_wasm_task_cancel(handle);
      return;
    }
    let handle = 0;
    let key = 0;
    let finished = false;
    const cleanup = () => {
      if (key) readyWaiters.delete(key);
      running.delete(id);
      if (handle) {
        const h = handle;
        handle = 0;
        module._a11_wasm_task_free(h);
      }
    };
    const finish = () => {
      if (finished) return;
      finished = true;
      try {
        const outputJson = textResult(module._a11_wasm_task_take(handle));
        send({ id, outputJson });
      } catch (error) {
        send({ id, error: statusFromThrown(error) });
      } finally {
        cleanup();
      }
    };
    try {
      const commandJson = message.commandJson;
      if (commandJson !== undefined) {
        handle = scratchString(commandJson, (pointer, size) =>
          module._a11_wasm_native_command_start(objects, pointer, size));
      } else if (message.command !== undefined) {
        handle = jsonInput(message.command, (pointer, size) =>
          module._a11_wasm_native_command_start(objects, pointer, size));
      } else {
        handle = jsonInput({ ...message.request, host }, (pointer, size) =>
          module._a11_wasm_native_flow_start(objects, pointer, size));
      }
      if (!handle) throw new Error("WASM task allocation failed");
      key = module._a11_wasm_task_key(handle);
      if (!key) throw new Error("WASM task has no notification key");
      running.set(id, handle);
      readyWaiters.set(key, finish);
      module._a11_wasm_task_launch(handle);
    } catch (error) {
      if (!finished) {
        finished = true;
        send({ id, error: statusFromThrown(error) });
        cleanup();
      }
    }
  });
  send({ ready: true });
} catch (error) {
  send({ ready: false, error: String(error?.stack ?? error) });
}
}

listen(message => {
  if (message?.init) void initialize(message.init);
});
