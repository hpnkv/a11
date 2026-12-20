import assert from 'node:assert/strict';
import test from 'node:test';

import {
  createA11Runtime, isOk, packMsgpack, SerializationRegistry, StatusCode,
  unpackMsgpack,
} from '../dist/index.js';

test('nested status values retain exact MessagePack control receipts', () => {
  const status = {
    code: StatusCode.INVALID_ARGUMENT,
    message: 'Rejected source',
    details: [{source: '/source.py', revision: 2n ** 64n - 1n},
      {type: 'a11.status.payload', type_url: 'example.invalid/detail', value: 'AP8='}],
  };
  const receipt = {sequence: 2n ** 64n - 1n, interest_revision: 0n, status};
  const encoded = packMsgpack(receipt);
  assert.equal(isOk(encoded), true);
  assert.deepEqual(unpackMsgpack(encoded), receipt);
  const containers = packMsgpack({
    array: [status], set: new Set([status]), map: new Map([['status', status]]),
  });
  assert.equal(isOk(containers), true);
  assert.deepEqual(unpackMsgpack(containers), {
    array: [status], set: [status], map: {status},
  });
});

test('nested status values remain ordinary JSON fields', async () => {
  const runtime = await createA11Runtime();
  assert.equal(isOk(runtime), true);
  try {
    const registry = new SerializationRegistry();
    assert.equal(isOk(registry.registerDefaults()), true);
    const value = {
      status: {code: StatusCode.UNAVAILABLE, message: 'Retry later'},
      ok: {code: StatusCode.OK, message: ''},
      nested: [{code: 3, message: 'x'}],
    };
    const chunk = await registry.toChunk(value, 'application/json');
    assert.equal(isOk(chunk), true);
    assert.deepEqual(await registry.fromChunk(chunk), value);
  } finally {
    assert.equal(isOk(await runtime.dispose()), true);
  }
});

test('recursive encoder still returns actual failures beside status values', () => {
  const status = {code: StatusCode.INVALID_ARGUMENT, message: 'A value'};
  const cycle = {status};
  cycle.self = cycle;
  assert.match(packMsgpack(cycle).message, /Cyclic/);
  assert.match(packMsgpack({status, unsupported: () => {}}).message,
    /cannot be serialized/);
  assert.equal(packMsgpack({status, overflow: 2n ** 64n}).code,
    StatusCode.INVALID_ARGUMENT);
});
