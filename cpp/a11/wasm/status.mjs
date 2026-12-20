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
function validStatusDetails(value, code) {
  if (value === undefined) return true;
  if (!Array.isArray(value)) return false;
  const urls = new Set();
  let bytes = 0;
  for (const detail of value) {
    if (!detail || typeof detail !== 'object' || Array.isArray(detail)) return false;
    const fields = Object.getOwnPropertyDescriptors(detail);
    const type = fields.type;
    if (type && !('value' in type)) return false;
    if (type?.value !== 'a11.status.payload') continue;
    const prototype = Object.getPrototypeOf(detail);
    if ((prototype !== Object.prototype && prototype !== null) ||
        Object.getOwnPropertySymbols(detail).length ||
        Object.keys(fields).length !== 3 || code === StatusCode.OK) return false;
    for (const name of ['type', 'type_url', 'value']) {
      const field = fields[name];
      if (!field || !('value' in field) || !field.enumerable ||
          typeof field.value !== 'string') return false;
    }
    const key = fields.type_url.value;
    const encoded = fields.value.value;
    if (!key || key.length > 1024 || urls.size >= 64 || urls.has(key)) return false;
    urls.add(key);
    const keyBytes = payloadEncoder.encode(key);
    if (keyBytes.length > 1024 || payloadDecoder.decode(keyBytes) !== key) return false;
    if (encoded.length > 1048576 || encoded.length % 4) return false;
    const padding = encoded.endsWith('==') ? 2 : encoded.endsWith('=') ? 1 : 0;
    const alphabet = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
    if (!/^[A-Za-z0-9+/]*$/.test(encoded.slice(0, encoded.length - padding)) ||
        (padding && (alphabet.indexOf(encoded[encoded.length - padding - 1]) &
          (padding === 2 ? 15 : 3)))) return false;
    bytes += encoded.length / 4 * 3 - padding;
    if (bytes > 1048576) return false;
  }
  return true;
}

export function normalizeStatus(value, fallback = 'Native operation failed') {
  try {
    if (value && typeof value === 'object' &&
        Number.isInteger(value.code) && value.code >= StatusCode.OK &&
        value.code <= StatusCode.UNAUTHENTICATED &&
        typeof value.message === 'string' &&
        (value.details === undefined ||
         (Array.isArray(value.details) && value.details.every(
           detail => detail !== null && typeof detail === 'object' &&
             !Array.isArray(detail)))) && value.payloads === undefined && validStatusDetails(value.details, value.code)) {
      return {code: value.code, message: value.message,
        details: value.details ?? []};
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
