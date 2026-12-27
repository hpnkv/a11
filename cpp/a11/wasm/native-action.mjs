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

export function createNativeAction(command, node, name,
    id = globalThis.crypto?.randomUUID?.(), sessionId, streamId, onCancel,
    existing = false, initialSettings, initialSchema, execBin = null) {
  if (typeof name !== 'string' || !name) {
    throw new TypeError('action name is required');
  }
  if (typeof id !== 'string' || !id) {
    throw new TypeError('action id is required');
  }
  const portNode = async (port, direction, bindStream) => {
    if (execBin && !(direction === 'either' && bindStream !== undefined)) {
      const dirCode = direction === 'input' ? 0 : direction === 'output' ? 1 : 2;
      const bindCode = bindStream === undefined || bindStream === null
        ? 0 : bindStream ? 2 : 1;
      const result = await execBin(
        BIN_OP.ACTION_PORT,
        w => {
          w.writeString(id);
          w.writeString(port);
          w.writeU8(dirCode);
          w.writeU8(bindCode);
        },
        (heap, addr, len, nodeBuf) => {
          const r = new BinReader(heap, addr, len, nodeBuf);
          return {
            id: r.readString(),
            ownerActionId: r.readString(),
            handle: r.readU32(),
          };
        },
      );
      if (result !== null) return node(result.id, result.ownerActionId, result.handle);
    }
    const req = {operation: 'action_port', id, name: port, direction};
    if (bindStream !== undefined) req.bindStream = bindStream;
    const result = await command(req);
    return node(result.id, result.ownerActionId);
  };
  return Object.freeze({
    id, name,
    ready: () => {
      if (existing) return Promise.resolve({id});
      if (execBin && initialSettings === undefined) {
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
        const res = execBin(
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
      const req = {operation: 'action_create', id, name};
      if (sessionId !== undefined) req.sessionId = sessionId;
      if (streamId !== undefined) req.streamId = streamId;
      if (initialSettings !== undefined) req.settings = initialSettings;
      if (initialSchema !== undefined) req.schema = initialSchema;
      return command(req);
    },
    input: (port, bindStream) => portNode(port, 'input', bindStream),
    output: (port, bindStream) => portNode(port, 'output', bindStream),
    port: port => portNode(port, 'either'),
    containsPort: portName => command({operation: 'action_contains_port', id,
      name: portName}),
    inputWasSupplied: portName => command({operation: 'action_input_was_supplied',
      id, name: portName}),
    logNode: async () => {
      const result = await command({operation: 'action_log_node', id});
      return node(result.id, result.ownerActionId);
    },
    log: chunk => command({operation: 'action_log', id, chunk}),
    sessionId: () => command({operation: 'action_session_id', id}),
    streamSourcesNode: async requestPayload => {
      const result = await command({operation: 'action_stream_sources_node',
        id, requestPayload});
      return node(result.id, result.ownerActionId);
    },
    exposeStreamSources: (port, purpose) => command({operation:
      'action_expose_stream_sources', id, port, purpose}),
    registerStream: (purpose, source, producerId, parentProducerId) =>
      command({operation: 'action_register_stream', id, purpose, source,
        producerId, parentProducerId}),
    async node(nodeId) {
      const result = await command({operation: 'action_node', id, nodeId});
      return node(result.id, result.ownerActionId);
    },
    async resolveNode(reference) {
      const result = await command({operation: 'action_resolve_node',
        id, reference});
      return node(result.id, result.ownerActionId);
    },
    run: options => {
      if (execBin) {
        const res = execBin(BIN_OP.ACTION_RUN, w => w.writeString(id), () => ({}), options);
        if (res !== null) return res;
      }
      return command({operation: 'action_run', id}, options);
    },
    call: options => {
      if (execBin) {
        const res = execBin(BIN_OP.ACTION_CALL, w => w.writeString(id), () => ({}), options);
        if (res !== null) return res;
      }
      return command({operation: 'action_call', id}, options);
    },
    state: options => command({operation: 'action_state', id}, options),
    headers: options => command({operation: 'action_headers', id}, options),
    schema: () => command({operation: 'action_schema', id}),
    settings: () => command({operation: 'action_settings', id}),
    setSettings: settings => command({
      operation: 'action_set_settings', id, settings}),
    makeNested: async (childName, options = {}) => {
      const req = {
        operation: 'action_make_nested',
        id,
        name: childName,
        propagateIo: options.propagateIo ?? true,
        forwardHeaders: options.forwardHeaders ?? true,
      };
      if (options.id !== undefined) req.childId = options.id;
      if (options.schema !== undefined) req.schema = options.schema;
      const child = await command(req);
      return createNativeAction(command, node, child.name, child.id,
        sessionId, streamId, onCancel, true, undefined, undefined, execBin);
    },
    getHeader: headerName => command({operation: 'action_get_header', id,
      name: headerName}),
    hasHeader: headerName => command({operation: 'action_has_header', id,
      name: headerName}),
    setHeader: (headerName, value, options) => command({operation:
      'action_set_header', id, name: headerName, value}, options),
    removeHeader: (headerName, options) => command({operation:
      'action_remove_header', id, name: headerName}, options),
    wait: (options) => {
      if (execBin) {
        const hasTimeout = options?.timeoutMs !== undefined;
        const res = execBin(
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
          (heap, addr, len, nodeBuf) => ({
            status: readPackedStatus(new BinReader(heap, addr, len, nodeBuf)),
          }),
          options,
        );
        if (res !== null) return res;
      }
      const req = {operation: 'action_wait', id};
      if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
      return command(req, options);
    },
    waitForDispatch: (options) => {
      if (execBin) {
        const hasTimeout = options?.timeoutMs !== undefined;
        const res = execBin(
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
          (heap, addr, len, nodeBuf) => readPackedStatus(
            new BinReader(heap, addr, len, nodeBuf)),
          options,
        );
        if (res !== null) return res;
      }
      const req = {operation: 'action_wait_dispatch', id};
      if (options?.timeoutMs !== undefined) req.timeoutMs = options.timeoutMs;
      return command(req, options);
    },
    cancel: options => {
      onCancel?.(id);
      return command({operation: 'action_cancel', id}, options);
    },
    release: () => {
      if (execBin) {
        const res = execBin(BIN_OP.ACTION_RELEASE, w => w.writeString(id), () => ({}));
        if (res !== null) return res;
      }
      return command({operation: 'action_release', id});
    },
  });
}
