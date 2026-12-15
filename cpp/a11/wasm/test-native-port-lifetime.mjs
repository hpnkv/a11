import assert from 'node:assert/strict';
import {pathToFileURL} from 'node:url';
import {createA11WasmRuntime} from './native-index.mjs';
import {StatusCode} from './status.mjs';

const moduleUrl = process.argv[2] ? pathToFileURL(process.argv[2]) : undefined;
const runtime = await createA11WasmRuntime(moduleUrl ? {moduleUrl,
  wasmUrl: new URL('./a11-native.wasm', moduleUrl)} : {});
try {
  const persisted = runtime.node('port-lifetime-persistent');
  await persisted.putChunk({data: Buffer.from('keep').toString('base64'),
    metadata: {mimetype: 'text/plain'}});
  await persisted.finalize();
  const snapshotSize = async () => Buffer.from((await runtime.command({
    operation: 'snapshot_export', storageId: 'local'})).data, 'base64').length;
  const initialSnapshotBytes = await snapshotSize();
  const baseline = await runtime.nodeMapSize();
  const releasedOutputs = [];
  for (let round = 0; round < 32; ++round) {
    const fails = round % 2 === 1;
    const action = runtime.action('sleep_for', `port-lifetime-${round}`);
    await action.ready();
    await action.setSettings({clearInputsAfterRun: true,
      clearOutputsAfterRun: true});
    const input = await action.input('duration');
    const control = await action.input('control_events');
    const output = await action.output('woke');
    await input.putChunk({data: Buffer.from(JSON.stringify(
      fails ? 'invalid duration' : '0ms')).toString('base64'),
    metadata: {mimetype: 'application/json'}});
    await input.finalize();
    await control.finalize();
    await action.run();
    if (fails) {
      await assert.rejects(action.wait({timeoutMs: 2000}),
        error => error.code === StatusCode.INVALID_ARGUMENT);
    } else {
      await action.wait({timeoutMs: 2000});
    }
    assert.equal(await runtime.hasNode(output.id), false);
    if (fails) {
      await assert.rejects(output.nextChunk({timeoutMs: 2000}),
        error => error.code === StatusCode.INVALID_ARGUMENT);
    } else {
      assert.ok(await output.nextChunk({timeoutMs: 2000}));
      assert.equal(await output.nextChunk({timeoutMs: 2000}), null);
    }
    await action.release();
    releasedOutputs.push(output);
    assert.equal(await runtime.nodeMapSize(), baseline,
      JSON.stringify(await runtime.nodeMapIds()));
  }
  for (const output of releasedOutputs) {
    await assert.rejects(output.state(),
      error => error.code === StatusCode.NOT_FOUND);
  }
  assert.equal(await runtime.nodeMapSize(), baseline);
  const retainedSnapshotBytes = await snapshotSize();
  assert(retainedSnapshotBytes <= initialSnapshotBytes + 1024,
    `Retired Action stores grew from ${initialSnapshotBytes} to ` +
      `${retainedSnapshotBytes} snapshot bytes`);
  assert.equal((await persisted.nextChunk({timeoutMs: 2000})).data,
    Buffer.from('keep').toString('base64'));
  console.log(`PASS 32 completed Action lifetimes; snapshot bytes ` +
    `${initialSnapshotBytes} -> ${retainedSnapshotBytes} ` +
    `(ceiling ${initialSnapshotBytes + 1024}); live graph data preserved`);
} finally {
  await runtime.dispose();
}
