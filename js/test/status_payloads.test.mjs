import assert from 'node:assert/strict';
import test from 'node:test';
import {
  ActionSchema, InvalidArgumentException, StatusException, createA11Runtime,
  decodeStatus, isStatus, packStatus, statusFromJson, statusToJson,
  statusFromUnknown, valueOrThrow,
} from '../dist/index.js';
import {statusFromBridgeFailure} from '../dist/internal/wasm/status_bridge.js';
import {normalizeStatus, A11WasmError} from '../../cpp/a11/wasm/status.mjs';

const need = valueOrThrow;
const opaque = (type_url, value) => ({type: 'a11.status.payload', type_url, value});
const details = [
  {type: 'status-payload-fixture', field: 'language'},
  opaque('__proto__', Buffer.from('opaque').toString('base64')),
  opaque('fixture/binary', Buffer.from([0, 255, 1, 128]).toString('base64')),
  opaque('fixture/empty', ''),
];
const original = {code: 3, message: 'Invalid source value', details};

test('Status JSON and code-specific exceptions retain attachments in details', () => {
  assert.equal(isStatus(original), true);
  assert.deepEqual(statusFromJson(statusToJson(original)), original);
  assert.deepEqual(Object.keys(statusToJson(original)).sort(), ['code', 'details', 'message']);
  assert.deepEqual(statusFromUnknown(original), original);
  assert.throws(() => need(original), error => {
    assert(error instanceof InvalidArgumentException);
    assert.deepEqual(statusFromUnknown(error), original);
    return true;
  });
  assert.deepEqual(new StatusException(original).status(), original);
});

test('native and typed bridge forwarding retain the same detail objects', () => {
  const failure = {...original, code: 14, message: 'Connection acquisition failed'};
  assert.deepEqual(normalizeStatus(failure), failure);
  assert.deepEqual(new A11WasmError(failure).status, failure);
  assert.deepEqual(statusFromBridgeFailure({status: failure}, 'Failed'), failure);
  assert.deepEqual(statusFromBridgeFailure(failure, 'Failed'), failure);
});

test('malformed oversized duplicate and accessor attachments are rejected safely', () => {
  const getter = {type: 'a11.status.payload', type_url: 'url'};
  Object.defineProperty(getter, 'value', {enumerable: true,
    get() { throw Error('must not read attachment getter'); }});
  const hostile = new Proxy({}, {getOwnPropertyDescriptor() { throw Error('hostile'); },
    ownKeys() { throw Error('hostile'); }});
  const bad = [
    [opaque('', 'YQ==')], [opaque('url', 1)], [opaque('url', '%%==')],
    [opaque('url', 'AB==')], [opaque('url', 'a'.repeat(1048580))],
    Array.from({length: 65}, (_, index) => opaque('url' + index, '')),
    [opaque('url', ''), opaque('url', '')], [getter], [hostile],
    [opaque('\ud800', '')],
  ];
  for (const details of bad) {
    const value = {...original, details};
    assert.equal(isStatus(value), false);
    assert.equal(statusFromJson(value).code, 3);
    assert.equal(normalizeStatus(value).code, 13);
  }
  assert.equal(isStatus({...original, code: 0}), false);
  assert.equal(isStatus({...original, payloads: {old: 'YQ=='}}), false);
  const nullPrototype = Object.assign(Object.create(null), opaque('fixture/raw', 'AP8BgA=='));
  assert.equal(isStatus({...original, details: [nullPrototype]}), true);
  assert.equal(isStatus({code: 3, message: 'extensible',
    details: [{type: 'application-specific', value: {anything: true}}]}), true);
});

test('actual SDK returned thrown nested and terminal statuses preserve attachments', async () => {
  const wasm = {
    moduleUrl: new URL('../../cpp/a11/wasm/build/dist/index.mjs', import.meta.url),
    flowRuntimeUrl: new URL('../../cpp/a11/wasm/build/dist/native.mjs', import.meta.url),
  };
  const runtime = need(await createA11Runtime({wasm}));
  try {
    assert.deepEqual(decodeStatus(need(packStatus(original))), {status: original});
    const returned = new ActionSchema({name: 'status-payload-returned'});
    const thrown = new ActionSchema({name: 'status-payload-thrown'});
    const nested = new ActionSchema({name: 'status-payload-nested'});
    need(await runtime.registerAction(returned, () => original));
    need(await runtime.registerAction(thrown, () => need(original)));
    need(await runtime.registerAction(nested, async action => {
      const child = need(await action.makeNested(returned.name, {propagateIo: false}));
      try { need(await child.run()); return await child.wait(5000); }
      finally { await child.release(); }
    }));
    for (const schema of [returned, thrown, nested]) {
      const action = need(await runtime.createAction(schema));
      try {
        need(await action.run());
        const status = await action.wait(5000);
        assert.deepEqual(status, original, schema.name);
      } finally { need(await action.release()); }
    }
  } finally { need(await runtime.dispose()); }
});
