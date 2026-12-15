import assert from 'node:assert/strict';
import test from 'node:test';
import {ActionSchema,InvalidArgumentException,StatusException,createA11Runtime,
  isStatus,statusFromJson,statusToJson,statusFromUnknown,valueOrThrow} from '../dist/runtime.js';
import {statusFromBridgeFailure} from '../dist/internal/wasm/status_bridge.js';
import {normalizeStatus,A11WasmError} from '../../cpp/a11/wasm/status.mjs';
const need=valueOrThrow;
const details=[{type:'status-payload-fixture',field:'language'}];
const payloads=Object.fromEntries([
  ['type.a11.dev/status-details+json',Buffer.from(JSON.stringify(details)).toString('base64')],
  ['fixture/binary',Buffer.from([0,255,1,128]).toString('base64')],
  ['fixture/empty',''],['__proto__',Buffer.from('opaque').toString('base64')],
]);
const original={code:3,message:'Invalid source value',details,payloads};

test('Status JSON and code-specific exception retain opaque payload bytes',()=>{
  assert.equal(isStatus(original),true);
  assert.deepEqual(statusFromJson(statusToJson(original)),original);
  assert.deepEqual(statusFromUnknown(original),original);
  assert.throws(()=>need(original),error=>{
    assert(error instanceof InvalidArgumentException);
    assert.deepEqual(statusFromUnknown(error),original);
    assert.notEqual(error.status().payloads,original.payloads);
    return true;
  });
  assert.deepEqual(new StatusException(original).status(),original);
});

test('native and typed bridge forwarding retain code details and payloads',()=>{
  const failure={...original,code:14,message:'Connection acquisition failed'};
  assert.deepEqual(normalizeStatus(failure),failure);
  assert.deepEqual(new A11WasmError(failure).status,failure);
  assert.deepEqual(statusFromBridgeFailure({status:failure},'Failed'),failure);
  assert.deepEqual(statusFromBridgeFailure(failure,'Failed'),failure);
});

test('malformed oversized and accessor payload maps are rejected safely',()=>{
  const bad=[[],{'':'YQ=='},{url:1},{url:'%%=='},{url:'a'.repeat(1048580)},
    Object.fromEntries(Array.from({length:65},(_,index)=>['url'+index,''])),
    Object.create({url:'YQ=='})];
  const getter={};Object.defineProperty(getter,'url',{enumerable:true,get(){throw Error('must not read payload getter');}});bad.push(getter);
  const proxy=new Proxy({},{getPrototypeOf(){throw Error('hostile prototype');}});bad.push(proxy);
  for(const payloads of bad){
    const value={...original,payloads};
    assert.equal(isStatus(value),false);
    assert.equal(statusFromJson(value).code,3);
    assert.equal(normalizeStatus(value).code,13);
  }
  assert.equal(isStatus({...original,code:0}),false);
  const nullPrototype=Object.assign(Object.create(null),{'fixture/raw':'AP8BgA=='});
  assert.equal(isStatus({...original,payloads:nullPrototype}),true);
});

test('actual SDK returned thrown and nested Action failures keep original payloads',async()=>{
  const wasm={moduleUrl:new URL('../../cpp/a11/wasm/build/dist/index.mjs',import.meta.url),
    flowRuntimeUrl:new URL('../../cpp/a11/wasm/build/dist/native.mjs',import.meta.url)};
  const runtime=need(await createA11Runtime({wasm}));
  try{
    const returned=new ActionSchema({name:'status-payload-returned'});
    const thrown=new ActionSchema({name:'status-payload-thrown'});
    const nested=new ActionSchema({name:'status-payload-nested'});
    need(await runtime.registerAction(returned,()=>original));
    need(await runtime.registerAction(thrown,()=>need(original)));
    need(await runtime.registerAction(nested,async action=>{
      const child=need(await action.makeNested(returned.name,{propagateIo:false}));
      try{need(await child.run());return await child.wait(5000);}
      finally{await child.release();}
    }));
    for(const schema of [returned,thrown,nested]){
      const action=need(await runtime.createAction(schema));
      try{
        need(await action.run());const status=await action.wait(5000);
        assert.equal(status.code,3,JSON.stringify({action:schema.name,status}));assert.equal(status.message,original.message);
        assert.deepEqual(status.details,details);
        for(const [url,bytes] of Object.entries(payloads))assert.equal(status.payloads?.[url],bytes);
      }finally{await action.release();}
    }
  }finally{need(await runtime.dispose());}
});
