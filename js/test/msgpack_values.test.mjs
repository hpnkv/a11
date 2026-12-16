import assert from 'node:assert/strict';
import test from 'node:test';

import {isOk, packMsgpack, unpackMsgpack, StatusCode} from '../dist/index.js';

test('public MessagePack values retain nested original-byte ranges and binary', () => {
  const value = {
    initial: {revision: 2n ** 64n - 1n},
    result: {range: {begin: 2n ** 53n + 1n, end: 2n ** 63n + 7n}},
    schemas: [{properties: {end: {maximum: 2n ** 64n - 1n}}}],
    signed: -(2n ** 63n),
    bytes: new Uint8Array([0, 128, 255]),
    empty: [],
    disabled: false,
  };
  const encoded = packMsgpack(value);
  assert.equal(isOk(encoded), true);
  const decoded = unpackMsgpack(encoded);
  assert.equal(isOk(decoded), true);
  assert.deepEqual(decoded, value);
  assert.equal(JSON.stringify(2n ** 64n - 1n, (_, value) =>
    typeof value === 'bigint' ? Number(value) : value), '18446744073709552000');
});

test('public MessagePack values report malformed and out-of-range inputs', () => {
  assert.equal(packMsgpack({offset: 2n ** 64n}).code,
    StatusCode.INVALID_ARGUMENT);
  assert.equal(unpackMsgpack(new Uint8Array([0xcf, 0])).code,
    StatusCode.INVALID_ARGUMENT);
});

test('safe number timestamps and offsets retain integer wire tags', () => {
  for (const value of [Date.UTC(2026, 11, 15), 2 ** 32,
    Number.MAX_SAFE_INTEGER, -(2 ** 31) - 1, Number.MIN_SAFE_INTEGER]) {
    const encoded = packMsgpack(value);
    assert.equal(isOk(encoded), true);
    assert.equal(encoded[0], value >= 0 ? 0xcf : 0xd3);
    assert.equal(unpackMsgpack(encoded), BigInt(value));
    const nested = packMsgpack({last_opened_ms: value, offset: value});
    assert.deepEqual(unpackMsgpack(nested), {
      last_opened_ms: BigInt(value), offset: BigInt(value),
    });
  }
  for (const value of [0, 0xffff_ffff, -0x8000_0000, 1.25]) {
    assert.equal(unpackMsgpack(packMsgpack(value)), value);
  }
});
