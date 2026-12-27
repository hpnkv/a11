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

export const StatusCode = Object.freeze({
  OK: 0, CANCELLED: 1, UNKNOWN: 2, INVALID_ARGUMENT: 3,
  DEADLINE_EXCEEDED: 4, NOT_FOUND: 5, ALREADY_EXISTS: 6,
  PERMISSION_DENIED: 7, RESOURCE_EXHAUSTED: 8,
  FAILED_PRECONDITION: 9, ABORTED: 10, OUT_OF_RANGE: 11,
  UNIMPLEMENTED: 12, INTERNAL: 13, UNAVAILABLE: 14,
  DATA_LOSS: 15, UNAUTHENTICATED: 16,
});

const payloadEncoder = new TextEncoder();
const payloadDecoder = new TextDecoder('utf-8', {fatal: true});
const PAYLOAD_B64_TABLE = new Int8Array(128).fill(-1);
{
  const alphabet =
    'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  for (let i = 0; i < alphabet.length; i += 1) {
    PAYLOAD_B64_TABLE[alphabet.charCodeAt(i)] = i;
  }
}

function validStatusDetails(value, code) {
  if (value === undefined) return true;
  if (!Array.isArray(value)) return false;
  if (value.length === 0) return true;
  let urls = null;
  let bytes = 0;
  for (let index = 0; index < value.length; index += 1) {
    const detail = value[index];
    if (!detail || typeof detail !== 'object' || Array.isArray(detail)) return false;
    const type = Object.getOwnPropertyDescriptor(detail, 'type');
    if (type !== undefined && !('value' in type)) return false;
    if (type?.value !== 'a11.status.payload') continue;
    const prototype = Object.getPrototypeOf(detail);
    if ((prototype !== Object.prototype && prototype !== null) ||
        Object.getOwnPropertySymbols(detail).length ||
        code === StatusCode.OK) return false;
    const fields = Object.getOwnPropertyDescriptors(detail);
    if (Object.keys(fields).length !== 3) return false;
    const typeField = fields.type;
    const urlField = fields.type_url;
    const valueField = fields.value;
    if (!typeField || !('value' in typeField) || !typeField.enumerable ||
        typeof typeField.value !== 'string' ||
        !urlField || !('value' in urlField) || !urlField.enumerable ||
        typeof urlField.value !== 'string' ||
        !valueField || !('value' in valueField) || !valueField.enumerable ||
        typeof valueField.value !== 'string') return false;
    const key = urlField.value;
    const encoded = valueField.value;
    if (urls === null) urls = new Set();
    if (!key || key.length > 1024 || urls.size >= 64 || urls.has(key)) return false;
    urls.add(key);
    const keyBytes = payloadEncoder.encode(key);
    if (keyBytes.length > 1024 || payloadDecoder.decode(keyBytes) !== key) return false;
    const encodedLen = encoded.length;
    if (encodedLen > 1048576 || (encodedLen & 3) !== 0) return false;
    let padding = 0;
    if (encodedLen > 0 && encoded.charCodeAt(encodedLen - 1) === 61) {
      padding = encoded.charCodeAt(encodedLen - 2) === 61 ? 2 : 1;
    }
    const bodyEnd = encodedLen - padding;
    for (let i = 0; i < bodyEnd; i += 1) {
      const ch = encoded.charCodeAt(i);
      if (ch > 127 || PAYLOAD_B64_TABLE[ch] < 0) return false;
    }
    if (padding > 0) {
      if (bodyEnd === 0) return false;
      const lastDigit = PAYLOAD_B64_TABLE[encoded.charCodeAt(bodyEnd - 1)];
      if ((lastDigit & (padding === 2 ? 15 : 3)) !== 0) return false;
    }
    bytes += (encodedLen >>> 2) * 3 - padding;
    if (bytes > 1048576) return false;
  }
  return true;
}

export function normalizeStatus(value, fallback = 'Native operation failed') {
  try {
    if (value && typeof value === 'object') {
      const code = value.code;
      if (
        typeof code === 'number' &&
        Number.isInteger(code) &&
        code >= StatusCode.OK &&
        code <= StatusCode.UNAUTHENTICATED &&
        typeof value.message === 'string' &&
        value.payloads === undefined &&
        validStatusDetails(value.details, code)
      ) {
        return {code, message: value.message, details: value.details ?? []};
      }
    }
  } catch {}
  return {code: StatusCode.INTERNAL, message: fallback, details: []};
}

export function statusFromThrown(error, fallback = 'Native operation failed') {
  if (error?.status) return normalizeStatus(error.status, fallback);
  if (error && typeof error === 'object' &&
      Number.isInteger(error.code) && typeof error.message === 'string') {
    return normalizeStatus(error, fallback);
  }
  return {code: StatusCode.INTERNAL,
    message: String(error?.message ?? error ?? fallback), details: []};
}

export class A11WasmError extends Error {
  constructor(status, message, details = []) {
    const normalized = normalizeStatus(
      typeof status === 'number' ? {code: status, message, details} : status);
    super(normalized.message);
    this.name = 'A11WasmError';
    this.code = normalized.code;
    this.details = normalized.details;
    this.status = normalized;
  }
}
