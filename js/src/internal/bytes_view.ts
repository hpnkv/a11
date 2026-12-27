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

import type { ByteSource } from '../bytes.js';
import {
  invalidArgumentError,
  statusFromUnknown,
  type StatusOr,
} from '../status.js';

const viewEncoder = new TextEncoder();

/** ASCII lookup table for canonical base64 decoding (-1 means invalid). */
export const BASE64_DECODE_TABLE = new Int8Array(128).fill(-1);
{
  const alphabet =
    'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  for (let i = 0; i < alphabet.length; i += 1) {
    BASE64_DECODE_TABLE[alphabet.charCodeAt(i)] = i;
  }
}

/**
 * Borrow a read-only Uint8Array view over a ByteSource without copying.
 * Only for boundaries that synchronously copy bytes into native memory.
 */
export function toBytesView(value: ByteSource): StatusOr<Uint8Array> {
  try {
    if (value instanceof Uint8Array) return value;
    if (typeof value === 'string') return viewEncoder.encode(value);
    if (value instanceof ArrayBuffer) return new Uint8Array(value);
    if (ArrayBuffer.isView(value)) {
      return new Uint8Array(value.buffer, value.byteOffset, value.byteLength);
    }
    return invalidArgumentError('Expected bytes, an ArrayBuffer, or a string.');
  } catch (error) {
    return statusFromUnknown(error, 'Could not read byte data.');
  }
}
