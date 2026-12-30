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

#include "redis/primitives.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "redis/reply.h"
#include "redis/script.h"

namespace a11::redis {
namespace {

const TrustedScript& LeaseAcquireScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
if redis.call('SET', KEYS[1], ARGV[1], 'NX', 'PX', ARGV[2]) then
  local token = redis.call('INCR', KEYS[2])
  return {1, token}
end
return {0, 0}
)lua">(TrustedScript::Spec{
          .name = "a11.lease.acquire",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 2,
      }));
  return *kScript;
}

const TrustedScript& LeaseRenewScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
if redis.call('GET', KEYS[1]) == ARGV[1] then
  return redis.call('PEXPIRE', KEYS[1], ARGV[2])
end
return 0
)lua">(TrustedScript::Spec{
          .name = "a11.lease.renew",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

const TrustedScript& LeaseReleaseScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
if redis.call('GET', KEYS[1]) == ARGV[1] then
  return redis.call('DEL', KEYS[1])
end
return 0
)lua">(TrustedScript::Spec{
          .name = "a11.lease.release",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

const TrustedScript& SemaphoreAcquireScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
local t = redis.call('TIME')
local now_ms = tonumber(t[1]) * 1000 + math.floor(tonumber(t[2]) / 1000)
local capacity = tonumber(ARGV[1])
local member = ARGV[2]
local ttl_ms = tonumber(ARGV[3])
redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', now_ms)
local existing = redis.call('ZSCORE', KEYS[1], member)
if existing or redis.call('ZCARD', KEYS[1]) < capacity then
  redis.call('ZADD', KEYS[1], now_ms + ttl_ms, member)
  redis.call('PEXPIRE', KEYS[1], ttl_ms + 5000)
  return 1
end
return 0
)lua">(TrustedScript::Spec{
          .name = "a11.semaphore.acquire",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

const TrustedScript& SemaphoreRenewScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
local t = redis.call('TIME')
local now_ms = tonumber(t[1]) * 1000 + math.floor(tonumber(t[2]) / 1000)
local member = ARGV[1]
local ttl_ms = tonumber(ARGV[2])
redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', now_ms)
if redis.call('ZSCORE', KEYS[1], member) then
  redis.call('ZADD', KEYS[1], now_ms + ttl_ms, member)
  redis.call('PEXPIRE', KEYS[1], ttl_ms + 5000)
  return 1
end
return 0
)lua">(TrustedScript::Spec{
          .name = "a11.semaphore.renew",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

const TrustedScript& GcraScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
local t = redis.call('TIME')
local now_ms = tonumber(t[1]) * 1000 + math.floor(tonumber(t[2]) / 1000)
local emission_ms = tonumber(ARGV[1])
local burst = tonumber(ARGV[2])
local cost = tonumber(ARGV[3])
local delay_tol = emission_ms * burst
local tat = tonumber(redis.call('GET', KEYS[1])) or now_ms
if tat < now_ms then tat = now_ms end
local increment = emission_ms * cost
local new_tat = tat + increment
local allow_at = new_tat - delay_tol
if allow_at > now_ms then
  local retry_ms = math.ceil(allow_at - now_ms)
  return {0, 0, retry_ms}
end
local ttl_ms = math.max(1000, math.ceil(new_tat - now_ms) + 1000)
redis.call('SET', KEYS[1], tostring(new_tat), 'PX', ttl_ms)
local remaining = math.max(0, math.floor((now_ms + delay_tol - new_tat) / emission_ms))
return {1, remaining, 0}
)lua">(TrustedScript::Spec{
          .name = "a11.gcra.check",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

const TrustedScript& IdempotencyClaimScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
local fp = ARGV[1]
local ttl_ms = tonumber(ARGV[2])
if redis.call('EXISTS', KEYS[1]) == 0 then
  redis.call('HSET', KEYS[1], 'state', 'in_progress', 'fp', fp)
  redis.call('PEXPIRE', KEYS[1], ttl_ms)
  return {'claimed', ''}
end
local vals = redis.call('HMGET', KEYS[1], 'state', 'fp', 'result')
if vals[2] ~= fp then
  return {'conflict', ''}
end
if vals[1] == 'completed' then
  return {'completed', vals[3] or ''}
end
return {'in_progress', ''}
)lua">(TrustedScript::Spec{
          .name = "a11.idempotency.claim",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

const TrustedScript& IdempotencyCompleteScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
local fp = ARGV[1]
local result = ARGV[2]
local ttl_ms = tonumber(ARGV[3])
local cur_fp = redis.call('HGET', KEYS[1], 'fp')
if cur_fp and cur_fp ~= fp then
  return 0
end
redis.call('HSET', KEYS[1], 'state', 'completed', 'fp', fp, 'result', result)
redis.call('PEXPIRE', KEYS[1], ttl_ms)
return 1
)lua">(TrustedScript::Spec{
          .name = "a11.idempotency.complete",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

const TrustedScript& IdempotencyReleaseScript() {
  static const absl::NoDestructor<TrustedScript> kScript(
      TrustedScript::FromLiteral<R"lua(
local vals = redis.call('HMGET', KEYS[1], 'state', 'fp')
if vals[1] == 'in_progress' and vals[2] == ARGV[1] then
  return redis.call('DEL', KEYS[1])
end
return 0
)lua">(TrustedScript::Spec{
          .name = "a11.idempotency.release",
          .replay_policy = ReplayPolicy::kSafeBeforeExecution,
          .read_only = false,
          .expected_key_count = 1,
      }));
  return *kScript;
}

}  // namespace

// ---- DistributedLease ----

DistributedLease::DistributedLease(std::shared_ptr<Client> client, Key lock_key,
                                   Key fence_key)
    : client_(std::move(client)),
      lock_key_(std::move(lock_key)),
      fence_key_(std::move(fence_key)) {}

a11::Future<std::optional<LeaseToken>> DistributedLease::TryAcquire(
    std::string owner_id, absl::Duration ttl, absl::Time deadline) {
  if (owner_id.empty()) {
    return a11::FailedFuture<std::optional<LeaseToken>>(
        absl::InvalidArgumentError("Lease owner_id must not be empty"));
  }
  if (ttl <= absl::ZeroDuration() || ttl == absl::InfiniteDuration()) {
    return a11::FailedFuture<std::optional<LeaseToken>>(
        absl::InvalidArgumentError("Lease ttl must be positive and finite"));
  }
  const std::int64_t ttl_ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(ttl));
  const std::array<std::string, 2> keys = {lock_key_.str(), fence_key_.str()};
  std::vector<std::string> args = {owner_id, std::to_string(ttl_ms)};
  return a11::Then(
      client_->ExecuteScript(LeaseAcquireScript(), keys, std::move(args),
                             deadline),
      [owner_id = std::move(owner_id)](
          const absl::StatusOr<Reply>& r) mutable
          -> absl::StatusOr<std::optional<LeaseToken>> {
        if (!r.ok()) return r.status();
        auto elems = r->AsElements();
        if (!elems.ok() || (*elems)->size() != 2) {
          return absl::DataLossError("Malformed lease acquire reply");
        }
        auto ok_int = (**elems)[0].AsInteger();
        auto fence_int = (**elems)[1].AsInteger();
        if (!ok_int.ok() || !fence_int.ok()) {
          return absl::DataLossError("Malformed lease acquire integers");
        }
        if (*ok_int == 0) {
          return std::nullopt;
        }
        return LeaseToken{.owner_id = std::move(owner_id),
                          .fencing_token = *fence_int};
      });
}

a11::Future<bool> DistributedLease::Renew(const LeaseToken& token,
                                          absl::Duration ttl,
                                          absl::Time deadline) {
  if (ttl <= absl::ZeroDuration() || ttl == absl::InfiniteDuration()) {
    return a11::FailedFuture<bool>(
        absl::InvalidArgumentError("Lease ttl must be positive and finite"));
  }
  const std::int64_t ttl_ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(ttl));
  const std::string key = lock_key_.str();
  return a11::Then(
      client_->ExecuteScript(LeaseRenewScript(), absl::MakeConstSpan(&key, 1),
                             {token.owner_id, std::to_string(ttl_ms)},
                             deadline),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<bool> {
        if (!r.ok()) return r.status();
        auto n = r->AsInteger();
        if (!n.ok()) return n.status();
        return *n == 1;
      });
}

a11::Future<bool> DistributedLease::Release(const LeaseToken& token,
                                            absl::Time deadline) {
  const std::string key = lock_key_.str();
  return a11::Then(
      client_->ExecuteScript(LeaseReleaseScript(), absl::MakeConstSpan(&key, 1),
                             {token.owner_id}, deadline),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<bool> {
        if (!r.ok()) return r.status();
        auto n = r->AsInteger();
        if (!n.ok()) return n.status();
        return *n == 1;
      });
}

// ---- DistributedSemaphore ----

DistributedSemaphore::DistributedSemaphore(std::shared_ptr<Client> client,
                                           Key key, std::int64_t capacity)
    : client_(std::move(client)), key_(std::move(key)), capacity_(capacity) {}

a11::Future<bool> DistributedSemaphore::TryAcquire(std::string permit_id,
                                                   absl::Duration ttl,
                                                   absl::Time deadline) {
  if (capacity_ <= 0 || permit_id.empty() || ttl <= absl::ZeroDuration() ||
      ttl == absl::InfiniteDuration()) {
    return a11::FailedFuture<bool>(
        absl::InvalidArgumentError("Invalid semaphore acquire arguments"));
  }
  const std::int64_t ttl_ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(ttl));
  const std::string key = key_.str();
  return a11::Then(
      client_->ExecuteScript(
          SemaphoreAcquireScript(), absl::MakeConstSpan(&key, 1),
          {std::to_string(capacity_), std::move(permit_id),
           std::to_string(ttl_ms)},
          deadline),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<bool> {
        if (!r.ok()) return r.status();
        auto n = r->AsInteger();
        if (!n.ok()) return n.status();
        return *n == 1;
      });
}

a11::Future<bool> DistributedSemaphore::Renew(std::string permit_id,
                                              absl::Duration ttl,
                                              absl::Time deadline) {
  if (permit_id.empty() || ttl <= absl::ZeroDuration() ||
      ttl == absl::InfiniteDuration()) {
    return a11::FailedFuture<bool>(
        absl::InvalidArgumentError("Invalid semaphore renew arguments"));
  }
  const std::int64_t ttl_ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(ttl));
  const std::string key = key_.str();
  return a11::Then(
      client_->ExecuteScript(
          SemaphoreRenewScript(), absl::MakeConstSpan(&key, 1),
          {std::move(permit_id), std::to_string(ttl_ms)}, deadline),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<bool> {
        if (!r.ok()) return r.status();
        auto n = r->AsInteger();
        if (!n.ok()) return n.status();
        return *n == 1;
      });
}

a11::Future<bool> DistributedSemaphore::Release(std::string permit_id,
                                                absl::Time deadline) {
  return a11::Then(
      client_->Execute(ZRem(SortedSetKey<std::string>(key_), permit_id),
                       deadline),
      [](const absl::StatusOr<std::int64_t>& removed) -> absl::StatusOr<bool> {
        if (!removed.ok()) return removed.status();
        return *removed > 0;
      });
}

// ---- GcraRateLimiter ----

a11::Future<RateLimitDecision> GcraRateLimiter::Check(
    const Key& key, double rate_per_sec, std::int64_t burst, std::int64_t cost,
    absl::Time deadline) {
  if (rate_per_sec <= 0.0 || burst <= 0 || cost <= 0) {
    return a11::FailedFuture<RateLimitDecision>(
        absl::InvalidArgumentError("Invalid GCRA rate limit parameters"));
  }
  const double emission_ms = 1000.0 / rate_per_sec;
  auto enc_e = EncodeValue(emission_ms);
  if (!enc_e.ok()) {
    return a11::FailedFuture<RateLimitDecision>(enc_e.status());
  }
  const std::string k = key.str();
  return a11::Then(
      client_->ExecuteScript(
          GcraScript(), absl::MakeConstSpan(&k, 1),
          {std::move(*enc_e), std::to_string(burst), std::to_string(cost)},
          deadline),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<RateLimitDecision> {
        if (!r.ok()) return r.status();
        auto elems = r->AsElements();
        if (!elems.ok() || (*elems)->size() != 3) {
          return absl::DataLossError("Malformed GCRA reply");
        }
        auto allowed = (**elems)[0].AsInteger();
        auto remaining = (**elems)[1].AsInteger();
        auto retry_ms = (**elems)[2].AsInteger();
        if (!allowed.ok() || !remaining.ok() || !retry_ms.ok()) {
          return absl::DataLossError("Malformed GCRA integer fields");
        }
        return RateLimitDecision{
            .allowed = (*allowed != 0),
            .remaining = *remaining,
            .retry_after = absl::Milliseconds(*retry_ms),
        };
      });
}

// ---- IdempotencyStore ----

a11::Future<IdempotencyOutcome> IdempotencyStore::TryClaim(
    std::string_view operation_id, std::string fingerprint,
    absl::Duration in_progress_ttl, absl::Time deadline) {
  auto k = ns_.MakeKey({operation_id});
  if (!k.ok()) return a11::FailedFuture<IdempotencyOutcome>(k.status());
  if (in_progress_ttl <= absl::ZeroDuration() ||
      in_progress_ttl == absl::InfiniteDuration()) {
    return a11::FailedFuture<IdempotencyOutcome>(
        absl::InvalidArgumentError("in_progress_ttl must be positive/finite"));
  }
  const std::int64_t ttl_ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(in_progress_ttl));
  const std::string ks = k->str();
  return a11::Then(
      client_->ExecuteScript(
          IdempotencyClaimScript(), absl::MakeConstSpan(&ks, 1),
          {std::move(fingerprint), std::to_string(ttl_ms)}, deadline),
      [](const absl::StatusOr<Reply>& r)
          -> absl::StatusOr<IdempotencyOutcome> {
        if (!r.ok()) return r.status();
        auto elems = r->AsElements();
        if (!elems.ok() || (*elems)->size() != 2) {
          return absl::DataLossError("Malformed idempotency claim reply");
        }
        auto tag = (**elems)[0].AsStringView();
        auto payload = (**elems)[1].AsString();
        if (!tag.ok() || !payload.ok()) {
          return absl::DataLossError("Malformed idempotency claim fields");
        }
        IdempotencyOutcome out;
        out.result_payload = std::move(*payload);
        if (*tag == "claimed") {
          out.status = IdempotencyStatus::kClaimed;
        } else if (*tag == "in_progress") {
          out.status = IdempotencyStatus::kInProgress;
        } else if (*tag == "completed") {
          out.status = IdempotencyStatus::kCompleted;
        } else if (*tag == "conflict") {
          out.status = IdempotencyStatus::kConflict;
        } else {
          return absl::DataLossError("Unknown idempotency claim state");
        }
        return out;
      });
}

a11::Future<bool> IdempotencyStore::Complete(std::string_view operation_id,
                                             std::string fingerprint,
                                             std::string result_payload,
                                             absl::Duration retention_ttl,
                                             absl::Time deadline) {
  auto k = ns_.MakeKey({operation_id});
  if (!k.ok()) return a11::FailedFuture<bool>(k.status());
  if (retention_ttl <= absl::ZeroDuration() ||
      retention_ttl == absl::InfiniteDuration()) {
    return a11::FailedFuture<bool>(
        absl::InvalidArgumentError("retention_ttl must be positive/finite"));
  }
  const std::int64_t ttl_ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(retention_ttl));
  const std::string ks = k->str();
  return a11::Then(
      client_->ExecuteScript(
          IdempotencyCompleteScript(), absl::MakeConstSpan(&ks, 1),
          {std::move(fingerprint), std::move(result_payload),
           std::to_string(ttl_ms)},
          deadline),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<bool> {
        if (!r.ok()) return r.status();
        auto n = r->AsInteger();
        if (!n.ok()) return n.status();
        return *n == 1;
      });
}

a11::Future<bool> IdempotencyStore::ReleaseClaim(std::string_view operation_id,
                                                 std::string fingerprint,
                                                 absl::Time deadline) {
  auto k = ns_.MakeKey({operation_id});
  if (!k.ok()) return a11::FailedFuture<bool>(k.status());
  const std::string ks = k->str();
  return a11::Then(
      client_->ExecuteScript(IdempotencyReleaseScript(),
                             absl::MakeConstSpan(&ks, 1),
                             {std::move(fingerprint)}, deadline),
      [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<bool> {
        if (!r.ok()) return r.status();
        auto n = r->AsInteger();
        if (!n.ok()) return n.status();
        return *n == 1;
      });
}

}  // namespace a11::redis
