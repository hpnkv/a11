# Copyright 2026 The A11 Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""A hardened, binary-safe, fiber-aware Redis client with asyncio methods.

`RedisClient` runs hiredis on A11's shared libuv loop(s). Commands return
asyncio awaitables at the Python boundary while remaining A11 futures in C++,
so the same client can be composed into a
[RedisChunkStore][a11.stores.redis_chunk_store.RedisChunkStore] or reused for
application-specific Redis work. Transactions (`WATCH`/`MULTI`/`EXEC`) and
blocking commands (`BLPOP`/`XREAD BLOCK`) run on isolated leased connections so
they never interfere with multiplexed commands. Pub/Sub subscriptions support
both broadcast generation waits with reconnect-gap detection and bounded
payload callbacks.
"""

from __future__ import annotations

import asyncio
import typing
from collections.abc import Awaitable, Callable, Mapping, Sequence
from typing import Any, Self

from a11 import _native, timing
from a11._native import (
    RedisApprovedScriptRegistry,
    RedisBlockingLease,
    RedisClient,
    RedisClientMetrics,
    RedisClientOptions,
    RedisDispatchState,
    RedisDistributedLease,
    RedisDistributedSemaphore,
    RedisExecResult,
    RedisGcraRateLimiter,
    RedisHashTag,
    RedisIdempotencyOutcome,
    RedisIdempotencyStatus,
    RedisIdempotencyStore,
    RedisLeaseToken,
    RedisNamespace,
    RedisPipeline,
    RedisRateLimitDecision,
    RedisReplayPolicy,
    RedisReply,
    RedisReplyType,
    RedisScriptProvenance,
    RedisSetResult,
    RedisSubscription,
    RedisTransaction,
    RedisTrustedScript,
    key_slot,
    redis_dispatch_state,
)
from a11._native_options import install_native_options
from a11._native_protocol import attach_protocol
from a11.status import Status, StatusCode

install_native_options(
    RedisClientOptions,
    {
        "host": (str, "127.0.0.1"),
        "port": (int, 6379),
        "username": (str, ""),
        "password": (str, ""),
        "database": (int, 0),
        "client_name": (str, "a11"),
        "tls": (bool, False),
        "tls_verify_peer": (bool, True),
        "tls_ca_file": (str, ""),
        "tls_ca_path": (str, ""),
        "tls_client_cert_file": (str, ""),
        "tls_client_key_file": (str, ""),
        "tls_server_name": (str, ""),
        "connect_timeout": (timing.Duration, timing.Duration.seconds(10)),
        "command_timeout": (timing.Duration, timing.Duration.seconds(10)),
        "auto_reconnect": (bool, True),
        "reconnect_initial_delay": (
            timing.Duration,
            timing.Duration.milliseconds(50),
        ),
        "reconnect_max_delay": (timing.Duration, timing.Duration.seconds(5)),
        "resp3": (bool, False),
        "enable_cluster": (bool, False),
        "max_redirects": (int, 5),
        "pool_size": (int, 1),
        "io_threads": (int, 1),
        "max_blocking_connections": (int, 8),
        "max_transaction_connections": (int, 16),
        "max_pending_commands": (int, 16384),
        "max_pending_bytes": (int, 64 * 1024 * 1024),
        "max_reply_bytes": (int, 64 * 1024 * 1024),
        "max_pipeline_size": (int, 4096),
        "max_pending_subscription_callbacks": (int, 4096),
        "allow_unsafe_raw_commands": (bool, False),
    },
    secret_fields=frozenset({"password"}),
)

_native_default_client = _native.default_redis_client
_native_set_default_client = _native.set_default_redis_client
_native_reset_default_client = _native.reset_default_redis_client

_native_init = RedisClient.__init__
_native_ready = RedisClient.ready
_native_command = RedisClient.command
_native_explicit_unsafe_command = RedisClient.explicit_unsafe_command
_native_eval = RedisClient.eval
_native_eval_sha = RedisClient.eval_sha
_native_eval_sha_with_fallback = RedisClient.eval_sha_with_fallback
_native_execute_script = RedisClient.execute_script
_native_execute_pipeline = RedisClient.execute_pipeline
_native_begin_transaction = RedisClient.begin_transaction
_native_acquire_blocking = RedisClient.acquire_blocking
_native_subscribe = RedisClient.subscribe
_native_psubscribe = RedisClient.psubscribe
_native_get = RedisClient.get
_native_set = RedisClient.set
_native_delete = RedisClient.delete
_native_increment = RedisClient.increment
_native_publish = RedisClient.publish
_native_ping = RedisClient.ping
_native_hget = RedisClient.hget
_native_hset = RedisClient.hset
_native_sadd = RedisClient.sadd
_native_smembers = RedisClient.smembers
_native_zadd = RedisClient.zadd
_native_zrange = RedisClient.zrange
_native_xadd = RedisClient.xadd
_native_lpush = RedisClient.lpush
_native_rpush = RedisClient.rpush

_native_wait = RedisSubscription.wait

_native_tx_watch = RedisTransaction.watch
_native_tx_unwatch = RedisTransaction.unwatch
_native_tx_command = RedisTransaction.command
_native_tx_multi = RedisTransaction.multi
_native_tx_queue = RedisTransaction.queue
_native_tx_exec = RedisTransaction.exec
_native_tx_discard = RedisTransaction.discard

_native_blocking_command = RedisBlockingLease.command

_native_lease_try_acquire = RedisDistributedLease.try_acquire
_native_lease_renew = RedisDistributedLease.renew
_native_lease_release = RedisDistributedLease.release

_native_sem_try_acquire = RedisDistributedSemaphore.try_acquire
_native_sem_renew = RedisDistributedSemaphore.renew
_native_sem_release = RedisDistributedSemaphore.release

_native_gcra_check = RedisGcraRateLimiter.check

_native_idem_try_claim = RedisIdempotencyStore.try_claim
_native_idem_complete = RedisIdempotencyStore.complete
_native_idem_release_claim = RedisIdempotencyStore.release_claim

_MAX_UINT64 = (1 << 64) - 1


def _unsigned(value: object, name: str) -> int:
    if (
        not isinstance(value, int)
        or isinstance(value, bool)
        or value < 0
        or value > _MAX_UINT64
    ):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message=f"{name} must be an integer between 0 and {_MAX_UINT64}.",
        ).to_exception()
    return value


def default_client() -> RedisClient:
    """Return the process-global environment-configured Redis client."""
    return _native_default_client()


def set_default_client(client: RedisClient) -> None:
    """Replace the process-global client used by new Redis chunk stores."""
    if not isinstance(client, RedisClient):
        raise Status(
            code=StatusCode.INVALID_ARGUMENT,
            message="client must be a RedisClient.",
        ).to_exception()
    _native_set_default_client(client)


def reset_default_client() -> None:
    """Clear the process-global client so the environment is read again."""
    _native_reset_default_client()


class _RedisTransactionContext:
    """Async context manager acquiring and releasing an isolated transaction."""

    __slots__ = ("_client", "_deadline", "_tx")

    def __init__(
        self,
        client: RedisClient,
        deadline: timing.Time | None = None,
    ) -> None:
        self._client = client
        self._deadline = deadline
        self._tx: RedisTransaction | None = None

    async def __aenter__(self) -> RedisTransaction:
        self._tx = await self._client.begin_transaction(self._deadline)
        return self._tx

    async def __aexit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        del exc_type, exc, tb
        if self._tx is not None:
            self._tx.release()
            self._tx = None


class _RedisBlockingLeaseContext:
    """Async context manager acquiring and releasing a blocking connection."""

    __slots__ = ("_client", "_deadline", "_lease")

    def __init__(
        self,
        client: RedisClient,
        deadline: timing.Time | None = None,
    ) -> None:
        self._client = client
        self._deadline = deadline
        self._lease: RedisBlockingLease | None = None

    async def __aenter__(self) -> RedisBlockingLease:
        self._lease = await self._client.acquire_blocking(self._deadline)
        return self._lease

    async def __aexit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        del exc_type, exc, tb
        if self._lease is not None:
            self._lease.release()
            self._lease = None


class _RedisClientProtocol:
    """Typed asyncio protocol over the native A11-future methods."""

    def __init__(
        self,
        options: RedisClientOptions | dict[str, Any] | None = None,
    ) -> None:
        """Begin connecting with validated native options.

        A plain mapping is validated into the same bound options object used
        by C++, rather than creating a second Python configuration model.
        """
        if options is None:
            options = RedisClientOptions()
        elif not isinstance(options, RedisClientOptions):
            options = RedisClientOptions.model_validate(options)
        _native_init(self, options)

    @staticmethod
    def create(
        options: RedisClientOptions | dict[str, Any] | None = None,
    ) -> RedisClient:
        """Create a client and begin connecting without blocking."""
        return RedisClient(options)

    async def ready(self) -> None:
        """Wait until command and Pub/Sub connections are initialized."""
        await _native_ready(self)

    async def command(
        self,
        parts: Sequence[str | bytes | bytearray | memoryview],
        deadline: timing.Time | None = None,
    ) -> RedisReply:
        """Execute one binary-safe Redis command subject to safety policy."""
        return await _native_command(self, parts, deadline)

    async def explicit_unsafe_command(
        self,
        parts: Sequence[str | bytes | bytearray | memoryview],
        deadline: timing.Time | None = None,
        target_slot: int | None = None,
    ) -> RedisReply:
        """Execute an unrecognized/module command when explicitly enabled."""
        return await _native_explicit_unsafe_command(
            self, parts, deadline, target_slot
        )

    async def eval(
        self,
        script: str | bytes,
        keys: Sequence[str | bytes],
        arguments: Sequence[str | bytes | bytearray | memoryview] = (),
        deadline: timing.Time | None = None,
    ) -> RedisReply:
        """Execute Lua with every cluster-sensitive key declared."""
        return await _native_eval(self, script, keys, arguments, deadline)

    async def eval_sha(
        self,
        sha1: str | bytes,
        keys: Sequence[str | bytes],
        arguments: Sequence[str | bytes | bytearray | memoryview] = (),
        deadline: timing.Time | None = None,
    ) -> RedisReply:
        """Execute a cached Lua script by its SHA-1 digest."""
        return await _native_eval_sha(self, sha1, keys, arguments, deadline)

    async def eval_sha_with_fallback(
        self,
        script: RedisTrustedScript | str | bytes,
        keys: Sequence[str | bytes],
        arguments: Sequence[str | bytes | bytearray | memoryview] = (),
        deadline: timing.Time | None = None,
    ) -> RedisReply:
        """Execute via EVALSHA with automatic NOSCRIPT -> EVAL fallback."""
        return await _native_eval_sha_with_fallback(
            self, script, keys, arguments, deadline
        )

    async def execute_script(
        self,
        script: RedisTrustedScript,
        keys: Sequence[str | bytes],
        arguments: Sequence[str | bytes | bytearray | memoryview] = (),
        deadline: timing.Time | None = None,
    ) -> RedisReply:
        """Execute a `RedisTrustedScript` with automatic NOSCRIPT fallback."""
        return await _native_execute_script(
            self, script, keys, arguments, deadline
        )

    def pipeline(self) -> RedisPipeline:
        """Create a new empty `RedisPipeline` batch."""
        return RedisPipeline()

    async def execute_pipeline(
        self,
        pipeline: RedisPipeline,
        deadline: timing.Time | None = None,
    ) -> list[RedisReply | Status]:
        """Flush a pipeline and return one `RedisReply` or `Status` per item."""
        return await _native_execute_pipeline(self, pipeline, deadline)

    async def begin_transaction(
        self,
        deadline: timing.Time | None = None,
    ) -> RedisTransaction:
        """Lease a dedicated connection for `WATCH`/`MULTI`/`EXEC`."""
        return await _native_begin_transaction(self, deadline)

    def transaction(
        self,
        deadline: timing.Time | None = None,
    ) -> typing.AsyncContextManager[RedisTransaction]:
        """Async context manager leasing a dedicated transaction connection."""
        return _RedisTransactionContext(self, deadline)

    async def acquire_blocking(
        self,
        deadline: timing.Time | None = None,
    ) -> RedisBlockingLease:
        """Lease a dedicated connection for blocking commands."""
        return await _native_acquire_blocking(self, deadline)

    def blocking_lease(
        self,
        deadline: timing.Time | None = None,
    ) -> typing.AsyncContextManager[RedisBlockingLease]:
        """Async context manager leasing a dedicated blocking connection."""
        return _RedisBlockingLeaseContext(self, deadline)

    async def subscribe(
        self,
        channel: str | bytes,
        on_message: Callable[[bytes], Any] | timing.Time | None = None,
        deadline: timing.Time | None = None,
    ) -> RedisSubscription:
        """Subscribe to a literal channel and wait for acknowledgement."""
        return await _native_subscribe(self, channel, on_message, deadline)

    async def psubscribe(
        self,
        pattern: str | bytes,
        on_message: Callable[[bytes], Any] | timing.Time | None = None,
        deadline: timing.Time | None = None,
    ) -> RedisSubscription:
        """Subscribe to a glob pattern via `PSUBSCRIBE`."""
        return await _native_psubscribe(self, pattern, on_message, deadline)

    async def get(
        self,
        key: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> bytes | None:
        """Execute `GET key`, returning bytes or ``None`` when missing."""
        return await _native_get(self, key, deadline)

    async def set(
        self,
        key: str | bytes | bytearray | memoryview,
        value: str | bytes | bytearray | memoryview,
        *,
        ttl: timing.Duration | None = None,
        expire_at: timing.Time | None = None,
        nx: bool = False,
        xx: bool = False,
        keep_ttl: bool = False,
        get_old: bool = False,
        deadline: timing.Time | None = None,
    ) -> RedisSetResult:
        """Execute `SET key value` with optional expiry and NX/XX flags."""
        return await _native_set(
            self,
            key,
            value,
            ttl,
            expire_at,
            nx,
            xx,
            keep_ttl,
            get_old,
            deadline,
        )

    async def delete(
        self,
        keys: (
            str
            | bytes
            | bytearray
            | memoryview
            | Sequence[str | bytes | bytearray | memoryview]
        ),
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `DEL` for one key or a sequence of keys."""
        return await _native_delete(self, keys, deadline)

    async def increment(
        self,
        key: str | bytes | bytearray | memoryview,
        delta: int = 1,
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `INCRBY key delta`."""
        return await _native_increment(self, key, delta, deadline)

    async def incr(
        self,
        key: str | bytes | bytearray | memoryview,
        delta: int = 1,
        deadline: timing.Time | None = None,
    ) -> int:
        """Alias for `increment`."""
        return await _native_increment(self, key, delta, deadline)

    async def publish(
        self,
        channel: str | bytes | bytearray | memoryview,
        payload: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `PUBLISH channel payload`."""
        return await _native_publish(self, channel, payload, deadline)

    async def ping(
        self,
        deadline: timing.Time | None = None,
    ) -> str:
        """Execute `PING`."""
        return await _native_ping(self, deadline)

    async def hget(
        self,
        key: str | bytes | bytearray | memoryview,
        field: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> bytes | None:
        """Execute `HGET key field`, returning bytes or ``None``."""
        return await _native_hget(self, key, field, deadline)

    async def hset(
        self,
        key: str | bytes | bytearray | memoryview,
        field: str | bytes | bytearray | memoryview,
        value: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `HSET key field value`."""
        return await _native_hset(self, key, field, value, deadline)

    async def sadd(
        self,
        key: str | bytes | bytearray | memoryview,
        member: (
            str
            | bytes
            | bytearray
            | memoryview
            | Sequence[str | bytes | bytearray | memoryview]
        ),
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `SADD key member(s)`."""
        return await _native_sadd(self, key, member, deadline)

    async def smembers(
        self,
        key: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> list[bytes]:
        """Execute `SMEMBERS key`."""
        return await _native_smembers(self, key, deadline)

    async def zadd(
        self,
        key: str | bytes | bytearray | memoryview,
        score: float,
        member: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `ZADD key score member`."""
        return await _native_zadd(self, key, score, member, deadline)

    async def zrange(
        self,
        key: str | bytes | bytearray | memoryview,
        start: int,
        stop: int,
        deadline: timing.Time | None = None,
    ) -> list[bytes]:
        """Execute `ZRANGE key start stop`."""
        return await _native_zrange(self, key, start, stop, deadline)

    async def xadd(
        self,
        key: str | bytes | bytearray | memoryview,
        fields: (
            Mapping[
                str | bytes | bytearray | memoryview,
                str | bytes | bytearray | memoryview,
            ]
            | Sequence[
                tuple[
                    str | bytes | bytearray | memoryview,
                    str | bytes | bytearray | memoryview,
                ]
            ]
        ),
        entry_id: str = "*",
        max_len: int | None = None,
        deadline: timing.Time | None = None,
    ) -> str:
        """Execute `XADD key [MAXLEN ~ n] entry_id field value ...`."""
        return await _native_xadd(
            self, key, fields, entry_id, max_len, deadline
        )

    async def lpush(
        self,
        key: str | bytes | bytearray | memoryview,
        value: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `LPUSH key value`."""
        return await _native_lpush(self, key, value, deadline)

    async def rpush(
        self,
        key: str | bytes | bytearray | memoryview,
        value: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> int:
        """Execute `RPUSH key value`."""
        return await _native_rpush(self, key, value, deadline)

    async def __aenter__(self) -> Self:
        await self.ready()
        return self

    async def __aexit__(self, exc_type, exc, traceback) -> None:
        del exc_type, exc, traceback
        self.close()


class _RedisSubscriptionProtocol:
    """Typed asyncio protocol for generation waits."""

    async def wait(
        self,
        after: int,
        deadline: timing.Time | None = None,
    ) -> int:
        """Wait until a message or reconnect gap advances generation."""
        return await _native_wait(self, _unsigned(after, "after"), deadline)


class _RedisTransactionProtocol:
    """Typed asyncio protocol for isolated WATCH/MULTI/EXEC transactions."""

    async def watch(
        self,
        keys: (
            str
            | bytes
            | bytearray
            | memoryview
            | Sequence[str | bytes | bytearray | memoryview]
        ),
        deadline: timing.Time | None = None,
    ) -> None:
        """Execute `WATCH` on one key or a sequence of keys before `multi()`."""
        await _native_tx_watch(self, keys, deadline)

    async def unwatch(
        self,
        deadline: timing.Time | None = None,
    ) -> None:
        """Execute `UNWATCH` before `multi()`."""
        await _native_tx_unwatch(self, deadline)

    async def command(
        self,
        parts: Sequence[str | bytes | bytearray | memoryview],
        deadline: timing.Time | None = None,
    ) -> RedisReply:
        """Execute an ordinary read/command on this pinned connection."""
        return await _native_tx_command(self, parts, deadline)

    async def multi(
        self,
        deadline: timing.Time | None = None,
    ) -> None:
        """Begin a `MULTI` block on this pinned connection."""
        await _native_tx_multi(self, deadline)

    async def queue(
        self,
        parts: Sequence[str | bytes | bytearray | memoryview],
        deadline: timing.Time | None = None,
    ) -> None:
        """Queue one command inside an active `MULTI` block."""
        await _native_tx_queue(self, parts, deadline)

    async def exec(
        self,
        deadline: timing.Time | None = None,
    ) -> RedisExecResult:
        """Execute `EXEC` and return structured per-command outcomes."""
        return await _native_tx_exec(self, deadline)

    async def discard(
        self,
        deadline: timing.Time | None = None,
    ) -> None:
        """Execute `DISCARD` to abort an active `MULTI` block."""
        await _native_tx_discard(self, deadline)

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(self, exc_type, exc, traceback) -> None:
        del exc_type, exc, traceback
        self.release()


class _RedisBlockingLeaseProtocol:
    """Typed asyncio protocol for isolated blocking command leases."""

    async def command(
        self,
        parts: Sequence[str | bytes | bytearray | memoryview],
        deadline: timing.Time | None = None,
    ) -> RedisReply:
        """Execute one blocking command on this dedicated connection."""
        return await _native_blocking_command(self, parts, deadline)

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(self, exc_type, exc, traceback) -> None:
        del exc_type, exc, traceback
        self.release()


class _RedisDistributedLeaseProtocol:
    """Typed asyncio protocol for fenced distributed leases."""

    async def try_acquire(
        self,
        owner_id: str,
        ttl: timing.Duration,
        deadline: timing.Time | None = None,
    ) -> RedisLeaseToken | None:
        """Attempt atomic acquisition; returns `RedisLeaseToken` or ``None``."""
        return await _native_lease_try_acquire(self, owner_id, ttl, deadline)

    async def renew(
        self,
        token: RedisLeaseToken,
        ttl: timing.Duration,
        deadline: timing.Time | None = None,
    ) -> bool:
        """Owner-checked lease renewal."""
        return await _native_lease_renew(self, token, ttl, deadline)

    async def release(
        self,
        token: RedisLeaseToken,
        deadline: timing.Time | None = None,
    ) -> bool:
        """Owner-checked lease release."""
        return await _native_lease_release(self, token, deadline)


class _RedisDistributedSemaphoreProtocol:
    """Typed asyncio protocol for bounded distributed semaphores."""

    async def try_acquire(
        self,
        permit_id: str,
        ttl: timing.Duration,
        deadline: timing.Time | None = None,
    ) -> bool:
        """Attempt atomic permit acquisition."""
        return await _native_sem_try_acquire(self, permit_id, ttl, deadline)

    async def renew(
        self,
        permit_id: str,
        ttl: timing.Duration,
        deadline: timing.Time | None = None,
    ) -> bool:
        """Renew an active permit."""
        return await _native_sem_renew(self, permit_id, ttl, deadline)

    async def release(
        self,
        permit_id: str,
        deadline: timing.Time | None = None,
    ) -> bool:
        """Release a held permit."""
        return await _native_sem_release(self, permit_id, deadline)


class _RedisGcraRateLimiterProtocol:
    """Typed asyncio protocol for atomic GCRA rate limiting."""

    async def check(
        self,
        key: str | bytes | bytearray | memoryview,
        rate_per_sec: float,
        burst: int,
        cost: int = 1,
        deadline: timing.Time | None = None,
    ) -> RedisRateLimitDecision:
        """Check and consume `cost` tokens against the GCRA bucket."""
        return await _native_gcra_check(
            self, key, rate_per_sec, burst, cost, deadline
        )


class _RedisIdempotencyStoreProtocol:
    """Typed asyncio protocol for atomic claim/complete idempotency stores."""

    async def try_claim(
        self,
        operation_id: str,
        fingerprint: str | bytes | bytearray | memoryview,
        in_progress_ttl: timing.Duration,
        deadline: timing.Time | None = None,
    ) -> RedisIdempotencyOutcome:
        """Atomically claim an operation ID or inspect its current state."""
        return await _native_idem_try_claim(
            self, operation_id, fingerprint, in_progress_ttl, deadline
        )

    async def complete(
        self,
        operation_id: str,
        fingerprint: str | bytes | bytearray | memoryview,
        result_payload: str | bytes | bytearray | memoryview,
        retention_ttl: timing.Duration,
        deadline: timing.Time | None = None,
    ) -> bool:
        """Record a completed result for the retention window."""
        return await _native_idem_complete(
            self,
            operation_id,
            fingerprint,
            result_payload,
            retention_ttl,
            deadline,
        )

    async def release_claim(
        self,
        operation_id: str,
        fingerprint: str | bytes | bytearray | memoryview,
        deadline: timing.Time | None = None,
    ) -> bool:
        """Release an in-progress claim on transient failure."""
        return await _native_idem_release_claim(
            self, operation_id, fingerprint, deadline
        )


attach_protocol(RedisClient, _RedisClientProtocol)
attach_protocol(RedisSubscription, _RedisSubscriptionProtocol)
attach_protocol(RedisTransaction, _RedisTransactionProtocol)
attach_protocol(RedisBlockingLease, _RedisBlockingLeaseProtocol)
attach_protocol(RedisDistributedLease, _RedisDistributedLeaseProtocol)
attach_protocol(RedisDistributedSemaphore, _RedisDistributedSemaphoreProtocol)
attach_protocol(RedisGcraRateLimiter, _RedisGcraRateLimiterProtocol)
attach_protocol(RedisIdempotencyStore, _RedisIdempotencyStoreProtocol)


class TypedCache:
    """Typed Redis cache with local single-flight request coalescing.

    Concurrent callers requesting the same missing key share a single Redis
    lookup and loader invocation, preventing cache stampedes within a process.
    """

    def __init__(
        self,
        client: RedisClient,
        namespace: RedisNamespace | str,
        default_ttl: timing.Duration,
        *,
        encoder: Callable[[Any], bytes | str] | None = None,
        decoder: Callable[[bytes], Any] | None = None,
    ) -> None:
        if not isinstance(client, RedisClient):
            raise Status(
                code=StatusCode.INVALID_ARGUMENT,
                message="client must be a RedisClient.",
            ).to_exception()
        self._client = client
        self._namespace = (
            namespace
            if isinstance(namespace, RedisNamespace)
            else RedisNamespace(namespace)
        )
        self._default_ttl = default_ttl
        self._encoder = encoder
        self._decoder = decoder
        self._inflight: dict[str, asyncio.Future[Any]] = {}

    def _key(self, item_key: str) -> str:
        return self._namespace.make_key(item_key)

    async def get(
        self,
        item_key: str,
        deadline: timing.Time | None = None,
    ) -> Any:
        """Read a cached entry, returning ``None`` on a cache miss."""
        raw = await self._client.get(self._key(item_key), deadline)
        if raw is None:
            return None
        return self._decoder(raw) if self._decoder is not None else raw

    async def put(
        self,
        item_key: str,
        value: Any,
        ttl: timing.Duration | None = None,
        deadline: timing.Time | None = None,
    ) -> RedisSetResult:
        """Write an entry with ``ttl`` (or ``default_ttl``)."""
        encoded = self._encoder(value) if self._encoder is not None else value
        return await self._client.set(
            self._key(item_key),
            encoded,
            ttl=ttl if ttl is not None else self._default_ttl,
            deadline=deadline,
        )

    async def invalidate(
        self,
        item_key: str,
        notify_channel: str | None = None,
        deadline: timing.Time | None = None,
    ) -> int:
        """Delete a cached entry and optionally publish an invalidation."""
        deleted = await self._client.delete(self._key(item_key), deadline)
        if notify_channel is not None:
            await self._client.publish(notify_channel, item_key, deadline)
        return deleted

    async def get_or_load(
        self,
        item_key: str,
        loader: Callable[[], Awaitable[Any]],
        deadline: timing.Time | None = None,
    ) -> Any:
        """Single-flight get-or-load coalescing concurrent callers per key."""
        existing = self._inflight.get(item_key)
        if existing is not None:
            return await asyncio.shield(existing)

        loop = asyncio.get_running_loop()
        flight: asyncio.Future[Any] = loop.create_future()
        self._inflight[item_key] = flight
        try:
            cached = await self.get(item_key, deadline)
            if cached is not None:
                flight.set_result(cached)
                return cached
            loaded = await loader()
            await self.put(item_key, loaded, deadline=deadline)
            flight.set_result(loaded)
            return loaded
        except BaseException as exc:
            if not flight.done():
                flight.set_exception(exc)
            raise
        finally:
            self._inflight.pop(item_key, None)


# Concise aliases matching C++ primitive names.
DistributedLease = RedisDistributedLease
DistributedSemaphore = RedisDistributedSemaphore
GcraRateLimiter = RedisGcraRateLimiter
IdempotencyOutcome = RedisIdempotencyOutcome
IdempotencyStatus = RedisIdempotencyStatus
IdempotencyStore = RedisIdempotencyStore
LeaseToken = RedisLeaseToken
RateLimitDecision = RedisRateLimitDecision

for _class in (
    RedisApprovedScriptRegistry,
    RedisBlockingLease,
    RedisClient,
    RedisClientMetrics,
    RedisClientOptions,
    RedisDispatchState,
    RedisDistributedLease,
    RedisDistributedSemaphore,
    RedisExecResult,
    RedisGcraRateLimiter,
    RedisHashTag,
    RedisIdempotencyOutcome,
    RedisIdempotencyStatus,
    RedisIdempotencyStore,
    RedisLeaseToken,
    RedisNamespace,
    RedisPipeline,
    RedisRateLimitDecision,
    RedisReplayPolicy,
    RedisReply,
    RedisReplyType,
    RedisScriptProvenance,
    RedisSetResult,
    RedisSubscription,
    RedisTransaction,
    RedisTrustedScript,
):
    _class.__module__ = __name__


__all__ = [
    "DistributedLease",
    "DistributedSemaphore",
    "GcraRateLimiter",
    "IdempotencyOutcome",
    "IdempotencyStatus",
    "IdempotencyStore",
    "LeaseToken",
    "RateLimitDecision",
    "RedisApprovedScriptRegistry",
    "RedisBlockingLease",
    "RedisClient",
    "RedisClientMetrics",
    "RedisClientOptions",
    "RedisDispatchState",
    "RedisDistributedLease",
    "RedisDistributedSemaphore",
    "RedisExecResult",
    "RedisGcraRateLimiter",
    "RedisHashTag",
    "RedisIdempotencyOutcome",
    "RedisIdempotencyStatus",
    "RedisIdempotencyStore",
    "RedisLeaseToken",
    "RedisNamespace",
    "RedisPipeline",
    "RedisRateLimitDecision",
    "RedisReplayPolicy",
    "RedisReply",
    "RedisReplyType",
    "RedisScriptProvenance",
    "RedisSetResult",
    "RedisSubscription",
    "RedisTransaction",
    "RedisTrustedScript",
    "TypedCache",
    "default_client",
    "key_slot",
    "redis_dispatch_state",
    "reset_default_client",
    "set_default_client",
]
