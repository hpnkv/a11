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

import { base64Decode, base64Encode, type ByteMap } from '../bytes.js';
import type {
  ActionMessage,
  Chunk,
  ChunkMetadata,
  NodeFragment,
  NodeRef,
  Port,
  StorageIdentity,
  WireMessage,
} from '../data.js';
import {
  invalidArgumentError,
  isOk,
  outOfRangeError,
  type StatusOr,
} from '../status.js';

const UINT32_MAX = 0xffff_ffff;
const UINT32_RANGE = 0x1_0000_0000;
const HAS_NODE_BUFFER =
  typeof Buffer === 'function' && typeof Buffer.from === 'function';

function trustedBase64Decode(value: string): StatusOr<Uint8Array> {
  if (value.length === 0) return new Uint8Array(0);
  if (HAS_NODE_BUFFER && value.length >= 128) {
    const buf = Buffer.from(value, 'base64');
    if (buf.byteOffset === 0 && buf.buffer.byteLength === buf.byteLength) {
      return new Uint8Array(buf.buffer);
    }
    return new Uint8Array(buf);
  }
  return base64Decode(value);
}

// 0 = disallowed, 1 = boundary ([a-zA-Z0-9_]), 2 = middle-only ([-#]).
const NAME_CHAR_TABLE = new Uint8Array(128);
for (let c = 48; c <= 57; c += 1) NAME_CHAR_TABLE[c] = 1; // 0-9
for (let c = 65; c <= 90; c += 1) NAME_CHAR_TABLE[c] = 1; // A-Z
for (let c = 97; c <= 122; c += 1) NAME_CHAR_TABLE[c] = 1; // a-z
NAME_CHAR_TABLE[95] = 1; // _
NAME_CHAR_TABLE[45] = 2; // -
NAME_CHAR_TABLE[35] = 2; // #

/** Fast ASCII check matching C++ `a11::data::ValidateName`. */
export function isValidAsciiName(name: string): boolean {
  const len = name.length;
  if (len === 0 || len > 255) return false;
  const first = name.charCodeAt(0);
  const last = name.charCodeAt(len - 1);
  if (first > 127 || last > 127) return false;
  if (NAME_CHAR_TABLE[first] !== 1 || NAME_CHAR_TABLE[last] !== 1) return false;
  for (let i = 1; i < len - 1; i += 1) {
    const ch = name.charCodeAt(i);
    if (ch > 127 || NAME_CHAR_TABLE[ch] === 0) return false;
  }
  return true;
}

export interface DataPrototypes {
  ChunkMetadataProto: object;
  ChunkProto: object;
  NodeRefProto: object;
  NodeFragmentProto: object;
  PortProto: object;
  ActionMessageProto: object;
  WireMessageProto: object;
  ChunkMetadataCtor: new (...args: never[]) => ChunkMetadata;
  ChunkCtor: new (...args: never[]) => Chunk;
  NodeRefCtor: new (...args: never[]) => NodeRef;
  NodeFragmentCtor: new (...args: never[]) => NodeFragment;
  PortCtor: new (...args: never[]) => Port;
  ActionMessageCtor: new (...args: never[]) => ActionMessage;
  WireMessageCtor: new (...args: never[]) => WireMessage;
  storageIdentityFromValue: (value: unknown) => StatusOr<StorageIdentity>;
}

let protos!: DataPrototypes;

export function registerDataPrototypes(registered: DataPrototypes): void {
  protos = registered;
}

export function makeOwnedChunkMetadata(
  mimetype: string,
  timestamp: Date | null,
  attributes: ByteMap | null,
): ChunkMetadata {
  const value = Object.create(protos.ChunkMetadataProto) as ChunkMetadata;
  value.mimetype = mimetype;
  value.timestamp = timestamp;
  value._attributes = attributes !== null && attributes.size > 0 ? attributes : null;
  return value;
}

export function makeOwnedChunk(
  metadata: ChunkMetadata | null,
  ref: string,
  data: Uint8Array,
): Chunk {
  const value = Object.create(protos.ChunkProto) as Chunk;
  value.metadata = metadata;
  value.ref = ref;
  value.data = data;
  return value;
}

export function makeOwnedNodeRef(
  id: string,
  offset: number,
  length: number | null,
  storage: StorageIdentity | null,
): NodeRef {
  const value = Object.create(protos.NodeRefProto) as NodeRef;
  value.id = id;
  value.offset = offset;
  value.length = length;
  value.storage = storage;
  return value;
}

export function makeOwnedNodeFragment(
  id: string,
  data: Chunk | NodeRef,
  seq: number | null,
  continued: boolean,
): NodeFragment {
  const value = Object.create(protos.NodeFragmentProto) as NodeFragment;
  value.id = id;
  value.data = data;
  value.seq = seq;
  value.continued = continued;
  return value;
}

export function makeOwnedPort(name: string, id: string): Port {
  const value = Object.create(protos.PortProto) as Port;
  value.name = name;
  value.id = id;
  return value;
}

export function makeOwnedActionMessage(
  id: string,
  name: string,
  inputs: Port[],
  outputs: Port[],
  headers: ByteMap,
): ActionMessage {
  const value = Object.create(protos.ActionMessageProto) as ActionMessage;
  value.id = id;
  value.name = name;
  value.inputs = inputs;
  value.outputs = outputs;
  value.headers = headers;
  return value;
}

export function makeOwnedWireMessage(
  nodeFragments: NodeFragment[],
  actions: ActionMessage[],
  headers: ByteMap,
): WireMessage {
  const value = Object.create(protos.WireMessageProto) as WireMessage;
  value.nodeFragments = nodeFragments;
  value.actions = actions;
  value.headers = headers;
  return value;
}

export interface BinDataFactories {
  makeChunkMetadata(mimetype: string, timestamp: Date | null, attributes: ByteMap | null): ChunkMetadata;
  makeChunk(metadata: ChunkMetadata | null, ref: string, data: Uint8Array): Chunk;
  makeNodeRef(id: string, offset: number, length: number | null, storage: StorageIdentity | null): NodeRef;
  makeNodeFragment(id: string, data: Chunk | NodeRef, seq: number | null, continued: boolean): NodeFragment;
  makePort(name: string, id: string): Port;
  makeActionMessage(id: string, name: string, inputs: Port[], outputs: Port[], headers: ByteMap): ActionMessage;
  makeWireMessage(nodeFragments: NodeFragment[], actions: ActionMessage[], headers: ByteMap): WireMessage;
}

export const DATA_FACTORIES: BinDataFactories = {
  makeChunkMetadata: makeOwnedChunkMetadata,
  makeChunk: makeOwnedChunk,
  makeNodeRef: makeOwnedNodeRef,
  makeNodeFragment: makeOwnedNodeFragment,
  makePort: makeOwnedPort,
  makeActionMessage: makeOwnedActionMessage,
  makeWireMessage: makeOwnedWireMessage,
};

export function isNodeRefValue(value: unknown): boolean {
  return value instanceof protos.NodeRefCtor;
}

function isValidDateFast(value: Date): boolean {
  return value instanceof Date && Number.isFinite(value.getTime());
}

function fastValidByteMap(values: unknown): boolean {
  if (!(values instanceof Map)) return false;
  if (values.size === 0) return true;
  for (const [key, value] of values) {
    if (typeof key !== 'string' || !isValidAsciiName(key)) return false;
    if (!(value instanceof Uint8Array)) return false;
  }
  return true;
}

export function fastValidMetadata(metadata: ChunkMetadata): boolean {
  if (typeof metadata.mimetype !== 'string') return false;
  if (metadata.timestamp !== null && !isValidDateFast(metadata.timestamp)) {
    return false;
  }
  const attrs = metadata._attributes;
  return attrs === null ? true : fastValidByteMap(attrs);
}

export function fastValidChunk(chunk: Chunk): boolean {
  if (typeof chunk.ref !== 'string' || !(chunk.data instanceof Uint8Array)) {
    return false;
  }
  if (chunk.ref.length > 0 && chunk.data.byteLength > 0) return false;
  if (chunk.metadata !== null) {
    if (!(chunk.metadata instanceof protos.ChunkMetadataCtor)) return false;
    if (!fastValidMetadata(chunk.metadata)) return false;
  }
  return true;
}

export function fastValidNodeRef(ref: NodeRef): boolean {
  if (typeof ref.id !== 'string' || !isValidAsciiName(ref.id)) return false;
  if (
    typeof ref.offset !== 'number' ||
    !Number.isSafeInteger(ref.offset) ||
    ref.offset < 0 ||
    ref.offset > UINT32_MAX
  ) {
    return false;
  }
  if (ref.length !== null) {
    if (
      typeof ref.length !== 'number' ||
      !Number.isSafeInteger(ref.length) ||
      ref.length < 0 ||
      ref.length > UINT32_RANGE ||
      ref.offset + ref.length > UINT32_RANGE
    ) {
      return false;
    }
  }
  // Delegate storage-qualified references to native validation.
  if (ref.storage !== null) return false;
  return true;
}

export function fastValidFragment(fragment: NodeFragment): boolean {
  if (typeof fragment.id !== 'string') return false;
  if (fragment.id.length > 0 && !isValidAsciiName(fragment.id)) return false;
  if (typeof fragment.continued !== 'boolean') return false;
  if (fragment.seq !== null) {
    if (
      typeof fragment.seq !== 'number' ||
      !Number.isSafeInteger(fragment.seq) ||
      fragment.seq < 0 ||
      fragment.seq > UINT32_MAX
    ) {
      return false;
    }
  }
  if (fragment.data instanceof protos.ChunkCtor) {
    return fastValidChunk(fragment.data);
  }
  if (fragment.data instanceof protos.NodeRefCtor) {
    return fastValidNodeRef(fragment.data);
  }
  return false;
}

export function fastValidPort(port: Port): boolean {
  if (typeof port.name !== 'string' || typeof port.id !== 'string') return false;
  if (port.name.length > 0 && !isValidAsciiName(port.name)) return false;
  if (port.id.length > 0 && !isValidAsciiName(port.id)) return false;
  return true;
}

export function fastValidActionMessage(action: ActionMessage): boolean {
  if (typeof action.id !== 'string' || typeof action.name !== 'string') {
    return false;
  }
  if (action.id.length > 0 && !isValidAsciiName(action.id)) return false;
  if (action.name.length > 0 && !isValidAsciiName(action.name)) return false;
  if (!Array.isArray(action.inputs) || !Array.isArray(action.outputs)) {
    return false;
  }
  for (let i = 0; i < action.inputs.length; i += 1) {
    const port = action.inputs[i];
    if (!(port instanceof protos.PortCtor) || !fastValidPort(port)) return false;
  }
  for (let i = 0; i < action.outputs.length; i += 1) {
    const port = action.outputs[i];
    if (!(port instanceof protos.PortCtor) || !fastValidPort(port)) return false;
  }
  return fastValidByteMap(action.headers);
}

export function fastValidWireMessage(message: WireMessage): boolean {
  if (
    !Array.isArray(message.nodeFragments) ||
    !Array.isArray(message.actions)
  ) {
    return false;
  }
  for (let i = 0; i < message.nodeFragments.length; i += 1) {
    const frag = message.nodeFragments[i];
    if (!(frag instanceof protos.NodeFragmentCtor) || !fastValidFragment(frag)) {
      return false;
    }
  }
  for (let i = 0; i < message.actions.length; i += 1) {
    const action = message.actions[i];
    if (
      !(action instanceof protos.ActionMessageCtor) ||
      !fastValidActionMessage(action)
    ) {
      return false;
    }
  }
  return fastValidByteMap(message.headers);
}

// --- Direct JSON serialization ----------------------------------------------

export function byteMapToJsonFast(
  values: ReadonlyMap<string, Uint8Array>,
): Record<string, string> {
  const result: Record<string, string> = {};
  for (const [key, value] of values) {
    result[key] = base64Encode(value);
  }
  return result;
}

export function metadataToJsonFast(
  metadata: ChunkMetadata,
): Record<string, unknown> {
  const result: Record<string, unknown> = { mimetype: metadata.mimetype };
  if (metadata.timestamp !== null) {
    result.timestamp = metadata.timestamp.toISOString();
  }
  if (metadata.attributes.size > 0) {
    result.attributes = byteMapToJsonFast(metadata.attributes);
  }
  return result;
}

export function chunkToJsonFast(chunk: Chunk): Record<string, unknown> {
  const result: Record<string, unknown> = {};
  if (chunk.metadata !== null) {
    result.metadata = metadataToJsonFast(chunk.metadata);
  }
  if (chunk.ref !== '') result.ref = chunk.ref;
  result.data = base64Encode(chunk.data);
  return result;
}

export function nodeRefToJsonFast(ref: NodeRef): Record<string, unknown> {
  const result: Record<string, unknown> = { id: ref.id };
  if (ref.offset !== 0) result.offset = ref.offset;
  if (ref.length !== null) result.length = ref.length;
  if (ref.storage !== null) result.storage = ref.storage;
  return result;
}

export function fragmentToJsonFast(
  fragment: NodeFragment,
): Record<string, unknown> {
  const result: Record<string, unknown> = {};
  if (fragment.id !== '') result.id = fragment.id;
  result.data = fragment.data instanceof protos.ChunkCtor
    ? chunkToJsonFast(fragment.data)
    : nodeRefToJsonFast(fragment.data as NodeRef);
  if (fragment.seq !== null) result.seq = fragment.seq;
  if (fragment.continued) result.continued = true;
  return result;
}

export function portToJsonFast(port: Port): Record<string, unknown> {
  const result: Record<string, unknown> = {};
  if (port.name !== '') result.name = port.name;
  if (port.id !== '') result.id = port.id;
  return result;
}

export function actionToJsonFast(
  action: ActionMessage,
): Record<string, unknown> {
  const result: Record<string, unknown> = { id: action.id, name: action.name };
  if (action.inputs.length > 0) {
    const inputs = new Array<Record<string, unknown>>(action.inputs.length);
    for (let i = 0; i < action.inputs.length; i += 1) {
      inputs[i] = portToJsonFast(action.inputs[i]!);
    }
    result.inputs = inputs;
  }
  if (action.outputs.length > 0) {
    const outputs = new Array<Record<string, unknown>>(action.outputs.length);
    for (let i = 0; i < action.outputs.length; i += 1) {
      outputs[i] = portToJsonFast(action.outputs[i]!);
    }
    result.outputs = outputs;
  }
  if (action.headers.size > 0) {
    result.headers = byteMapToJsonFast(action.headers);
  }
  return result;
}

export function wireMessageToJsonFast(
  message: WireMessage,
): Record<string, unknown> {
  const result: Record<string, unknown> = {};
  if (message.nodeFragments.length > 0) {
    const frags = new Array<Record<string, unknown>>(
      message.nodeFragments.length,
    );
    for (let i = 0; i < message.nodeFragments.length; i += 1) {
      frags[i] = fragmentToJsonFast(message.nodeFragments[i]!);
    }
    result.node_fragments = frags;
  }
  if (message.actions.length > 0) {
    const actions = new Array<Record<string, unknown>>(message.actions.length);
    for (let i = 0; i < message.actions.length; i += 1) {
      actions[i] = actionToJsonFast(message.actions[i]!);
    }
    result.actions = actions;
  }
  if (message.headers.size > 0) {
    result.headers = byteMapToJsonFast(message.headers);
  }
  return result;
}

// --- Trusted-JSON deserialization (no redundant WASM re-validation) ----------

function asRecord(
  value: unknown,
  context: string,
): StatusOr<Record<string, unknown>> {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    return invalidArgumentError(`${context} must be an object.`);
  }
  return value as Record<string, unknown>;
}

function asUnsigned(
  value: unknown,
  field: string,
  maximum: number,
): StatusOr<number> {
  let numberValue: number;
  if (typeof value === 'bigint') {
    if (value < 0n || value > BigInt(maximum)) {
      return outOfRangeError(`${field} exceeds its supported range.`);
    }
    numberValue = Number(value);
  } else if (typeof value === 'number' && Number.isSafeInteger(value)) {
    numberValue = value;
  } else {
    return invalidArgumentError(`${field} must be a non-negative integer.`);
  }
  if (numberValue < 0 || numberValue > maximum) {
    return outOfRangeError(`${field} exceeds its supported range.`);
  }
  return numberValue;
}

function byteMapFromTrustedJson(
  value: unknown,
  field: string,
  trusted = true,
): StatusOr<ByteMap> {
  const result: ByteMap = new Map();
  if (value === undefined) return result;
  const object = asRecord(value, field);
  if (!isOk(object)) return object;
  for (const key in object) {
    if (!Object.prototype.hasOwnProperty.call(object, key)) continue;
    const raw = object[key];
    if (typeof raw !== 'string') {
      return invalidArgumentError(`${field}.${key} must be a base64 string.`);
    }
    const decoded = trusted ? trustedBase64Decode(raw) : base64Decode(raw);
    if (!isOk(decoded)) return decoded;
    result.set(key, decoded);
  }
  return result;
}

export function metadataFromTrustedJson(
  value: unknown,
  trusted = true,
): StatusOr<ChunkMetadata> {
  const object = asRecord(value, 'ChunkMetadata');
  if (!isOk(object)) return object;
  const rawMime = object.mimetype;
  if (rawMime !== undefined && typeof rawMime !== 'string') {
    return invalidArgumentError('ChunkMetadata.mimetype must be a string.');
  }
  let timestamp: Date | null = null;
  if (object.timestamp !== undefined && object.timestamp !== null) {
    if (typeof object.timestamp !== 'string') {
      return invalidArgumentError(
        'ChunkMetadata.timestamp must be an RFC 3339 string or null.',
      );
    }
    timestamp = new Date(object.timestamp);
    if (!Number.isFinite(timestamp.getTime())) {
      return invalidArgumentError('Invalid ChunkMetadata.timestamp.');
    }
  }
  const attributes = byteMapFromTrustedJson(
    object.attributes,
    'ChunkMetadata.attributes',
    trusted,
  );
  if (!isOk(attributes)) return attributes;
  return makeOwnedChunkMetadata(rawMime ?? '', timestamp, attributes);
}

export function chunkFromTrustedJson(
  value: unknown,
  trusted = true,
): StatusOr<Chunk> {
  const object = asRecord(value, 'Chunk');
  if (!isOk(object)) return object;
  let metadata: ChunkMetadata | null = null;
  if (object.metadata !== undefined && object.metadata !== null) {
    const decoded = metadataFromTrustedJson(object.metadata, trusted);
    if (!isOk(decoded)) return decoded;
    metadata = decoded;
  }
  const rawRef = object.ref;
  if (rawRef !== undefined && typeof rawRef !== 'string') {
    return invalidArgumentError('Chunk.ref must be a string.');
  }
  let data: Uint8Array;
  if (object.data === undefined || object.data === '') {
    data = new Uint8Array(0);
  } else if (typeof object.data === 'string') {
    const decoded = trusted
      ? trustedBase64Decode(object.data)
      : base64Decode(object.data);
    if (!isOk(decoded)) return decoded;
    data = decoded;
  } else {
    return invalidArgumentError('Chunk.data must be a base64 string.');
  }
  return makeOwnedChunk(metadata, rawRef ?? '', data);
}

export function nodeRefFromTrustedJson(
  value: Record<string, unknown>,
): StatusOr<NodeRef> {
  const rawId = value.id;
  if (rawId !== undefined && typeof rawId !== 'string') {
    return invalidArgumentError('NodeRef.id must be a string.');
  }
  const offset = value.offset === undefined
    ? 0
    : asUnsigned(value.offset, 'NodeRef.offset', UINT32_MAX);
  if (!isOk(offset)) return offset;
  let length: number | null = null;
  if (value.length !== undefined && value.length !== null) {
    const decoded = asUnsigned(value.length, 'NodeRef.length', UINT32_RANGE);
    if (!isOk(decoded)) return decoded;
    length = decoded;
  }
  const storage = value.storage === undefined || value.storage === null
    ? null
    : protos.storageIdentityFromValue(value.storage);
  if (!isOk(storage)) return storage;
  return makeOwnedNodeRef(rawId ?? '', offset, length, storage);
}

export function fragmentFromTrustedJson(
  value: unknown,
  trusted = true,
): StatusOr<NodeFragment> {
  const object = asRecord(value, 'NodeFragment');
  if (!isOk(object)) return object;
  const rawId = object.id;
  if (rawId !== undefined && typeof rawId !== 'string') {
    return invalidArgumentError('NodeFragment.id must be a string.');
  }
  const dataObject = asRecord(object.data, 'NodeFragment.data');
  if (!isOk(dataObject)) return dataObject;
  const isNodeRef =
    dataObject.id !== undefined &&
    dataObject.data === undefined &&
    dataObject.ref === undefined &&
    dataObject.metadata === undefined;
  const data = isNodeRef
    ? nodeRefFromTrustedJson(dataObject)
    : chunkFromTrustedJson(dataObject, trusted);
  if (!isOk(data)) return data;
  let seq: number | null = null;
  if (object.seq !== undefined && object.seq !== null) {
    const decoded = asUnsigned(object.seq, 'NodeFragment.seq', UINT32_MAX);
    if (!isOk(decoded)) return decoded;
    seq = decoded;
  }
  if (object.continued !== undefined && typeof object.continued !== 'boolean') {
    return invalidArgumentError('NodeFragment.continued must be a boolean.');
  }
  return makeOwnedNodeFragment(
    rawId ?? '',
    data,
    seq,
    object.continued === true,
  );
}

export function portFromTrustedJson(value: unknown): StatusOr<Port> {
  const object = asRecord(value, 'Port');
  if (!isOk(object)) return object;
  const rawName = object.name;
  if (rawName !== undefined && typeof rawName !== 'string') {
    return invalidArgumentError('Port.name must be a string.');
  }
  const rawId = object.id;
  if (rawId !== undefined && typeof rawId !== 'string') {
    return invalidArgumentError('Port.id must be a string.');
  }
  return makeOwnedPort(rawName ?? '', rawId ?? '');
}

export function actionFromTrustedJson(
  value: unknown,
  trusted = true,
): StatusOr<ActionMessage> {
  const object = asRecord(value, 'ActionMessage');
  if (!isOk(object)) return object;
  const rawId = object.id;
  if (rawId !== undefined && typeof rawId !== 'string') {
    return invalidArgumentError('ActionMessage.id must be a string.');
  }
  const rawName = object.name;
  if (rawName !== undefined && typeof rawName !== 'string') {
    return invalidArgumentError('ActionMessage.name must be a string.');
  }
  let inputs: Port[] = [];
  if (object.inputs !== undefined) {
    if (!Array.isArray(object.inputs)) {
      return invalidArgumentError('ActionMessage.inputs must be an array.');
    }
    inputs = new Array<Port>(object.inputs.length);
    for (let i = 0; i < object.inputs.length; i += 1) {
      const port = portFromTrustedJson(object.inputs[i]);
      if (!isOk(port)) return port;
      inputs[i] = port;
    }
  }
  let outputs: Port[] = [];
  if (object.outputs !== undefined) {
    if (!Array.isArray(object.outputs)) {
      return invalidArgumentError('ActionMessage.outputs must be an array.');
    }
    outputs = new Array<Port>(object.outputs.length);
    for (let i = 0; i < object.outputs.length; i += 1) {
      const port = portFromTrustedJson(object.outputs[i]);
      if (!isOk(port)) return port;
      outputs[i] = port;
    }
  }
  const headers = byteMapFromTrustedJson(
    object.headers,
    'ActionMessage.headers',
    trusted,
  );
  if (!isOk(headers)) return headers;
  return makeOwnedActionMessage(
    rawId ?? '',
    rawName ?? '',
    inputs,
    outputs,
    headers,
  );
}

export function wireMessageFromTrustedJson(
  value: unknown,
  trusted = true,
): StatusOr<WireMessage> {
  const object = asRecord(value, 'WireMessage');
  if (!isOk(object)) return object;
  let fragments: NodeFragment[] = [];
  if (object.node_fragments !== undefined) {
    if (!Array.isArray(object.node_fragments)) {
      return invalidArgumentError(
        'WireMessage.node_fragments must be an array.',
      );
    }
    fragments = new Array<NodeFragment>(object.node_fragments.length);
    for (let i = 0; i < object.node_fragments.length; i += 1) {
      const fragment = fragmentFromTrustedJson(
        object.node_fragments[i],
        trusted,
      );
      if (!isOk(fragment)) return fragment;
      fragments[i] = fragment;
    }
  }
  let actions: ActionMessage[] = [];
  if (object.actions !== undefined) {
    if (!Array.isArray(object.actions)) {
      return invalidArgumentError('WireMessage.actions must be an array.');
    }
    actions = new Array<ActionMessage>(object.actions.length);
    for (let i = 0; i < object.actions.length; i += 1) {
      const action = actionFromTrustedJson(object.actions[i], trusted);
      if (!isOk(action)) return action;
      actions[i] = action;
    }
  }
  const headers = byteMapFromTrustedJson(
    object.headers,
    'WireMessage.headers',
    trusted,
  );
  if (!isOk(headers)) return headers;
  return makeOwnedWireMessage(fragments, actions, headers);
}
