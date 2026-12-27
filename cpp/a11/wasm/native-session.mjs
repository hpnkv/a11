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

export function createNativeSession(command, action, attachStream,
    id = globalThis.crypto?.randomUUID?.(), options = {},
    existingAction) {
  if (typeof id !== 'string' || !id) {
    throw new TypeError('session id is required');
  }
  return Object.freeze({
    id,
    ready: () => {
      const req = {
        operation: 'session_create',
        id,
        options,
        withRecv: options.withRecv ?? false,
        withCallbacks: options.withCallbacks ?? false,
      };
      if (options.withMessageCallback !== undefined) {
        req.withMessageCallback = options.withMessageCallback;
      }
      if (options.withDoneCallback !== undefined) {
        req.withDoneCallback = options.withDoneCallback;
      }
      if (options.headers !== undefined) req.headers = options.headers;
      return command(req);
    },
    state: opts => command({operation: 'session_state', id}, opts),
    setDeadline: deadlineMs => command({operation: 'session_set_deadline',
      id, deadlineMs}),
    receiveWithStreamId: (opts) => {
      const req = {operation: 'session_receive', id};
      if (opts?.timeoutMs !== undefined) req.timeoutMs = opts.timeoutMs;
      return command(req, opts);
    },
    done: (opts) => {
      const req = {operation: 'session_done', id};
      if (opts?.timeoutMs !== undefined) req.timeoutMs = opts.timeoutMs;
      return command(req, opts);
    },
    halfClose: opts => command({operation: 'session_half_close', id}, opts),
    cancelActions: opts => command({operation: 'session_cancel_actions', id}, opts),
    cancelAction: (actionId, opts) => command({
      operation: 'session_cancel_action', id, actionId}, opts),
    expectRetiredActionStatus: (actionId, opts) => command({
      operation: 'session_expect_retired_action_status', id, actionId}, opts),
    actions: async () => (await command({operation: 'session_actions', id}))
      .map(found => ({id: found.id,
        action: existingAction(found.name, found.id)})),
    existingAction: async actionId => {
      const found = await command({operation: 'session_action', id, actionId});
      return existingAction(found.name, found.id);
    },
    awaitAllActions: (opts) => {
      const req = {operation: 'session_await_actions', id};
      if (opts?.timeoutMs !== undefined) req.timeoutMs = opts.timeoutMs;
      return command(req, opts);
    },
    abort: (status, opts) => {
      const req = {operation: 'session_abort', id};
      if (status !== undefined) req.status = status;
      return command(req, opts);
    },
    send: (message, opts) => {
      const req = {operation: 'session_send', id, message};
      if (opts?.streamId !== undefined) req.streamId = opts.streamId;
      return command(req, opts);
    },
    dispatchWireMessage: (message, opts) => {
      const req = {operation: 'session_dispatch_wire_message', id, message};
      if (opts?.streamId !== undefined) req.streamId = opts.streamId;
      return command(req, opts);
    },
    addStream: (stream, mode = 'start') => attachStream(id, stream, mode),
    action: (name, actionId, streamId, settings, schema) =>
      action(name, actionId, id, streamId, settings, schema),
  });
}
