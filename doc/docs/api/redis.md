# Redis

The hardened Redis layer drives hiredis on A11's libuv I/O loop(s) and exposes
binary-safe commands, typed operations, trusted Lua scripts, explicit pipelines,
isolated transactions and blocking leases, Pub/Sub subscriptions, and
distributed primitives as native A11 futures and Python awaitables.

Ordinary non-blocking commands multiplex safely over one or more pooled command
connections (`pool_size`, `io_threads`). Pub/Sub runs on a dedicated connection
with reconnect-gap tracking (`reconnect_epoch`). Stateful transactions
(`WATCH`/`MULTI`/`EXEC`) and blocking waits (`BLPOP`/`XREAD BLOCK`) run on
isolated leased connections so they can never block or poison shared command
traffic.

`RedisChunkStore` maps A11's ordered chunks, cursors, and terminal status onto
Redis Streams, hashes, trusted Lua transactions, and Pub/Sub. Persistence and
multi-process access therefore use a widely deployed database and its existing
operational tools. A11 does not add a separate storage service.

Compose a client explicitly into a
[`RedisChunkStore`][a11.stores.redis_chunk_store.RedisChunkStore] when the
application owns connection policy:

```python
from a11.redis import RedisClient
from a11.stores.redis_chunk_store import RedisChunkStore

client = RedisClient({"host": "redis.internal", "port": 6379, "tls": True})
await client.ready()
store = RedisChunkStore("agent-output", client=client)
await store.initialize()
```

Omitting `client` uses the process-global client. The global is created lazily
from the environment and can be replaced for dependency injection with
[`set_default_client`][a11.redis.client.set_default_client]. Existing stores
retain the client they were constructed with; replacing the global affects
only subsequently created stores.

## Configuration and Secret Redaction

`A11_REDIS_URL` configures the base endpoint and accepts both `redis://` and
native TLS `rediss://` URLs:

`redis[s]://[user:password@]host[:port][/database]`

Credentials and hosts may use percent encoding, and IPv6 hosts use brackets.
Individual overrides such as timeouts, client name, and TLS CA/mTLS files also
apply when `A11_REDIS_URL` is set.

| Variable | Default | Meaning |
| --- | --- | --- |
| `A11_REDIS_URL` | unset | Complete `redis://` or `rediss://` URL. |
| `A11_REDIS_HOST` | `127.0.0.1` | Redis host or routing endpoint. |
| `A11_REDIS_PORT` | `6379` | TCP port. |
| `A11_REDIS_USERNAME` | empty | ACL username. |
| `A11_REDIS_PASSWORD` | empty | Password, with or without an ACL username. |
| `A11_REDIS_DB` | `0` | Logical database selected on connections (`0` in Cluster mode). |
| `A11_REDIS_CLIENT_NAME` | `a11` | Base name reported by `CLIENT SETNAME`. |
| `A11_REDIS_CONNECT_TIMEOUT_MS` | `10000` | Finite connection timeout in milliseconds. |
| `A11_REDIS_COMMAND_TIMEOUT_MS` | `10000` | Default per-command and subscription-ack timeout. |
| `A11_REDIS_TLS` | `false` | Enable native TLS (`true` automatically for `rediss://`). |
| `A11_REDIS_TLS_VERIFY_PEER` | `true` | Verify server certificate chain and hostname/IP SAN. |
| `A11_REDIS_TLS_CA_FILE` | empty | PEM CA bundle file for peer verification. |
| `A11_REDIS_TLS_CA_PATH` | empty | OpenSSL CA directory for peer verification. |
| `A11_REDIS_TLS_CLIENT_CERT_FILE` | empty | Client certificate PEM file for mTLS. |
| `A11_REDIS_TLS_CLIENT_KEY_FILE` | empty | Client private key PEM file for mTLS. |
| `A11_REDIS_TLS_SERVER_NAME` | empty | Optional SNI / SAN override for TLS verification. |

Chunk-store layout has two additional settings:

| Variable | Default | Meaning |
| --- | --- | --- |
| `A11_REDIS_CHUNK_STORE_KEY_PREFIX` | `a11:` | Prefix placed before each per-node hash tag. Braces are rejected. |
| `A11_REDIS_CHUNK_STORE_INLINE_DATA_THRESHOLD_BYTES` | `262144` | Raw `Chunk.data` size above which the encoded chunk is stored in the blob hash. |

An explicit `RedisClientOptions` or `RedisChunkStoreOptions` object takes the
place of its corresponding environment configuration.

### Secret redaction

`RedisClientOptions` marks `password` as a secret field:

- `repr(options)`, `str(options)`, `options.model_dump()`, and
  `options.debug_string()` redact any non-empty `password` to `"***"`.
- URL parsing errors from `RedisClientOptions.from_url(...)` never echo
  embedded credentials.
- `options.model_copy()`, `copy.copy(options)`, and `copy.deepcopy(options)`
  read raw native attributes directly so the real `password` is preserved
  across copies and equality comparisons (`copied == options`).

### Native TLS and mTLS

Native OpenSSL TLS is enabled by `rediss://` URLs or `tls=True` on
`RedisClientOptions`. Connections with `tls=True` are **never** silently
downgraded to plaintext.

```python
from a11.redis import RedisClient, RedisClientOptions

options = RedisClientOptions.from_url("rediss://redis.internal:6380/0")
options.tls_ca_file = "/etc/ssl/certs/redis-ca.pem"
options.tls_client_cert_file = "/etc/ssl/certs/client.pem"
options.tls_client_key_file = "/etc/ssl/private/client.key"
options.tls_server_name = "redis.internal"  # Optional SNI / IP SAN override

client = RedisClient(options)
await client.ready()
```

Peer certificate verification (`tls_verify_peer=True`) is enabled by default
and verifies both the certificate chain and hostname or IP SAN against
`tls_server_name` (or `host`). Only disable `tls_verify_peer` for isolated
local testing.

### Cluster routing and concurrency scaling

- **Cluster routing**: set `enable_cluster=True` (with `database=0`) to enable
  CRC16 slot routing and automatic `MOVED` / `ASK` redirect handling up to
  `max_redirects` (default `5`). Use `RedisNamespace.make_tagged_key(...)` and
  `RedisHashTag` so multi-key commands and Lua scripts stay in one hash slot.
- **Connection pooling & sharded I/O**: scale throughput with `pool_size`
  (multiplexed command connections) and `io_threads` (sharded libuv I/O loops),
  while bounding isolated pools with `max_transaction_connections` and
  `max_blocking_connections`.
- **Admission & reply bounds**: `max_pending_commands`, `max_pending_bytes`,
  `max_reply_bytes`, `max_pipeline_size`, and
  `max_pending_subscription_callbacks` protect process memory under overload.
- **RESP3 & reconnection**: enable `resp3=True` to negotiate `HELLO 3`, and
  tune `auto_reconnect`, `reconnect_initial_delay`, and `reconnect_max_delay`.

## Typed Commands, Keys, and Namespaces

Prefer typed helpers over assembling raw command lists:

```python
from a11 import timing
from a11.redis import RedisClient, RedisHashTag, RedisNamespace, key_slot

ns = RedisNamespace("myapp:")
tag = RedisHashTag("tenant:42")
profile_key = ns.make_tagged_key(tag, "profile")
counter_key = ns.make_tagged_key(tag, "visits")
assert key_slot(profile_key) == key_slot(counter_key)

async with RedisClient() as client:
    res = await client.set(profile_key, b"payload", ttl=timing.Duration.seconds(60), nx=True)
    assert res.applied
    raw = await client.get(profile_key)      # bytes | None (b"" != None)
    visits = await client.increment(counter_key, 1)
    await client.hset(ns.make_key(["meta", "42"]), "role", "admin")
    await client.sadd(ns.make_key("tags"), ["alpha", "beta"])
    await client.zadd(ns.make_key("scores"), 10.5, "alice")
    await client.xadd(ns.make_key("events"), {"kind": "login"})
    await client.lpush(ns.make_key("queue"), b"job-1")
    await client.delete([profile_key, counter_key])
```

`RedisNamespace` rejects `{` and `}` inside prefixes and key segments so
untrusted user input cannot override Redis Cluster hash tags.

## Trusted Lua Scripts (`EVALSHA` + `NOSCRIPT` Fallback)

Use [`RedisTrustedScript`][a11.redis.client.RedisTrustedScript] (or a sealed
[`RedisApprovedScriptRegistry`][a11.redis.client.RedisApprovedScriptRegistry])
to precompute the SHA-1 digest and run via `EVALSHA` with automatic `NOSCRIPT`
-> `EVAL` fallback:

```python
from a11.redis import RedisApprovedScriptRegistry, RedisTrustedScript

registry = RedisApprovedScriptRegistry()
registry.register(
    "compare_and_delete",
    "if redis.call('GET', KEYS[1]) == ARGV[1] then return redis.call('DEL', KEYS[1]) end return 0",
    expected_key_count=1,
)
registry.seal()

script = registry.lookup("compare_and_delete")
reply = await client.execute_script(script, [lock_key], [owner_token])
```

For quick ad-hoc vetted scripts, `RedisTrustedScript.from_source(source)` builds
an immutable descriptor directly, and `client.eval_sha_with_fallback(...)` is
preserved for compatibility.

## Explicit Pipelines

Batch non-blocking commands into one loop submission and socket write flush
with [`RedisPipeline`][a11.redis.client.RedisPipeline]. Pipelines do **not**
imply atomicity; `execute_pipeline` returns one independent `RedisReply | Status`
per queued command in order:

```python
pipe = (
    client.pipeline()
    .add_set("k:1", b"v1")
    .add_get("k:1")
    .add_del("k:1")
)
outcomes = await client.execute_pipeline(pipe)
```

## Isolated Transactions and Blocking Leases

The shared multiplexed command connection enforces a safety policy: commands
that mutate connection state (`MULTI`, `EXEC`, `DISCARD`, `WATCH`, `SELECT`,
`AUTH`, `SUBSCRIBE`, `CLIENT SETNAME`) or block the connection (`BLPOP`,
`BRPOP`, `XREAD BLOCK`, `WAIT`) are rejected on `client.command(...)`.

Use isolated connection leases instead:

```python
# Isolated WATCH / MULTI / EXEC transaction
async with client.transaction() as tx:
    await tx.watch(balance_key)
    current = int((await tx.command(["GET", balance_key])).as_bytes())
    await tx.multi()
    await tx.queue(["SET", balance_key, str(current + 10)])
    exec_result = await tx.exec()
    if exec_result.aborted:
        # WATCHed key changed concurrently; retry or handle conflict
        ...
```

`exec_result.results` preserves exact per-command outcomes: each element is a
`RedisReply` on success or a `Status` when a nested command failed inside
`EXEC` (for example `WRONGTYPE`).

```python
# Isolated blocking wait (never blocks concurrent client.get / client.set calls)
async with client.blocking_lease() as lease:
    reply = await lease.command(["BLPOP", queue_key, "2"])
```

Both `async with client.transaction()` and `async with client.blocking_lease()`
asynchronously release the pinned connection on exit without blocking.

## Pub/Sub, Payload Callbacks, and Reconnect Gaps

Subscribe to literal channels via `client.subscribe(...)` or glob patterns via
`client.psubscribe(...)`. Both support:

- **Generation waits**: `await subscription.wait(gen, deadline)` for lock-free
  invalidation wake-ups without message buffering.
- **Bounded payload delivery**: pass `on_message=callback` (invoked with
  binary-safe `bytes` payloads).
- **Reconnect gap detection**: monitor `subscription.reconnect_epoch`; whenever
  the Pub/Sub connection drops and re-subscribes, `reconnect_epoch` increments
  and generation advances so consumers know to re-read authoritative state.
- **Long-lived waits**: `command_timeout` applies only to the initial
  subscribe acknowledgement, never to subsequent Pub/Sub message delivery or
  long-running `subscription.wait(...)` calls.

```python
received: list[bytes] = []
sub = await client.subscribe("events:orders", on_message=received.append)
epoch = sub.reconnect_epoch
gen = sub.generation
await client.publish("events:orders", b"order-123")
gen = await sub.wait(gen, timing.now() + timing.Duration.seconds(5))
if sub.reconnect_epoch != epoch:
    # Re-sync authoritative state after a Pub/Sub disconnect gap
    ...
```

## Distributed Primitives

Higher-level primitives built over `RedisTrustedScript` and isolated leases
are exposed directly from `a11.redis`:

- [`DistributedLease`][a11.redis.client.DistributedLease]: atomic owner-checked
  lease returning monotonic `fencing_token` values (`LeaseToken`).
- [`DistributedSemaphore`][a11.redis.client.DistributedSemaphore]: bounded
  owner-checked permit semaphore backed by a sorted set using Redis `TIME`.
- [`GcraRateLimiter`][a11.redis.client.GcraRateLimiter]: atomic GCRA rate
  limiter using Redis server `TIME` and returning `RateLimitDecision`.
- [`IdempotencyStore`][a11.redis.client.IdempotencyStore]: atomic
  claim / complete / conflict-detection store with bounded TTL retention.
- [`TypedCache`][a11.redis.client.TypedCache]: namespaced cache with local
  asyncio single-flight request coalescing (`get_or_load`) and optional
  Pub/Sub invalidation.

## Outcomes, Dispatch State, and Metrics

- A command's effective deadline is the earlier of its explicit absolute
  `deadline` and `options.command_timeout`. Requests whose deadline has already
  elapsed fail immediately before socket handoff.
- Use [`redis_dispatch_state`][a11.redis.client.redis_dispatch_state] on a
  `Status` or `StatusException` to distinguish `NOT_SUBMITTED` and
  `REJECTED_BEFORE_EXECUTION` from `SUBMITTED_OUTCOME_UNKNOWN` and `COMPLETED`.
- Call `client.metrics()` to inspect bounded-cardinality counters
  ([`RedisClientMetrics`][a11.redis.client.RedisClientMetrics]) including
  admitted/completed/failed commands, policy rejections, timeouts by phase,
  script misses, redirects, reconnects, and Pub/Sub gaps.

## Migrating from Raw `command(...)`

| Legacy pattern | Hardened replacement |
| --- | --- |
| `await client.command(["GET", k])` | `await client.get(k)` (returns `bytes \| None`) |
| `await client.command(["SET", k, v, "PX", "5000", "NX"])` | `await client.set(k, v, ttl=Duration.seconds(5), nx=True)` |
| `await client.command(["MULTI"])` / `["EXEC"]` | `async with client.transaction() as tx:` |
| `await client.command(["BLPOP", k, "5"])` | `async with client.blocking_lease() as lease:` |
| `await client.eval(lua, keys, args)` | `await client.execute_script(RedisTrustedScript.from_source(lua), keys, args)` |
| Many sequential `await client.command(...)` | `await client.execute_pipeline(client.pipeline()...)` |
| Unrecognized Redis module command | Set `allow_unsafe_raw_commands=True` and call `await client.explicit_unsafe_command(...)` |

## Shared Node Identity and Chunk-Store Layout

`AsyncNode` objects remain local to their processes. Two nodes share Redis
data when their `RedisChunkStore` instances resolve to the same node ID and key
prefix in the same Redis deployment. One process can append while another
follows or replays the ordered records.

Finality and closure are stored state. Finalizing a Redis-backed node seals
that named stream for every process, including readers that attach later. Use a
new node ID or key prefix for an independent run.

For node ID `agent-output`, the default base is
`a11:{chunk-store:agent-output}`. A store owns six names under that base:

| Suffix | Redis role |
| --- | --- |
| `:metadata` | Hash with ID, closure status, final sequence, size, cursors, and revision. |
| `:stream` | Redis Stream containing ordered chunk records and control history. |
| `:sequences` | Sequence-to-stream-entry index. |
| `:arrivals` | Arrival-order-to-sequence index. |
| `:blobs` | Encoded chunks whose raw data exceeds the inline threshold. |
| `:events` | Pub/Sub invalidation channel used by responsive getters. |

`Put`, `PutMany`, closure, and data clearing each run as one trusted Lua
state-machine operation (`EVALSHA` with automatic `NOSCRIPT` fallback).
Validation happens before mutation, so a rejected batch cannot leave partial
indexes, blobs, metadata, or stream entries. Getters perform an atomic lookup,
subscribe only if they must wait, and then recheck after the subscription
acknowledgement; long waits honour the caller's explicit deadline independently
of `command_timeout`.

## API Reference

::: a11.redis.client.RedisClient

::: a11.redis.client.RedisClientOptions

::: a11.redis.client.RedisClientMetrics

::: a11.redis.client.RedisReply

::: a11.redis.client.RedisReplyType

::: a11.redis.client.RedisDispatchState

::: a11.redis.client.redis_dispatch_state

::: a11.redis.client.RedisSetResult

::: a11.redis.client.RedisNamespace

::: a11.redis.client.RedisHashTag

::: a11.redis.client.key_slot

::: a11.redis.client.RedisTrustedScript

::: a11.redis.client.RedisApprovedScriptRegistry

::: a11.redis.client.RedisPipeline

::: a11.redis.client.RedisTransaction

::: a11.redis.client.RedisExecResult

::: a11.redis.client.RedisBlockingLease

::: a11.redis.client.RedisSubscription

::: a11.redis.client.DistributedLease

::: a11.redis.client.DistributedSemaphore

::: a11.redis.client.GcraRateLimiter

::: a11.redis.client.IdempotencyStore

::: a11.redis.client.TypedCache

::: a11.redis.client.default_client

::: a11.redis.client.set_default_client

::: a11.redis.client.reset_default_client
