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

import {
  copyByteMap,
  normalizeByteMap,
  utf8Encode,
  type ByteMap,
  type ByteMapInput,
} from './bytes.js';
import {
  DATA_FACTORIES,
  actionFromTrustedJson,
  actionToJsonFast,
  chunkFromTrustedJson,
  chunkToJsonFast,
  fastValidActionMessage,
  fastValidChunk,
  fastValidFragment,
  fastValidMetadata,
  fastValidNodeRef,
  fastValidPort,
  fastValidWireMessage,
  fragmentFromTrustedJson,
  fragmentToJsonFast,
  isNodeRefValue,
  isValidAsciiName,
  metadataFromTrustedJson,
  metadataToJsonFast,
  nodeRefFromTrustedJson,
  nodeRefToJsonFast,
  portFromTrustedJson,
  portToJsonFast,
  registerDataPrototypes,
  wireMessageFromTrustedJson,
  wireMessageToJsonFast,
} from './internal/data_fast.js';
import {
  decodeActionMessageMsgpack,
  decodeChunkMetadataMsgpack,
  decodeChunkMsgpack,
  decodeNodeFragmentMsgpack,
  decodeNodeRefMsgpack,
  decodePortMsgpack,
  decodeWireMessageMsgpack,
  encodeActionMessageMsgpack,
  encodeChunkMetadataMsgpack,
  encodeChunkMsgpack,
  encodeNodeFragmentMsgpack,
  encodeNodeRefMsgpack,
  encodePortMsgpack,
  encodeWireMessageMsgpack,
} from './internal/data_msgpack.js';
import {dataCodecBridge} from './internal/wasm/native_data_codec.js';
import {statusFromBridgeFailure} from './internal/wasm/status_bridge.js';
import {
  failedPreconditionError,
  invalidArgumentError,
  isOk,
  notFoundError,
  okStatus,
  statusFromUnknown,
  type Status,
  type StatusOr,
} from './status.js';

function encodeNativeData(kind: string, value: Record<string, unknown>):
    StatusOr<Uint8Array> {
  const bridge = dataCodecBridge();
  if (bridge === null) return failedPreconditionError(
    'Initialize A11 WASM before encoding A11 values.');
  try { return bridge.encode(kind, value); }
  catch (error) { return statusFromBridgeFailure(error, `${kind} encode failed.`); }
}

function encodeBinData(kind: string, value: unknown): StatusOr<Uint8Array> | null {
  const bridge = dataCodecBridge();
  if (bridge === null) return failedPreconditionError(
    'Initialize A11 WASM before encoding A11 values.');
  if (bridge.encodeNative === undefined) return null;
  try { return bridge.encodeNative(kind, value, isNodeRefValue); }
  catch (error) { return statusFromBridgeFailure(error, `${kind} encode failed.`); }
}

function decodeBinData<T>(kind: string, bytes: Uint8Array): StatusOr<T> | null {
  const bridge = dataCodecBridge();
  if (bridge === null) return failedPreconditionError(
    'Initialize A11 WASM before decoding A11 values.');
  if (bridge.decodeNative === undefined) return null;
  try { return bridge.decodeNative<T>(kind, bytes, DATA_FACTORIES); }
  catch (error) { return statusFromBridgeFailure(error, `${kind} decode failed.`); }
}

function decodeNativeData(kind: string, bytes: Uint8Array):
    StatusOr<Record<string, unknown>> {
  const bridge = dataCodecBridge();
  if (bridge === null) return failedPreconditionError(
    'Initialize A11 WASM before decoding A11 values.');
  try { return bridge.decode(kind, bytes); }
  catch (error) { return statusFromBridgeFailure(error, `${kind} decode failed.`); }
}

/** Validate an action, port, node, session, stream, or metadata identifier. */
export function validateName(name: string): Status {
  if (typeof name !== 'string') return invalidArgumentError(
    'name must be a string.');
  const native = dataCodecBridge();
  if (native === null) return failedPreconditionError(
    'Initialize A11 WASM before validating A11 names.');
  if (isValidAsciiName(name)) return okStatus();
  try { native.validateName(name); return okStatus(); }
  catch (error) { return statusFromBridgeFailure(error, 'Invalid A11 name.'); }
}

function asString(value: unknown, field: string): StatusOr<string> {
  return typeof value === 'string'
    ? value
    : invalidArgumentError(`${field} must be a string.`);
}

function isValidDate(value: Date): boolean {
  try {
    return value instanceof Date && Number.isFinite(value.getTime());
  } catch {
    return false;
  }
}

/** Descriptive fields accepted by {@link ChunkMetadata}. */
export interface ChunkMetadataOptions {
  /** MIME type, including an optional canonical `type` parameter. */
  mimetype?: string;
  /** Source timestamp, or `null` when none was supplied. */
  timestamp?: Date | null;
  /** Application and runtime metadata encoded as byte values. */
  attributes?: ReadonlyMap<string, Uint8Array>;
}

/**
 * MIME type, timestamp, and binary attributes describing one {@link Chunk}.
 * Metadata travels with streamed values so a receiving agent can choose the
 * correct codec and retain application-specific context.
 */
export class ChunkMetadata {
  /** Representation and optional serialized value type. */
  mimetype: string;
  /** Source timestamp with millisecond precision in JavaScript. */
  timestamp: Date | null;
  /** Owned binary attributes keyed by valid A11 names. */
  _attributes: ByteMap | null;

  get attributes(): ByteMap {
    let value = this._attributes;
    if (value === null) {
      value = new Map();
      this._attributes = value;
    }
    return value;
  }

  set attributes(value: ByteMap) {
    this._attributes = value;
  }

  constructor(options: ChunkMetadataOptions = {}) {
    this.mimetype = options.mimetype ?? '';
    this.timestamp = options.timestamp === undefined || options.timestamp === null
      ? null
      : new Date(options.timestamp.getTime());
    this._attributes =
      options.attributes === undefined || options.attributes.size === 0
        ? null
        : copyByteMap(options.attributes);
  }

  /** Construct and validate metadata while normalizing byte-like attributes. */
  static create(options: Omit<ChunkMetadataOptions, 'attributes'> & {
    attributes?: ByteMapInput;
  } = {}): StatusOr<ChunkMetadata> {
    try {
      if (typeof options.mimetype !== 'undefined' && typeof options.mimetype !== 'string') {
        return invalidArgumentError('ChunkMetadata.mimetype must be a string.');
      }
      if (
        options.timestamp !== undefined &&
        options.timestamp !== null &&
        (!(options.timestamp instanceof Date) || !isValidDate(options.timestamp))
      ) {
        return invalidArgumentError('ChunkMetadata.timestamp must be a valid Date or null.');
      }
      const attributes = normalizeByteMap(options.attributes, (key) => isOk(validateName(key)));
      if (!isOk(attributes)) return attributes;
      const result = new ChunkMetadata({ ...options, attributes });
      const status = result.validate();
      return isOk(status) ? result : status;
    } catch (error) {
      return invalidArgumentError('Invalid ChunkMetadata options.', [], error);
    }
  }

  /** Approximate encoded field size. */
  get approxBytes(): number {
    let result = this.mimetype.length + 9;
    const attrs = this._attributes;
    if (attrs !== null) {
      for (const [key, value] of attrs) result += key.length + value.byteLength;
    }
    return result;
  }

  /** Validate MIME, timestamp, and attribute fields. */
  validate(): Status {
    try {
      if (dataCodecBridge() === null) {
        return failedPreconditionError(
          'Initialize A11 WASM before encoding A11 values.');
      }
      if (fastValidMetadata(this)) return okStatus();
      const native = encodeNativeData('chunk_metadata', metadataToJsonFast(this));
      return isOk(native) ? okStatus() : native;
    } catch (error) {
      return invalidArgumentError('Invalid ChunkMetadata value.', [], error);
    }
  }

  /** Return a copy of one attribute. */
  getAttribute(key: string): StatusOr<Uint8Array> {
    try {
      const valid = validateName(key);
      if (!isOk(valid)) return valid;
      const value = this._attributes?.get(key);
      return value === undefined
        ? notFoundError(`Attribute not found: ${key}`)
        : new Uint8Array(value);
    } catch (error) {
      return statusFromUnknown(error, 'Could not read chunk attribute.');
    }
  }

  /** Set one attribute after validating its name. */
  setAttribute(key: string, value: Uint8Array): Status {
    const status = validateName(key);
    if (!isOk(status)) return status;
    try {
      this.attributes.set(key, new Uint8Array(value));
      return okStatus();
    } catch (error) {
      return statusFromUnknown(error, 'Could not set chunk attribute.');
    }
  }

  /** Encode the concatenated MessagePack metadata record. */
  toMsgpack(): StatusOr<Uint8Array> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before encoding A11 values.');
    }
    if (fastValidMetadata(this)) {
      const fast = encodeChunkMetadataMsgpack(this);
      if (fast !== null) return fast;
      const bin = encodeBinData('chunk_metadata', this);
      if (bin !== null) return bin;
    }
    return encodeNativeData('chunk_metadata', metadataToJsonFast(this));
  }

  /** Decode a concatenated MessagePack metadata record. */
  static fromMsgpack(bytes: Uint8Array): StatusOr<ChunkMetadata> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before decoding A11 values.');
    }
    if (bytes instanceof Uint8Array) {
      const fast = decodeChunkMetadataMsgpack(bytes);
      if (fast !== null) return fast;
    }
    const bin = decodeBinData<ChunkMetadata>('chunk_metadata', bytes);
    if (bin !== null) return bin;
    const native = decodeNativeData('chunk_metadata', bytes);
    return isOk(native) ? metadataFromTrustedJson(native) : native;
  }
}

/** Inline payload, reference, and metadata accepted by {@link Chunk}. */
export interface ChunkOptions {
  /** Description of the bytes, or `null` when none is available. */
  metadata?: ChunkMetadata | null;
  /** External content reference; mutually exclusive with `data`. */
  ref?: string;
  /** Owned inline payload bytes. */
  data?: Uint8Array;
}

/**
 * Smallest typed payload carried through an A11 node.
 *
 * A chunk contains owned bytes plus optional metadata, or a `ref` to data held
 * elsewhere. Serialization registries turn application objects into chunks;
 * NodeFragments add identity, sequence, and finality for streaming. An empty
 * octet-stream chunk is the explicit null/end marker used by unary flows.
 */
export class Chunk {
  /** Description of the payload. */
  metadata: ChunkMetadata | null;
  /** External content reference, or an empty string for inline data. */
  ref: string;
  /** Inline payload bytes. */
  data: Uint8Array;

  constructor(options: ChunkOptions = {}) {
    this.metadata = options.metadata ?? null;
    this.ref = options.ref ?? '';
    this.data = options.data === undefined ? new Uint8Array() : new Uint8Array(options.data);
  }

  /** Construct and validate a chunk. */
  static create(options: ChunkOptions = {}): StatusOr<Chunk> {
    try {
      if (options.metadata !== undefined && options.metadata !== null && !(options.metadata instanceof ChunkMetadata)) {
        return invalidArgumentError('Chunk.metadata must be ChunkMetadata or null.');
      }
      if (options.ref !== undefined && typeof options.ref !== 'string') {
        return invalidArgumentError('Chunk.ref must be a string.');
      }
      if (options.data !== undefined && !(options.data instanceof Uint8Array)) {
        return invalidArgumentError('Chunk.data must be Uint8Array.');
      }
      const result = new Chunk(options);
      const status = result.validate();
      return isOk(status) ? result : status;
    } catch (error) {
      return invalidArgumentError('Invalid Chunk options.', [], error);
    }
  }

  /** Approximate encoded field and payload size. */
  get approxBytes(): number {
    return this.ref.length + this.data.byteLength + (this.metadata?.approxBytes ?? 1) + 5;
  }

  /** MIME type from metadata, or an empty string. */
  get mimetype(): string {
    return this.metadata?.mimetype ?? '';
  }

  /** Whether the chunk contains neither inline nor referenced data. */
  get isEmpty(): boolean {
    return this.ref === '' && this.data.byteLength === 0;
  }

  /** Whether this is the explicit null chunk used as a final terminator. */
  get isNull(): boolean {
    return this.isEmpty && this.mimetype === 'application/octet-stream';
  }

  /** Validate payload ownership and metadata. */
  validate(): Status {
    try {
      if (dataCodecBridge() === null) {
        return failedPreconditionError(
          'Initialize A11 WASM before encoding A11 values.');
      }
      if (fastValidChunk(this)) return okStatus();
      const native = encodeNativeData('chunk', chunkToJsonFast(this));
      return isOk(native) ? okStatus() : native;
    } catch (error) {
      return invalidArgumentError('Invalid Chunk value.', [], error);
    }
  }

  /** Encode the concatenated MessagePack chunk record. */
  toMsgpack(): StatusOr<Uint8Array> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before encoding A11 values.');
    }
    if (fastValidChunk(this)) {
      const fast = encodeChunkMsgpack(this);
      if (fast !== null) return fast;
      const bin = encodeBinData('chunk', this);
      if (bin !== null) return bin;
    }
    return encodeNativeData('chunk', chunkToJsonFast(this));
  }

  /** Decode a concatenated MessagePack chunk record. */
  static fromMsgpack(bytes: Uint8Array): StatusOr<Chunk> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before decoding A11 values.');
    }
    if (bytes instanceof Uint8Array) {
      const fast = decodeChunkMsgpack(bytes);
      if (fast !== null) return fast;
    }
    const bin = decodeBinData<Chunk>('chunk', bytes);
    if (bin !== null) return bin;
    const native = decodeNativeData('chunk', bytes);
    return isOk(native) ? chunkFromTrustedJson(native) : native;
  }
}

/** Scheme-labelled string fields interpreted by a host storage resolver. */
export interface StorageCredentials { scheme: string; fields?: Record<string, string>; }
/** One named service participating in a storage backend. */
export interface StorageService { role: string; endpoint?: string; credentials?: StorageCredentials | null; }
/** Logical namespace with optional backend access information. */
export interface StorageIdentity { id: string; credentials?: StorageCredentials | null; services?: StorageService[]; }

function storageCredentialsFromValue(value: unknown): StatusOr<StorageCredentials> {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return invalidArgumentError('Invalid storage credentials.');
  const raw = value as Record<string, unknown>;
  const scheme = asString(raw.scheme, 'StorageCredentials.scheme');
  if (!isOk(scheme)) return scheme;
  const valid = validateName(scheme);
  if (!isOk(valid)) return valid;
  if (raw.fields != null && (typeof raw.fields !== 'object' || Array.isArray(raw.fields))) return invalidArgumentError('Invalid credential fields.');
  const fields: Record<string, string> = Object.create(null);
  for (const [key, item] of Object.entries(raw.fields ?? {}).sort(([a], [b]) => a.localeCompare(b))) {
    const keyStatus = validateName(key);
    if (!isOk(keyStatus)) return keyStatus;
    if (typeof item !== 'string') return invalidArgumentError('Credential fields must be strings.');
    fields[key] = item;
  }
  return {scheme, fields};
}

/** Decode the structured access fields at the serialization boundary. */
export function storageIdentityFromValue(value: unknown): StatusOr<StorageIdentity> {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return invalidArgumentError('Invalid storage identity.');
  const source = value as Record<string, unknown>;
  const id = asString(source.id, 'StorageIdentity.id');
  if (!isOk(id)) return id;
  const valid = validateName(id);
  if (!isOk(valid)) return valid;
  const result: StorageIdentity = {id};
  if (source.credentials != null) {
    const access = storageCredentialsFromValue(source.credentials);
    if (!isOk(access)) return access;
    result.credentials = access;
  }
  if (source.services !== undefined) {
    if (!Array.isArray(source.services)) return invalidArgumentError('Storage services must be an array.');
    const services: StorageService[] = [];
    for (const item of source.services) {
      if (!item || typeof item !== 'object' || Array.isArray(item)) return invalidArgumentError('Invalid storage service.');
      const role = asString(item.role, 'StorageService.role');
      if (!isOk(role)) return role;
      const roleStatus = validateName(role);
      if (!isOk(roleStatus)) return roleStatus;
      const endpoint = asString(item.endpoint ?? '', 'StorageService.endpoint');
      if (!isOk(endpoint)) return endpoint;
      const service: StorageService = {role, endpoint};
      if (item.credentials != null) {
        const access = storageCredentialsFromValue(item.credentials);
        if (!isOk(access)) return access;
        service.credentials = access;
      }
      services.push(service.credentials ? {credentials: service.credentials, endpoint, role} : {endpoint, role});
    }
    if (services.length) result.services = services;
  }
  return result;
}

/** Node id and optional window accepted by {@link NodeRef}. */
export interface NodeRefOptions {
  /** Referenced node id. */
  id: string;
  /** First referenced fragment offset. */
  offset?: number;
  /** Number of fragments, or `null` for the remaining node. */
  length?: number | null;
  /** Optional host-resolved storage namespace. */
  storage?: StorageIdentity | null;
}

/** Reference to all or part of another logical node instead of inline bytes. */
export class NodeRef {
  /** Referenced node id. */
  id: string;
  /** First referenced fragment offset. */
  offset: number;
  /** Number of fragments, or `null` for the remaining node. */
  length: number | null;
  /** Optional host-resolved storage namespace. */
  storage: StorageIdentity | null;

  constructor(options: NodeRefOptions) {
    this.id = options.id;
    this.offset = options.offset ?? 0;
    this.length = options.length ?? null;
    this.storage = options.storage ?? null;
  }

  /** Construct and validate a node reference. */
  static create(options: NodeRefOptions): StatusOr<NodeRef> {
    try {
      if (typeof options !== 'object' || options === null) {
        return invalidArgumentError('NodeRef options must be an object.');
      }
      const result = new NodeRef(options);
      const status = result.validate();
      return isOk(status) ? result : status;
    } catch (error) {
      return invalidArgumentError('Invalid NodeRef options.', [], error);
    }
  }

  /** Approximate encoded field size. */
  get approxBytes(): number {
    return this.id.length + 5 + (this.length === null ? 0 : 8) +
      (this.storage ? utf8Encode(JSON.stringify(this.storage)).byteLength : 0);
  }

  /** Validate the id and uint32 window. */
  validate(): Status {
    try {
      if (dataCodecBridge() === null) {
        return failedPreconditionError(
          'Initialize A11 WASM before encoding A11 values.');
      }
      if (fastValidNodeRef(this)) return okStatus();
      const native = encodeNativeData('node_ref', nodeRefToJsonFast(this));
      return isOk(native) ? okStatus() : native;
    } catch (error) {
      return invalidArgumentError('Invalid NodeRef value.', [], error);
    }
  }

  /** Return a qualified copy with namespace or named-service credentials. */
  withCredentials(credentials: StorageCredentials, service?: string): StatusOr<NodeRef> {
    if (!this.storage) return failedPreconditionError('Credentials require a storage-qualified reference.');
    const storage = storageIdentityFromValue(this.storage);
    if (!isOk(storage)) return storage;
    const copy: StorageIdentity = {id: storage.id, ...(storage.credentials ? {credentials: storage.credentials} : {}),
      services: storage.services?.map(item => ({...item, ...(item.credentials ? {credentials: {...item.credentials, fields: {...item.credentials.fields}}} : {})})) ?? []};
    const parsed = storageCredentialsFromValue(credentials);
    if (!isOk(parsed)) return parsed;
    if (service === undefined) {
      copy.credentials = parsed;
    } else {
      const selected = copy.services?.find(item => item.role === service);
      if (!selected) return invalidArgumentError('Unknown storage service role.');
      selected.credentials = parsed;
    }
    return NodeRef.create({id: this.id, offset: this.offset, length: this.length, storage: copy});
  }

  /** Encode the concatenated MessagePack node-reference record. */
  toMsgpack(): StatusOr<Uint8Array> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before encoding A11 values.');
    }
    if (fastValidNodeRef(this)) {
      const fast = encodeNodeRefMsgpack(this);
      if (fast !== null) return fast;
      const bin = encodeBinData('node_ref', this);
      if (bin !== null) return bin;
    }
    return encodeNativeData('node_ref', nodeRefToJsonFast(this));
  }

  /** Decode a concatenated MessagePack node-reference record. */
  static fromMsgpack(bytes: Uint8Array): StatusOr<NodeRef> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before decoding A11 values.');
    }
    if (bytes instanceof Uint8Array) {
      const fast = decodeNodeRefMsgpack(bytes);
      if (fast !== null) return fast;
    }
    const bin = decodeBinData<NodeRef>('node_ref', bytes);
    if (bin !== null) return bin;
    const native = decodeNativeData('node_ref', bytes);
    return isOk(native) ? nodeRefFromTrustedJson(native) : native;
  }
}

/** Stream identity, payload, sequence, and continuation fields. */
export interface NodeFragmentOptions {
  /** Destination node id. */
  id?: string;
  /** Inline chunk or reference to existing node data. */
  data?: Chunk | NodeRef;
  /** Logical sequence number, assigned by a writer when omitted. */
  seq?: number | null;
  /** Whether another fragment follows this one. */
  continued?: boolean;
}

/**
 * One sequenced piece of an AsyncNode's ordered stream.
 *
 * `id` selects the node, `seq` establishes logical order independently of
 * transport arrival, and `continued=false` declares this fragment final.
 * Payload is either an inline {@link Chunk} or a {@link NodeRef}.
 */
export class NodeFragment {
  /** Destination node id. */
  id: string;
  /** Inline chunk or node reference. */
  data: Chunk | NodeRef;
  /** Logical sequence number, or `null` before assignment. */
  seq: number | null;
  /** Whether another fragment follows. */
  continued: boolean;

  constructor(options: NodeFragmentOptions = {}) {
    this.id = options.id ?? '';
    this.data = options.data ?? new Chunk();
    this.seq = options.seq ?? null;
    this.continued = options.continued ?? false;
  }

  /** Construct and validate a fragment. */
  static create(options: NodeFragmentOptions = {}): StatusOr<NodeFragment> {
    try {
      const result = new NodeFragment(options);
      const status = result.validate();
      return isOk(status) ? result : status;
    } catch (error) {
      return invalidArgumentError('Invalid NodeFragment options.', [], error);
    }
  }

  /** Approximate encoded field and payload size. */
  get approxBytes(): number {
    return this.id.length + this.data.approxBytes + (this.seq === null ? 1 : 4) + 6;
  }

  /** Validate identity, sequence, continuation, and payload. */
  validate(): Status {
    try {
      if (dataCodecBridge() === null) {
        return failedPreconditionError(
          'Initialize A11 WASM before encoding A11 values.');
      }
      if (fastValidFragment(this)) return okStatus();
      const native = encodeNativeData('node_fragment', fragmentToJsonFast(this));
      return isOk(native) ? okStatus() : native;
    } catch (error) {
      return invalidArgumentError('Invalid NodeFragment value.', [], error);
    }
  }

  /** Return inline data, or a failed-precondition status for a reference. */
  getChunk(): StatusOr<Chunk> {
    return this.data instanceof Chunk
      ? this.data
      : failedPreconditionError('Data is not a Chunk');
  }

  /** Return referenced data, or a failed-precondition status for a chunk. */
  getNodeRef(): StatusOr<NodeRef> {
    return this.data instanceof NodeRef
      ? this.data
      : failedPreconditionError('Data is not a NodeRef');
  }

  /** Encode the concatenated MessagePack fragment record. */
  toMsgpack(): StatusOr<Uint8Array> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before encoding A11 values.');
    }
    if (fastValidFragment(this)) {
      const fast = encodeNodeFragmentMsgpack(this);
      if (fast !== null) return fast;
      const bin = encodeBinData('node_fragment', this);
      if (bin !== null) return bin;
    }
    return encodeNativeData('node_fragment', fragmentToJsonFast(this));
  }

  /** Decode a concatenated MessagePack fragment record. */
  static fromMsgpack(bytes: Uint8Array): StatusOr<NodeFragment> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before decoding A11 values.');
    }
    if (bytes instanceof Uint8Array) {
      const fast = decodeNodeFragmentMsgpack(bytes);
      if (fast !== null) return fast;
    }
    const bin = decodeBinData<NodeFragment>('node_fragment', bytes);
    if (bin !== null) return bin;
    const native = decodeNativeData('node_fragment', bytes);
    return isOk(native) ? fragmentFromTrustedJson(native) : native;
  }
}

/** Maps one schema port name onto the concrete node id for an action instance. */
export class Port {
  constructor(
    /** Schema port name. */
    public name: string = '',
    /** Concrete node id for one action instance. */
    public id: string = '',
  ) {}

  /** Construct and validate a port mapping. */
  static create(name: string = '', id: string = ''): StatusOr<Port> {
    try {
      const result = new Port(name, id);
      const status = result.validate();
      return isOk(status) ? result : status;
    } catch (error) {
      return invalidArgumentError('Invalid Port value.', [], error);
    }
  }

  /** Approximate encoded field size. */
  get approxBytes(): number { return this.name.length + this.id.length + 1; }

  /** Validate the optional port and node names. */
  validate(): Status {
    try {
      if (dataCodecBridge() === null) {
        return failedPreconditionError(
          'Initialize A11 WASM before encoding A11 values.');
      }
      if (fastValidPort(this)) return okStatus();
      const native = encodeNativeData('port', portToJsonFast(this));
      return isOk(native) ? okStatus() : native;
    } catch (error) {
      return invalidArgumentError('Invalid Port value.', [], error);
    }
  }

  /** Encode the concatenated MessagePack port record. */
  toMsgpack(): StatusOr<Uint8Array> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before encoding A11 values.');
    }
    if (fastValidPort(this)) {
      const fast = encodePortMsgpack(this);
      if (fast !== null) return fast;
      const bin = encodeBinData('port', this);
      if (bin !== null) return bin;
    }
    return encodeNativeData('port', portToJsonFast(this));
  }

  /** Decode a concatenated MessagePack port record. */
  static fromMsgpack(bytes: Uint8Array): StatusOr<Port> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before decoding A11 values.');
    }
    if (bytes instanceof Uint8Array) {
      const fast = decodePortMsgpack(bytes);
      if (fast !== null) return fast;
    }
    const bin = decodeBinData<Port>('port', bytes);
    if (bin !== null) return bin;
    const native = decodeNativeData('port', bytes);
    return isOk(native) ? portFromTrustedJson(native) : native;
  }
}

/** Action call identity, port mappings, and headers accepted on the wire. */
export interface ActionMessageOptions {
  /** Stable action-call id. */
  id?: string;
  /** Registered action name. */
  name?: string;
  /** Input port mappings. */
  inputs?: readonly Port[];
  /** Output port mappings. */
  outputs?: readonly Port[];
  /** Call-scoped binary headers. */
  headers?: ReadonlyMap<string, Uint8Array>;
}

/**
 * Wire description of one action invocation.
 *
 * The receiving session resolves `name` through its registry, maps the
 * concrete input/output node ids, applies headers, and then starts the handler.
 * Streamed values travel separately as NodeFragments in WireMessages.
 */
export class ActionMessage {
  /** Stable action-call id. */
  id: string;
  /** Registered action name. */
  name: string;
  /** Input port mappings. */
  inputs: Port[];
  /** Output port mappings. */
  outputs: Port[];
  /** Call-scoped binary headers. */
  headers: ByteMap;

  constructor(options: ActionMessageOptions = {}) {
    this.id = options.id ?? '';
    this.name = options.name ?? '';
    this.inputs = [...(options.inputs ?? [])];
    this.outputs = [...(options.outputs ?? [])];
    this.headers = options.headers === undefined ? new Map() : copyByteMap(options.headers);
  }

  /** Construct and validate an action message. */
  static create(options: ActionMessageOptions = {}): StatusOr<ActionMessage> {
    try {
      const result = new ActionMessage(options);
      const status = result.validate();
      return isOk(status) ? result : status;
    } catch (error) {
      return invalidArgumentError('Invalid ActionMessage options.', [], error);
    }
  }

  /** Approximate encoded field and payload size. */
  get approxBytes(): number {
    let result = this.id.length + this.name.length + 8;
    for (let i = 0; i < this.inputs.length; i += 1) result += this.inputs[i]!.approxBytes;
    for (let i = 0; i < this.outputs.length; i += 1) result += this.outputs[i]!.approxBytes;
    for (const [key, value] of this.headers) result += key.length + value.byteLength;
    return result;
  }

  /** Validate identity, port mappings, and headers. */
  validate(): Status {
    try {
      if (dataCodecBridge() === null) {
        return failedPreconditionError(
          'Initialize A11 WASM before encoding A11 values.');
      }
      if (fastValidActionMessage(this)) return okStatus();
      const native = encodeNativeData('action_message', actionToJsonFast(this));
      return isOk(native) ? okStatus() : native;
    } catch (error) {
      return invalidArgumentError('Invalid ActionMessage value.', [], error);
    }
  }

  /** Encode the concatenated MessagePack action record. */
  toMsgpack(): StatusOr<Uint8Array> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before encoding A11 values.');
    }
    if (fastValidActionMessage(this)) {
      const fast = encodeActionMessageMsgpack(this);
      if (fast !== null) return fast;
      const bin = encodeBinData('action_message', this);
      if (bin !== null) return bin;
    }
    return encodeNativeData('action_message', actionToJsonFast(this));
  }

  /** Decode a concatenated MessagePack action record. */
  static fromMsgpack(bytes: Uint8Array): StatusOr<ActionMessage> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before decoding A11 values.');
    }
    if (bytes instanceof Uint8Array) {
      const fast = decodeActionMessageMsgpack(bytes);
      if (fast !== null) return fast;
    }
    const bin = decodeBinData<ActionMessage>('action_message', bytes);
    if (bin !== null) return bin;
    const native = decodeNativeData('action_message', bytes);
    return isOk(native) ? actionFromTrustedJson(native) : native;
  }
}

/** Fragments, calls, and connection metadata batched into a WireMessage. */
export interface WireMessageOptions {
  /** Node data carried by this message. */
  nodeFragments?: readonly NodeFragment[];
  /** Action calls carried by this message. */
  actions?: readonly ActionMessage[];
  /** Message-scoped binary headers. */
  headers?: ReadonlyMap<string, Uint8Array>;
}

/**
 * Atomic application message exchanged by every A11 transport.
 *
 * It batches independent node fragments and action calls to reduce transport
 * overhead. Ordering belongs to each fragment's node sequence, not to the
 * WireMessage or transport. An otherwise empty message with headers is also
 * used for lifecycle metadata such as session completion.
 */
export class WireMessage {
  /** Current MessagePack/JSON wire schema version. */
  static readonly VERSION = 1;
  /** Node data carried by this message. */
  nodeFragments: NodeFragment[];
  /** Action calls carried by this message. */
  actions: ActionMessage[];
  /** Message-scoped binary headers. */
  headers: ByteMap;

  constructor(options: WireMessageOptions = {}) {
    this.nodeFragments = [...(options.nodeFragments ?? [])];
    this.actions = [...(options.actions ?? [])];
    this.headers = options.headers === undefined ? new Map() : copyByteMap(options.headers);
  }

  /** Construct and validate a wire message. */
  static create(options: WireMessageOptions = {}): StatusOr<WireMessage> {
    try {
      const result = new WireMessage(options);
      const status = result.validate();
      return isOk(status) ? result : status;
    } catch (error) {
      return invalidArgumentError('Invalid WireMessage options.', [], error);
    }
  }

  /** Approximate encoded field and payload size. */
  get approxBytes(): number {
    let result = 8;
    for (const fragment of this.nodeFragments) result += fragment.approxBytes;
    for (const action of this.actions) result += action.approxBytes;
    for (const [key, value] of this.headers) result += key.length + value.byteLength;
    return result;
  }

  /** Validate all fragments, calls, and headers. */
  validate(): Status {
    try {
      if (dataCodecBridge() === null) {
        return failedPreconditionError(
          'Initialize A11 WASM before encoding A11 values.');
      }
      if (fastValidWireMessage(this)) return okStatus();
      const native = encodeNativeData('wire_message', wireMessageToJsonFast(this));
      return isOk(native) ? okStatus() : native;
    } catch (error) {
      return invalidArgumentError('Invalid WireMessage value.', [], error);
    }
  }

  /** Whether this carries only headers and can serve as a lifecycle marker. */
  get isHalfClose(): boolean {
    return this.actions.length === 0 && this.nodeFragments.length === 0;
  }

  /** Encode the current concatenated MessagePack wire record. */
  toMsgpack(): StatusOr<Uint8Array> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before encoding A11 values.');
    }
    if (fastValidWireMessage(this)) {
      const fast = encodeWireMessageMsgpack(this);
      if (fast !== null) return fast;
      const bin = encodeBinData('wire_message', this);
      if (bin !== null) return bin;
    }
    return encodeNativeData('wire_message', wireMessageToJsonFast(this));
  }

  /** Decode a concatenated MessagePack wire record. */
  static fromMsgpack(bytes: Uint8Array): StatusOr<WireMessage> {
    if (dataCodecBridge() === null) {
      return failedPreconditionError(
        'Initialize A11 WASM before decoding A11 values.');
    }
    if (bytes instanceof Uint8Array) {
      const fast = decodeWireMessageMsgpack(bytes);
      if (fast !== null) return fast;
    }
    const bin = decodeBinData<WireMessage>('wire_message', bytes);
    if (bin !== null) return bin;
    const native = decodeNativeData('wire_message', bytes);
    return isOk(native) ? wireMessageFromTrustedJson(native) : native;
  }

  /** Convert the message to its language-neutral JSON field map. */
  toJsonValue(): StatusOr<Record<string, unknown>> {
    const status = this.validate();
    if (!isOk(status)) return status;
    return wireMessageToJsonValue(this);
  }

  /** Encode the message as JSON text. */
  toJson(): StatusOr<string> {
    const value = this.toJsonValue();
    if (!isOk(value)) return value;
    try {
      return JSON.stringify(value);
    } catch (error) {
      return statusFromUnknown(error, 'Failed to serialize WireMessage JSON.');
    }
  }

  /** Decode a message from JSON text. */
  static fromJson(value: string): StatusOr<WireMessage> {
    if (typeof value !== 'string') {
      return invalidArgumentError('WireMessage JSON must be a string.');
    }
    try {
      return wireMessageFromJsonValue(JSON.parse(value) as unknown);
    } catch (error) {
      return invalidArgumentError('Failed to parse WireMessage JSON.', [], error);
    }
  }
}

/** Build an empty lifecycle message carrying optional terminal headers. */
export function makeHalfCloseMessage(headers: ReadonlyMap<string, Uint8Array> = new Map()): WireMessage {
  return new WireMessage({ headers });
}

/** Build the explicit octet-stream null chunk used to terminate unary data. */
export function makeNullChunk(): Chunk {
  return new Chunk({ metadata: new ChunkMetadata({ mimetype: 'application/octet-stream' }) });
}

/** Convert a WireMessage into the interoperable JSON object representation. */
export function wireMessageToJsonValue(
  message: WireMessage,
): StatusOr<Record<string, unknown>> {
  try {
    if (!(message instanceof WireMessage)) {
      return invalidArgumentError('message must be a WireMessage.');
    }
    const validation = message.validate();
    if (!isOk(validation)) return validation;
    return wireMessageToJsonFast(message);
  } catch (error) {
    return statusFromUnknown(error, 'Serializing WireMessage JSON value raised.');
  }
}

/** Validate and build a WireMessage from its decoded JSON representation. */
export function wireMessageFromJsonValue(value: unknown): StatusOr<WireMessage> {
  try {
    const decoded = wireMessageFromTrustedJson(value, false);
    if (!isOk(decoded)) return decoded;
    const status = decoded.validate();
    return isOk(status) ? decoded : status;
  } catch (error) {
    return invalidArgumentError('Invalid WireMessage JSON value.', [], error);
  }
}

registerDataPrototypes({
  ChunkMetadataProto: ChunkMetadata.prototype,
  ChunkProto: Chunk.prototype,
  NodeRefProto: NodeRef.prototype,
  NodeFragmentProto: NodeFragment.prototype,
  PortProto: Port.prototype,
  ActionMessageProto: ActionMessage.prototype,
  WireMessageProto: WireMessage.prototype,
  ChunkMetadataCtor: ChunkMetadata,
  ChunkCtor: Chunk,
  NodeRefCtor: NodeRef,
  NodeFragmentCtor: NodeFragment,
  PortCtor: Port,
  ActionMessageCtor: ActionMessage,
  WireMessageCtor: WireMessage,
  storageIdentityFromValue,
});
