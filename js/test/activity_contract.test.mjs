import assert from 'node:assert/strict';
import test from 'node:test';
import {Action,ActionSchema,ActionPortSchema,Chunk,ChunkMetadata,
  AsyncNode,createA11Runtime,okStatus,valueOrThrow} from '../dist/index.js';
const need=valueOrThrow;
const wasm={moduleUrl:new URL('../../cpp/a11/wasm/build/dist/index.mjs',import.meta.url),
  flowRuntimeUrl:new URL('../../cpp/a11/wasm/build/dist/native.mjs',import.meta.url)};

test('native SDK input presence excludes handler-created omitted ports',async()=>{
  const runtime=need(await createA11Runtime({wasm}));
  try{
    const schema=new ActionSchema({name:'input-presence',inputs:{
      omitted:new ActionPortSchema({name:'omitted',type:'any'}),
      waiting:new ActionPortSchema({name:'waiting',type:'any'})}});
    need(await runtime.registerAction(schema,async action=>{
      assert.equal(need(await action.inputWasSupplied('omitted')),false);
      assert.equal(need(await action.inputWasSupplied('waiting')),true);
      need(await action.getInput('omitted'));
      assert.equal(need(await action.inputWasSupplied('omitted')),false);
      return okStatus();
    }));
    const action=need(await Action.create(schema,{runtime}));
    need(await action.getInput('waiting'));
    need(await action.run());
    need(await action.wait(2000));
  }finally{need(await runtime.dispose());}
});

test('native SDK exclusive reader preserves original chunks',async()=>{
  const runtime=need(await createA11Runtime({wasm}));
  try{
    const node=need(await AsyncNode.create('exclusive-metadata',{runtime}));
    need(await node.setReaderOptions({popChunks:true,preservePoppedMetadata:false,
      followNodeRefs:false,numChunksToBuffer:2,ordered:true}));
    for(let index=0;index<100;index++){
      const chunk=new Chunk({metadata:new ChunkMetadata({mimetype:'text/plain',timestamp:new Date(index)}),
        data:new TextEncoder().encode('original')});
      need(await node.putChunk(chunk));
      const read=need(await node.nextChunk(2000));
      assert.equal(new TextDecoder().decode(read.data),'original');
      assert.equal(read.metadata.mimetype,'text/plain');
    }
    need(await node.finalize());
    assert.equal(need(await node.nextChunk(2000)),null);
  }finally{need(await runtime.dispose());}
});
