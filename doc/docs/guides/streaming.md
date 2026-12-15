# Stream data through an AsyncNode

An [`AsyncNode`][a11.nodes.async_node.AsyncNode] is A11's unit of streaming
state: an **ordered** sequence of chunks that one side writes and another reads.
Action inputs and outputs are async nodes. Model tokens, audio frames, decoded
records, progress updates, and ordinary application values all use this same
interface. This guide builds a minimal producer and reader.

All required types are available from the top-level package:

```python
import a11
```

## Create a node

`AsyncNode.create` builds a node and its backing store from a name. By default
the data lives in memory:

```python
node = a11.AsyncNode.create("tokens")
```

## Write to it

`put()` admits a value into a bounded writer and returns its confirmation
future. Await the coroutine once for admission, then await that future when the
backing store must have accepted the value. Attached stream sends are attempted
or queued during the flush, but the confirmation is not an acknowledgement from
the remote reader. That second wait propagates storage and local-transport
**backpressure**:

```python
confirmation = await node.put("A11")
sequence = await confirmation
```

The authoritative writer ends the stream with **`finalize()`**:

```python
await node.put("A11")
await node.put("streams")
await node.finalize("everything")  # mark where the data ends, and seal
```

`finalize()` performs two operations:

- it marks the **end of the data**, so a reader knows the last value is whole.
  `finalize(value)` writes that value as the final one; `finalize()` with no
  value writes an invisible terminator after whatever `put()` already sent.
- it then **closes the store with an OK status and refuses further writes**, and
  tells any attached stream so a peer's copy of the node closes as well.

`finalize()` does not wait for the store. Its writer pump completes the write
and closure asynchronously, allowing a handler to finish after ending its
outputs. Pass `wait=True` to wait for storage, and `close=False` to mark the end
without closing yet.

A value can be anything the node's serialization registry can encode (strings,
dicts, dataclasses, Pydantic models, ...); see
[serialization](../api/data.md). It comes back out as the same type.

## Read it back

Pull one value at a time with `next()` (which returns `None` at end of stream),
or iterate to completion with `async for`:

```python
async for token in node:
    print(token)
```

For a node that carries exactly one whole value — the common shape for a unary
action result — use `consume()`:

```python
result = await node.consume()
```

## Refer to another node

A node can store a `NodeRef` instead of copying another node's chunks. Create
both nodes in one `NodeMap` so the reader can resolve the target:

```python
nodes = a11.NodeMap()
source = nodes.get("source")
destination = nodes.get("destination")

await source.finalize("answer")
await destination.finalize(source.ref(for_node=destination))
assert await destination.consume() == "answer"
```

`source.ref(offset=2, length=3)` selects three fragments starting at sequence
two. Value and chunk reads follow references by default. Raw fragment reads
return the `NodeRef` itself. The raw and value cursors are independent, so
inspecting a stored reference does not consume expanded values. Set
`ChunkStoreReaderOptions(follow_node_refs=False)` before reading to reject
references on the value path while keeping raw inspection available.

In C++, a pending single-fragment logical read starts through the shared raw
chunk-store reader pump. Ordinary byte and object fragments complete through a
continuation without allocating a waiting fiber. Node references continue through
the existing reference traversal; their range, ordering, cancellation and error
semantics remain the same. A later concurrent batch read waits behind an earlier
single read, so the fast path does not reorder cursor advancement.

`ChunkStoreReaderOptions` still controls buffering, reference following and read
limits. A lifetime/control stream that needs no lookahead can set
`num_chunks_to_buffer` to zero. A unary reader can additionally set
`max_chunks_to_read` to one. These are demand controls, not permission to consume
raw fragments where the API requires reference expansion. Concurrent and complex
reference reads can still use cooperative fibers.

## Valueless final markers

A streaming producer usually does not know which token was the last one until it
has already sent it. Then the terminator carries no value of its own:

```python
node = a11.AsyncNode.create("tokens")
for word in ["A11", "streams", "everything"]:
    await node.put(word)
await node.finalize()
```

`async for` and `next()` would stop on the closure alone; the null terminator is
what a `consume()` reader — one expecting a single whole value — needs to know
the value was complete.

Use `abort_with_status(status)` for a failed stream. Readers then receive the
error instead of treating a truncated stream as complete. When an action handler
raises, its outputs are aborted with the corresponding status.

For the rare producer that can say "no more are coming" but cannot say which
chunk was last — a log, say — `close()` is closure without finality.

## Run the complete stream

```python
import asyncio
import a11


async def main() -> None:
    node = a11.AsyncNode.create("tokens")

    for word in ["A11", "streams", "everything"]:
        await node.put(word)
    await node.finalize()

    async for token in node:
        print(token)


asyncio.run(main())
```

Next, [carry a node's data over a network](echo-session.md) with a session.

## Native local objects and byte boundaries

C++ `ChunkObject` values remain immutable shared objects through
`InProcessWireStream`, its receive adapter, and Session admission. A local
receiver can read the typed value without installing or invoking a codec.
`WireStream::PreservesObjects()` identifies this behavior; custom byte
transports retain the default `false` value.

A store writer preserves the original object for local tees and materializes
an independent Chunk copy for each byte destination. A store that persists
bytes also materializes its own copy. Serialization failure is a writer or
transport error; it cannot mutate a previously stored local object. As with
other tee failures, the first failed destination ends that writer's tee batch;
this is not an atomic multicast guarantee.

A writer hands off one stored tee batch before starting its next batch. Slow
encoding or a blocked destination therefore bounds pending tee work and
propagates pressure to its configured admission buffer. The first
batch's confirmations still describe store acceptance, without waiting for its
tees. `WaitForBufferToDrain()` additionally waits for tee handoff. Cancellation
wakes pending admissions even when an earlier tee remains blocked. Producers
must observe the admission awaitable when enqueuing into a bounded writer.

Local admission uses `ApproxBytes()` and message counts rather than encoding
for measurement. Strings include owned capacity and JSON estimates include
nested values, keys, and binary storage. Other C++ value types owning dynamic
storage should provide `A11ApproxBytes(value)` by ADL, or implement
`ChunkObject::ApproxBytes()`. These trusted estimates bound accounting weights,
not exact resident memory. Overflow saturates the message estimate and cannot
wrap a large object into a small admission weight. Byte transports still apply
their encoded message limits and codec errors.

The local transport applies the configured incoming message and byte budgets,
allows one message while the incoming byte buffer is empty, and caps its
outgoing queue at 1,024 messages and 32 MiB of estimated weight, plus one
in-flight message and a terminal marker. It records each queued message's
admitted weight and updates a running total on enqueue, drain and closure;
admitting a new message does not traverse earlier objects. A full outgoing
queue returns `ResourceExhausted`. WireStream retains its public absence of a
global ordering guarantee; node sequence numbers order stream fragments.
Closing or cancelling a stream releases queued object references and wakes
blocked transport work.

`LocalChunkStore::ClearData()` removes payload ownership from a stored entry.
Its returned Future owns the original fragment, while the store retains
metadata and a tombstone. Clearing releases both a structured object's shared
reference and a raw byte string's capacity; it does not encode the object.
Other consumers' copies remain valid. Tombstone and arrival-index bookkeeping
remain until the store itself is released. The local store compresses consecutive
arrival sequences and adjacent cleared slots with equal metadata into ranges.
Historical reads, repeated clears, final-sequence validation and duplicate
detection retain their usual behavior. Sequential streams with repeated metadata
retain constant historical bookkeeping; irregular arrival patterns and distinct
metadata require additional ranges. This compression does not impose a quota on
arbitrary history or release capacity reserved for a previous live-payload peak.
