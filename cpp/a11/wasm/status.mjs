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
function validPayloads(value, code) {
  if (value === undefined) return true;
  if (!value || typeof value !== 'object' || Array.isArray(value)) return false;
  const prototype = Object.getPrototypeOf(value);
  if (prototype !== Object.prototype && prototype !== null) return false;
  if (Object.getOwnPropertySymbols(value).length) return false;
  const fields = Object.getOwnPropertyDescriptors(value);
  const keys = Object.keys(fields);
  if (keys.length > 64 || (code === StatusCode.OK && keys.length)) return false;
  let bytes = 0;
  for (const key of keys) {
    const field = fields[key];
    if (!field || !('value' in field) || !field.enumerable ||
        !key || key.length > 1024 || typeof field.value !== 'string') return false;
    const keyBytes = payloadEncoder.encode(key);
    if (keyBytes.length > 1024 || payloadDecoder.decode(keyBytes) !== key) return false;
    const encoded = field.value;
    if (encoded.length > 1048576 || encoded.length % 4) return false;
    const padding = encoded.endsWith('==') ? 2 : encoded.endsWith('=') ? 1 : 0;
    if (!/^[A-Za-z0-9+/]*$/.test(encoded.slice(0, encoded.length - padding))) return false;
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
             !Array.isArray(detail)))) && validPayloads(value.payloads, value.code)) {
      return {code: value.code, message: value.message,
        details: value.details ?? [],
        ...(value.payloads === undefined ? {} : {payloads: {...value.payloads}})};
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
