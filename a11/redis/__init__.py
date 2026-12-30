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

"""Hardened asynchronous Redis client, transactions, pipelines, primitives."""

from .client import (
    DistributedLease,
    DistributedSemaphore,
    GcraRateLimiter,
    IdempotencyOutcome,
    IdempotencyStatus,
    IdempotencyStore,
    LeaseToken,
    RateLimitDecision,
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
    TypedCache,
    default_client,
    key_slot,
    redis_dispatch_state,
    reset_default_client,
    set_default_client,
)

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
