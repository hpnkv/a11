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

import assert from 'node:assert/strict';
import test from 'node:test';
import {createBridge} from './bridge.mjs';

function fixture(shared, legacy = false) {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 4, shared});
  const freed = [];
  const module = {
    HEAPU8: new Uint8Array(memory.buffer),
    ...(legacy ? {} : {wasmMemory: memory}),
    _malloc() {
      const pointer = memory.buffer.byteLength;
      memory.grow(1);
      if (legacy) module.HEAPU8 = new Uint8Array(memory.buffer);
      return pointer;
    },
    _free(pointer) { freed.push(pointer); },
    _a11_wasm_result_code() { return 0; },
    _a11_wasm_result_ready() { return 1; },
    _a11_wasm_result_data() { return 65536; },
    _a11_wasm_result_size() { return 3; },
    _a11_wasm_result_free(pointer) { freed.push(pointer); },
  };
  return {memory, module, freed, bridge: createBridge(module)};
}

for (const shared of [false, true]) {
  test(`input follows memory growth; shared=${shared}`, () => {
    const {memory, bridge, freed} = fixture(shared);
    bridge.input(new Uint8Array([1, 2, 3]), (pointer, length) => {
      assert.deepEqual([...new Uint8Array(memory.buffer, pointer, length)], [1, 2, 3]);
    });
    assert.deepEqual(freed, [65536]);
  });

  test(`async input retains and frees its allocation; shared=${shared}`, async () => {
    const {memory, bridge, freed} = fixture(shared);
    await assert.rejects(bridge.asyncInput(new Uint8Array([4, 5, 6]), async (pointer, length) => {
      await Promise.resolve();
      assert.deepEqual(freed, []);
      assert.deepEqual([...new Uint8Array(memory.buffer, pointer, length)], [4, 5, 6]);
      throw Error('operation failed');
    }), /operation failed/);
    assert.deepEqual(freed, [65536]);
  });

  test(`result copies bytes after external growth; shared=${shared}`, () => {
    const {memory, bridge, freed} = fixture(shared);
    memory.grow(1);
    const stored = new Uint8Array(memory.buffer, 65536, 3);
    stored.set([7, 8, 9]);
    const result = bridge.result(42);
    stored.fill(0);
    assert.deepEqual([...result], [7, 8, 9]);
    assert.deepEqual(freed, [42]);
  });
}

test('legacy embedding follows its refreshed exported view', () => {
  const {memory, bridge} = fixture(false, true);
  bridge.input(new Uint8Array([1]), pointer => {
    assert.equal(new Uint8Array(memory.buffer)[pointer], 1);
  });
});

test('status results retain their details after memory growth', () => {
  const {memory, module, bridge, freed} = fixture(true);
  const status = {code: 7, message: 'denied', details: [{reason: 'test'}]};
  const bytes = new TextEncoder().encode(JSON.stringify(status));
  memory.grow(1);
  new Uint8Array(memory.buffer, 65536, bytes.length).set(bytes);
  module._a11_wasm_result_code = () => 7;
  module._a11_wasm_result_size = () => bytes.length;
  assert.throws(() => bridge.result(42), error => {
    assert.equal(error.code, status.code);
    assert.equal(error.message, status.message);
    assert.deepEqual(error.details, status.details);
    return true;
  });
  assert.deepEqual(freed, [42]);
});
