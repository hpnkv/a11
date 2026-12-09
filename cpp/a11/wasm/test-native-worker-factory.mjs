import assert from 'node:assert/strict';
import {Worker} from 'node:worker_threads';
import {createA11WasmRuntime} from './native-index.mjs';

// A delegated worker must keep the normal native protocol, including startup
// failure and awaited termination. Browser hosts use the same extension point
// when their owning environment cannot construct a dedicated worker itself.
await assert.rejects(createA11WasmRuntime({
  createWorker: async () => { throw new Error('worker host unavailable'); },
}), /worker host unavailable/);
let created = 0, terminated = 0;
const runtime = await createA11WasmRuntime({
  async createWorker(url, options) {
    ++created;
    const worker = new Worker(url, options);
    const terminate = worker.terminate.bind(worker);
    worker.terminate = async () => { await terminate(); ++terminated; };
    return worker;
  },
});
try {
  const result = await runtime.runFlow({
    source: 'flow example { out answer: int\n 42 -> answer\n}',
    flow: 'example',
  });
  assert.equal(JSON.parse(Buffer.from(result.answer[0].data, 'base64')), 42);
} finally {
  await runtime.dispose();
}
assert.equal(created, 1);
assert.equal(terminated, 1);
console.log('PASS delegated native worker startup, execution and lifetime');
