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

import { BASE64_DECODE_TABLE } from './internal/bytes_view.js';
import {
  invalidArgumentError,
  statusFromUnknown,
  type StatusOr,
} from './status.js';

/** Synchronous byte-like values accepted at A11's JavaScript boundary. */
export type ByteSource =
  | Uint8Array
  | ArrayBuffer
  | ArrayBufferView
  | string;

/** Byte source that may require asynchronously reading a browser Blob. */
export type AsyncByteSource = ByteSource | Blob;

/** Owned binary metadata map used for headers and chunk attributes. */
export type ByteMap = Map<string, Uint8Array>;
/** Map/object input whose values are normalized into owned bytes. */
export type ByteMapInput =
  | ReadonlyMap<string, ByteSource>
  | Readonly<Record<string, ByteSource>>;

const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', { fatal: true });

/** Copy a supported byte source; strings are encoded as UTF-8. */
export function toBytes(value: ByteSource): StatusOr<Uint8Array> {
  try {
    if (typeof value === 'string') return encoder.encode(value);
    if (value instanceof Uint8Array) return new Uint8Array(value);
    if (value instanceof ArrayBuffer) return new Uint8Array(value.slice(0));
    if (ArrayBuffer.isView(value)) {
      return new Uint8Array(
        value.buffer.slice(
          value.byteOffset,
          value.byteOffset + value.byteLength,
        ),
      );
    }
    return invalidArgumentError('Expected bytes, an ArrayBuffer, or a string.');
  } catch (error) {
    return statusFromUnknown(error, 'Could not copy byte data.');
  }
}

/** Copy a byte source, awaiting Blob contents when necessary. */
export async function toBytesAsync(
  value: AsyncByteSource,
): Promise<StatusOr<Uint8Array>> {
  if (typeof Blob !== 'undefined' && value instanceof Blob) {
    try {
      return new Uint8Array(await value.arrayBuffer());
    } catch (error) {
      return statusFromUnknown(error, 'Could not read Blob data.');
    }
  }
  return toBytes(value as ByteSource);
}

/** Encode application/header text as UTF-8 bytes. */
export function utf8Encode(value: string): Uint8Array {
  return encoder.encode(value);
}

/** Decode strict UTF-8, returning InvalidArgument instead of replacement text. */
export function utf8Decode(value: Uint8Array): StatusOr<string> {
  try {
    return decoder.decode(value);
  } catch (error) {
    return invalidArgumentError('Byte data is not valid UTF-8.', [], error);
  }
}

/** Join packet or serialized-record pieces into one owned byte array. */
export function concatBytes(parts: readonly Uint8Array[]): Uint8Array {
  let length = 0;
  for (const part of parts) length += part.byteLength;
  const result = new Uint8Array(length);
  let offset = 0;
  for (const part of parts) {
    result.set(part, offset);
    offset += part.byteLength;
  }
  return result;
}

const base64Alphabet =
  'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
const HAS_NODE_BUFFER =
  typeof Buffer === 'function' && typeof Buffer.from === 'function';
const HAS_BTOA = typeof btoa === 'function';
const BTOA_CHUNK_SIZE = 0x8000;

const HEX_BYTES: readonly string[] = Array.from(
  { length: 256 },
  (_, value) => value.toString(16).padStart(2, '0'),
);

/** Encode binary A11 values for JSON-only metadata channels. */
export function base64Encode(bytes: Uint8Array): string {
  const length = bytes.byteLength;
  if (length === 0) return '';
  if (HAS_NODE_BUFFER) {
    return Buffer.from(bytes.buffer, bytes.byteOffset, length).toString('base64');
  }
  if (HAS_BTOA) {
    if (length <= BTOA_CHUNK_SIZE) {
      return btoa(String.fromCharCode.apply(null, bytes as unknown as number[]));
    }
    let binary = '';
    for (let offset = 0; offset < length; offset += BTOA_CHUNK_SIZE) {
      const end = Math.min(offset + BTOA_CHUNK_SIZE, length);
      binary += String.fromCharCode.apply(
        null,
        bytes.subarray(offset, end) as unknown as number[],
      );
    }
    return btoa(binary);
  }
  const out = new Array<string>(Math.ceil(length / 3) * 4);
  let outIndex = 0;
  for (let index = 0; index < length; index += 3) {
    const first = bytes[index] ?? 0;
    const second = bytes[index + 1] ?? 0;
    const third = bytes[index + 2] ?? 0;
    const value = (first << 16) | (second << 8) | third;
    out[outIndex++] = base64Alphabet[(value >>> 18) & 0x3f]!;
    out[outIndex++] = base64Alphabet[(value >>> 12) & 0x3f]!;
    out[outIndex++] = index + 1 < length
      ? base64Alphabet[(value >>> 6) & 0x3f]!
      : '=';
    out[outIndex++] = index + 2 < length ? base64Alphabet[value & 0x3f]! : '=';
  }
  return out.join('');
}

/** Decode canonical base64 and reject malformed input. */
export function base64Decode(value: string): StatusOr<Uint8Array> {
  if (typeof value !== 'string') {
    return invalidArgumentError('Value is not valid base64.');
  }
  const len = value.length;
  if (len === 0) return new Uint8Array(0);
  if ((len & 3) !== 0) {
    return invalidArgumentError('Value is not valid base64.');
  }
  const last = value.charCodeAt(len - 1);
  const prev = value.charCodeAt(len - 2);
  let padding = 0;
  if (last === 61 /* '=' */) {
    padding = prev === 61 /* '=' */ ? 2 : 1;
  }
  const fullLimit = padding === 0 ? len : len - 4;
  const output = new Uint8Array((len >>> 2) * 3 - padding);
  let outIndex = 0;
  const table = BASE64_DECODE_TABLE;
  for (let i = 0; i < fullLimit; i += 4) {
    const c0 = value.charCodeAt(i);
    const c1 = value.charCodeAt(i + 1);
    const c2 = value.charCodeAt(i + 2);
    const c3 = value.charCodeAt(i + 3);
    if ((c0 | c1 | c2 | c3) > 127) {
      return invalidArgumentError('Value is not valid base64.');
    }
    const a = table[c0]!;
    const b = table[c1]!;
    const c = table[c2]!;
    const d = table[c3]!;
    if ((a | b | c | d) < 0) {
      return invalidArgumentError('Value is not valid base64.');
    }
    const bits = (a << 18) | (b << 12) | (c << 6) | d;
    output[outIndex++] = bits >>> 16;
    output[outIndex++] = (bits >>> 8) & 0xff;
    output[outIndex++] = bits & 0xff;
  }
  if (padding === 1) {
    const c0 = value.charCodeAt(fullLimit);
    const c1 = value.charCodeAt(fullLimit + 1);
    const c2 = value.charCodeAt(fullLimit + 2);
    if ((c0 | c1 | c2) > 127) {
      return invalidArgumentError('Value is not valid base64.');
    }
    const a = table[c0]!;
    const b = table[c1]!;
    const c = table[c2]!;
    if ((a | b | c) < 0) {
      return invalidArgumentError('Value is not valid base64.');
    }
    const bits = (a << 18) | (b << 12) | (c << 6);
    output[outIndex++] = bits >>> 16;
    output[outIndex++] = (bits >>> 8) & 0xff;
  } else if (padding === 2) {
    const c0 = value.charCodeAt(fullLimit);
    const c1 = value.charCodeAt(fullLimit + 1);
    if ((c0 | c1) > 127) {
      return invalidArgumentError('Value is not valid base64.');
    }
    const a = table[c0]!;
    const b = table[c1]!;
    if ((a | b) < 0) {
      return invalidArgumentError('Value is not valid base64.');
    }
    output[outIndex++] = (a << 2) | (b >>> 4);
  }
  return output;
}

/** Convert a map/object boundary into an owned byte map with optional key checks. */
export function normalizeByteMap(
  values: ByteMapInput | undefined,
  validateKey?: (key: string) => boolean,
): StatusOr<ByteMap> {
  const result: ByteMap = new Map();
  if (values === undefined) return result;
  try {
    const entries = values instanceof Map
      ? values.entries()
      : Object.entries(values);
    for (const [key, source] of entries) {
      if (validateKey !== undefined && !validateKey(key)) {
        return invalidArgumentError(`Invalid byte-map key: ${key}.`);
      }
      const bytes = toBytes(source);
      if (typeof bytes === 'object' && 'code' in bytes && 'message' in bytes) {
        return bytes;
      }
      result.set(key, bytes as Uint8Array);
    }
  } catch (error) {
    return statusFromUnknown(error, 'Could not normalize byte map.');
  }
  return result;
}

/** Deep-copy a byte map so caller mutation cannot change retained headers. */
export function copyByteMap(values: ReadonlyMap<string, Uint8Array>): ByteMap {
  const result: ByteMap = new Map();
  if (values.size === 0) return result;
  for (const [key, value] of values) {
    result.set(key, new Uint8Array(value));
  }
  return result;
}

/** Whether two byte maps carry the same keys with byte-identical values. */
export function byteMapsEqual(
  left: ReadonlyMap<string, Uint8Array>,
  right: ReadonlyMap<string, Uint8Array>,
): boolean {
  if (left === right) return true;
  if (left.size !== right.size) return false;
  for (const [key, value] of left) {
    const other = right.get(key);
    if (other === undefined || other.byteLength !== value.byteLength) return false;
    for (let index = 0; index < value.byteLength; index++) {
      if (value[index] !== other[index]) return false;
    }
  }
  return true;
}

/** Hex digits in a generated id: 48 random bits, matching C++ `NewShortId`. */
const ID_HEX_DIGITS = 12;

/**
 * Generate a validated-name-friendly id for actions, nodes, sessions, or streams.
 *
 * Twelve hex digits, as `a11::NewShortId` produces on the native side. Every
 * character is a hex digit, so a node id stays `<action id>#<port>` with exactly
 * one `#` for the session to split on.
 */
export function randomId(prefix: string): string {
  try {
    if (globalThis.crypto?.getRandomValues !== undefined) {
      const bytes = globalThis.crypto.getRandomValues(new Uint8Array(ID_HEX_DIGITS / 2));
      return (
        prefix +
        HEX_BYTES[bytes[0]!] +
        HEX_BYTES[bytes[1]!] +
        HEX_BYTES[bytes[2]!] +
        HEX_BYTES[bytes[3]!] +
        HEX_BYTES[bytes[4]!] +
        HEX_BYTES[bytes[5]!]
      );
    }
  } catch {
    // The deterministic fallback below still produces a valid A11 name.
  }
  // Low bits of the clock, then randomness, trimmed to the same width.
  const random = Math.floor(Math.random() * 0x1000000).toString(16).padStart(6, '0');
  const clock = (Date.now() & 0xffffff).toString(16).padStart(6, '0');
  return `${prefix}${clock}${random}`;
}
