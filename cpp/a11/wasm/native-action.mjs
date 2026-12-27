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

import {BIN_OP, BinReader, readPackedStatus} from './bin_codec.mjs';

const emptyObj = () => ({});

function readWaitStatus(heap, addr, len, nodeBuf) {
  return {status: readPackedStatus(new BinReader(heap, addr, len, nodeBuf))};
}

function readDispatchStatus(heap, addr, len, nodeBuf) {
  return readPackedStatus(new BinReader(heap, addr, len, nodeBuf));
}

// Prototype-backed handle avoids 25 per-action closure allocations.
class NativeActionHandle {
  constructor(command, node, name, id, sessionId, streamId, onCancel,
      existing, initialSettings, initialSchema, execBin) {
    this._command = command;
    this._node = node;
    this.name = name;
    this.id = id;
    this._sessionId = sessionId;
    this._streamId = streamId;
    this._onCancel = onCancel;
    this._existing = existing;
    this._initialSettings = initialSettings;
    this._initialSchema = initialSchema;
    this._execBin = execBin;
  }

  _portNode(port, direction, bindStream) {
    const id = this.id;
    const node = this._node;
    if (this._execBin && !(direction === 'either' && bindStream !== undefined)) {
      const dirCode = direction === 'input' ? 0 : direction === 'output' ? 1 : 2;
      const bindCode = bindStream === undefined || bindStream === null
        ? 0 : bindStream ? 2 : 1;
      const pending = this._execBin(
        BIN_OP.ACTION_PORT,
        w => {
          w.writeString(id);
          w.writeString(port);
          w.writeU8(dirCode);
          w.writeU8(bindCode);
        },
        (heap, addr, len, nodeBuf) => {
          const r = new BinReader(heap, addr, len, nodeBuf);
          return node(r.readString(), r.readString(), r.readU32());
        },
      );
      if (pending !== null) return pending;
    }
    const req = {operation: 'action_port', id, name: port, direction};
    if (bindStream !== undefined) req.bindStream = bindStream;
    return this._command(req).then(result => node(result.id, result.ownerActionId));
  }

  ready() {
    const id = this.id;
    if (this._existing) return Promise.resolve({id});
    const initialSchema = this._initialSchema;
    if (this._execBin && this._initialSettings === undefined) {
      let schemaMode = 0;
      if (initialSchema !== undefined) {
        schemaMode = 1;
        const ins = initialSchema.inputs ?? [];
        const outs = initialSchema.outputs ?? [];
        const hdrs = initialSchema.headers ?? [];
        for (let i = 0; i < ins.length; i++) {
          const p = ins[i];
          if ((p.autofills !== undefined && p.autofills.length > 0) ||
              (p.json_schema !== undefined && p.json_schema !== null)) {
            schemaMode = 2;
            break;
          }
        }
        if (schemaMode === 1) {
          for (let i = 0; i < outs.length; i++) {
            const p = outs[i];
            if (p.json_schema !== undefined && p.json_schema !== null) {
              schemaMode = 2;
              break;
            }
          }
        }
        if (schemaMode === 1) {
          for (let i = 0; i < hdrs.length; i++) {
            if (hdrs[i].default_base64 !== undefined) {
              schemaMode = 2;
              break;
            }
          }
        }
      }
      const name = this.name;
      const sessionId = this._sessionId;
      const streamId = this._streamId;
      const res = this._execBin(
        BIN_OP.ACTION_CREATE,
        w => {
          w.writeString(id);
          w.writeString(name);
          w.writeString(sessionId ?? '');
          w.writeString(streamId ?? '');
          w.writeU8(schemaMode);
          if (schemaMode === 1) {
            w.writeString(initialSchema.name ?? '');
            w.writeString(initialSchema.description ?? '');
            const ins = initialSchema.inputs ?? [];
            w.writeU32(ins.length);
            for (let i = 0; i < ins.length; i++) {
              const p = ins[i];
              w.writeString(p.name ?? '');
              w.writeString(p.type ?? '');
              w.writeString(p.description ?? '');
              w.writeU8((p.required ? 1 : 0) | (p.unary ? 2 : 0));
            }
            const outs = initialSchema.outputs ?? [];
            w.writeU32(outs.length);
            for (let i = 0; i < outs.length; i++) {
              const p = outs[i];
              w.writeString(p.name ?? '');
              w.writeString(p.type ?? '');
              w.writeString(p.description ?? '');
              w.writeU8((p.required ? 1 : 0) | (p.unary ? 2 : 0));
            }
            const hdrs = initialSchema.headers ?? [];
            w.writeU32(hdrs.length);
            for (let i = 0; i < hdrs.length; i++) {
              const h = hdrs[i];
              w.writeString(h.name ?? '');
              w.writeString(h.description ?? '');
            }
            const mapEntries = initialSchema.output_to_json_field
              ? Object.entries(initialSchema.output_to_json_field)
              : [];
            w.writeU32(mapEntries.length);
            for (let i = 0; i < mapEntries.length; i++) {
              w.writeString(mapEntries[i][0]);
              w.writeString(mapEntries[i][1]);
            }
          }
        },
        () => ({id}),
      );
      if (res !== null) return res;
    }
    const req = {operation: 'action_create', id, name: this.name};
    if (this._sessionId !== undefined) req.sessionId = this._sessionId;
    if (this._streamId !== undefined) req.streamId = this._streamId;
    if (this._initialSettings !== undefined) req.settings = this._initialSettings;
    if (initialSchema !== undefined) req.schema = initialSchema;
    return this._command(req);
  }

  input(port, bindStream) {
    return this._portNode(port, 'input', bindStream);
  }

  output(port, bindStream) {
    return this._portNode(port, 'output', bindStream);
  }

  port(port) {
    return this._portNode(port, 'either');
  }

  containsPort(portName) {
    return this._command({
      operation: 'action_contains_port', id: this.id, name: portName,
    });
  }

  inputWasSupplied(portName) {
    return this._command({
      operation: 'action_input_was_supplied', id: this.id, name: portName,
    });
  }

  async logNode() {
    const result = await this._command({operation: 'action_log_node', id: this.id});
    return this._node(result.id, result.ownerActionId);
  }

  log(chunk) {
    return this._command({operation: 'action_log', id: this.id, chunk});
  }

  sessionId() {
    return this._command({operation: 'action_session_id', id: this.id});
  }

  async streamSourcesNode(requestPayload) {
    const result = await this._command({
      operation: 'action_stream_sources_node', id: this.id, requestPayload,
    });
    return this._node(result.id, result.ownerActionId);
  }

  exposeStreamSources(port, purpose) {
    return this._command({
      operation: 'action_expose_stream_sources', id: this.id, port, purpose,
    });
  }

  registerStream(purpose, source, producerId, parentProducerId) {
    return this._command({
      operation: 'action_register_stream', id: this.id, purpose, source,
      producerId, parentProducerId,
    });
  }

  async node(nodeId) {
    const result = await this._command({
      operation: 'action_node', id: this.id, nodeId,
    });
    return this._node(result.id, result.ownerActionId);
  }

  async resolveNode(reference) {
    const result = await this._command({
      operation: 'action_resolve_node', id: this.id, reference,
    });
    return this._node(result.id, result.ownerActionId);
  }

  run(options) {
    if (this._execBin) {
      const id = this.id;
      const res = this._execBin(
        BIN_OP.ACTION_RUN, w => w.writeString(id), emptyObj, options);
      if (res !== null) return res;
    }
    return this._command({operation: 'action_run', id: this.id}, options);
  }

  call(options) {
    if (this._execBin) {
      const id = this.id;
      const res = this._execBin(
        BIN_OP.ACTION_CALL, w => w.writeString(id), emptyObj, options);
      if (res !== null) return res;
    }
    return this._command({operation: 'action_call', id: this.id}, options);
  }

  state(options) {
    return this._command({operation: 'action_state', id: this.id}, options);
  }

  headers(options) {
    return this._command({operation: 'action_headers', id: this.id}, options);
  }

  schema() {
    return this._command({operation: 'action_schema', id: this.id});
  }

  settings() {
    return this._command({operation: 'action_settings', id: this.id});
  }

  setSettings(settings) {
    return this._command({
      operation: 'action_set_settings', id: this.id, settings,
    });
  }

  async makeNested(childName, options = {}) {
    const req = {
      operation: 'action_make_nested',
      id: this.id,
      name: childName,
      propagateIo: options.propagateIo ?? true,
      forwardHeaders: options.forwardHeaders ?? true,
    };
    if (options.id !== undefined) req.childId = options.id;
    if (options.schema !== undefined) req.schema = options.schema;
    const child = await this._command(req);
    return createNativeAction(this._command, this._node, child.name, child.id,
      this._sessionId, this._streamId, this._onCancel, true, undefined,
      undefined, this._execBin);
  }

  getHeader(headerName) {
    return this._command({
      operation: 'action_get_header', id: this.id, name: headerName,
    });
  }

  hasHeader(headerName) {
    return this._command({
      operation: 'action_has_header', id: this.id, name: headerName,
    });
  }

  setHeader(headerName, value, options) {
    return this._command({
      operation: 'action_set_header', id: this.id, name: headerName, value,
    }, options);
  }

  removeHeader(headerName, options) {
    return this._command({
      operation: 'action_remove_header', id: this.id, name: headerName,
    }, options);
  }

  wait(options) {
    if (this._execBin) {
      const id = this.id;
      const hasTimeout = options?.timeoutMs !== undefined;
      const res = this._execBin(
        BIN_OP.ACTION_WAIT,
        w => {
          w.writeString(id);
          if (hasTimeout) {
            w.writeU8(1);
            w.writeF64(options.timeoutMs);
          } else {
            w.writeU8(0);
          }
        },
        readWaitStatus,
        options,
      );
      if (res !== null) return res;
    }
    const req = {operation: 'action_wait', id: this.id};
    if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
    return this._command(req, options);
  }

  waitForDispatch(options) {
    if (this._execBin) {
      const id = this.id;
      const hasTimeout = options?.timeoutMs !== undefined;
      const res = this._execBin(
        BIN_OP.ACTION_WAIT_DISPATCH,
        w => {
          w.writeString(id);
          if (hasTimeout) {
            w.writeU8(1);
            w.writeF64(options.timeoutMs);
          } else {
            w.writeU8(0);
          }
        },
        readDispatchStatus,
        options,
      );
      if (res !== null) return res;
    }
    const req = {operation: 'action_wait_dispatch', id: this.id};
    if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
    return this._command(req, options);
  }

  cancel(options) {
    this._onCancel?.(this.id);
    return this._command({operation: 'action_cancel', id: this.id}, options);
  }

  release() {
    if (this._execBin) {
      const id = this.id;
      const res = this._execBin(
        BIN_OP.ACTION_RELEASE, w => w.writeString(id), emptyObj);
      if (res !== null) return res;
    }
    return this._command({operation: 'action_release', id: this.id});
  }
}

export function createNativeAction(command, node, name,
    id = globalThis.crypto?.randomUUID?.(), sessionId, streamId, onCancel,
    existing = false, initialSettings, initialSchema, execBin = null) {
  if (typeof name !== 'string' || !name) {
    throw new TypeError('action name is required');
  }
  if (typeof id !== 'string' || !id) {
    throw new TypeError('action id is required');
  }
  return new NativeActionHandle(command, node, name, id, sessionId, streamId,
    onCancel, existing, initialSettings, initialSchema, execBin);
}
