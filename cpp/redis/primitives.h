/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file
 * @brief Reusable distributed Redis primitives built above a11::redis::Client:
 *        reliable streams, simple queues, fenced leases & semaphores,
 *        coalescing caches, atomic counters/maps, GCRA rate limiters, and
 *        idempotency stores.
 */

#ifndef A11_REDIS_PRIMITIVES_H_
#define A11_REDIS_PRIMITIVES_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "redis/client.h"
#include "redis/codec.h"
#include "redis/command.h"
#include "redis/key.h"
#include "redis/script.h"
#include "thread/boost_primitives.h"

namespace a11::redis {

// ---- 1. Reliable Stream & Simple List Queue ----

template <typename T>
struct StreamDelivery {
  std::string id;
  T payload;
};

/**
 * Reliable typed queue backed by Redis Streams consumer groups:
 * explicit delivery IDs, acknowledgement (`XACK`), pending ownership, and
 * recovery of abandoned deliveries (`XAUTOCLAIM`).
 */
template <typename T = std::string>
class ReliableStream {
 public:
  ReliableStream(std::shared_ptr<Client> client, StreamKey key,
                 std::string group, std::string consumer)
      : client_(std::move(client)),
        key_(std::move(key)),
        group_(std::move(group)),
        consumer_(std::move(consumer)) {}

  /** Idempotently create the consumer group (`MKSTREAM`). */
  a11::Future<a11::Unit> EnsureGroup(
      absl::Time deadline = absl::InfiniteFuture()) {
    return a11::Then(
        client_->ExecuteEncoded(
            XGroupCreate(key_, group_, "0", true).encoded, deadline),
        [](const absl::StatusOr<Reply>& r) -> absl::StatusOr<a11::Unit> {
          if (!r.ok()) {
            if (absl::StrContains(r.status().message(), "BUSYGROUP")) {
              return a11::Unit{};
            }
            return r.status();
          }
          return a11::Unit{};
        });
  }

  /** Publish one typed message; returns the Redis stream entry ID. */
  a11::Future<std::string> Enqueue(
      const T& value, std::optional<std::int64_t> max_len = std::nullopt,
      absl::Time deadline = absl::InfiniteFuture()) {
    auto enc = EncodeValue(value);
    if (!enc.ok()) return a11::FailedFuture<std::string>(enc.status());
    std::pair<std::string, std::string> field{"v", std::move(*enc)};
    return client_->Execute(XAdd(key_, absl::MakeConstSpan(&field, 1), "*",
                                 max_len),
                            deadline);
  }

  /**
   * Read up to `count` undelivered messages using an isolated blocking lease.
   * Returns empty vector on `block_timeout` expiry.
   */
  a11::Future<std::vector<StreamDelivery<T>>> Receive(
      absl::Duration block_timeout, std::int64_t count = 1,
      absl::Time deadline = absl::InfiniteFuture()) {
    return a11::Then(
        client_->ExecuteBlocking(
            XReadGroupBlock(key_, group_, consumer_, block_timeout, count, ">"),
            deadline),
        [](const absl::StatusOr<std::vector<StreamEntry>>& entries)
            -> absl::StatusOr<std::vector<StreamDelivery<T>>> {
          if (!entries.ok()) return entries.status();
          std::vector<StreamDelivery<T>> out;
          out.reserve(entries->size());
          for (const auto& e : *entries) {
            std::optional<std::string_view> payload;
            for (const auto& [fk, fv] : e.fields) {
              if (fk == "v") {
                payload = fv;
                break;
              }
            }
            if (!payload.has_value()) {
              return absl::DataLossError("Stream entry missing 'v' field");
            }
            auto decoded = DecodeReply<T>(Reply::String(std::string(*payload)));
            if (!decoded.ok()) return decoded.status();
            out.push_back(StreamDelivery<T>{.id = e.id,
                                            .payload = std::move(*decoded)});
          }
          return out;
        });
  }

  /** Acknowledge processed message ID(s). */
  a11::Future<std::int64_t> Ack(std::string entry_id,
                                absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(
        XAck(key_, group_, absl::MakeConstSpan(&entry_id, 1)), deadline);
  }

  /** Reclaim messages idle longer than `min_idle` from crashed consumers via XAUTOCLAIM. */
  a11::Future<std::vector<StreamDelivery<T>>> ReclaimIdle(
      absl::Duration min_idle, std::int64_t count = 16,
      absl::Time deadline = absl::InfiniteFuture()) {
    const std::int64_t min_idle_ms =
        std::max<std::int64_t>(0, absl::ToInt64Milliseconds(min_idle));
    return a11::Then(
        client_->Command({"XAUTOCLAIM", std::string(key_.bytes()), group_,
                          consumer_, std::to_string(min_idle_ms), "0-0",
                          "COUNT", std::to_string(count)},
                         deadline),
        [](const absl::StatusOr<Reply>& r)
            -> absl::StatusOr<std::vector<StreamDelivery<T>>> {
          if (!r.ok()) return r.status();
          std::vector<StreamDelivery<T>> out;
          auto top = r->AsElements();
          if (!top.ok() || (*top)->size() < 2) {
            return absl::DataLossError("Malformed XAUTOCLAIM reply");
          }
          auto entries = (**top)[1].AsElements();
          if (!entries.ok()) return entries.status();
          out.reserve((*entries)->size());
          for (const Reply& item : **entries) {
            if (item.is_null()) continue;
            auto pair = item.AsElements();
            if (!pair.ok() || (*pair)->size() < 2) continue;
            auto id = (**pair)[0].AsString();
            auto fvs = (**pair)[1].AsElements();
            if (!id.ok() || !fvs.ok() || (*fvs)->size() % 2 != 0) continue;
            for (size_t i = 0; i < (*fvs)->size(); i += 2) {
              auto fk = (**fvs)[i].AsStringView();
              if (fk.ok() && *fk == "v") {
                auto decoded = DecodeReply<T>((**fvs)[i + 1]);
                if (!decoded.ok()) return decoded.status();
                out.push_back(StreamDelivery<T>{
                    .id = std::move(*id), .payload = std::move(*decoded)});
                break;
              }
            }
          }
          return out;
        });
  }

 private:
  std::shared_ptr<Client> client_;
  StreamKey key_;
  std::string group_;
  std::string consumer_;
};

/** Explicit destructive FIFO list queue (for callers opting into at-most-once). */
template <typename T = std::string>
class SimpleListQueue {
 public:
  SimpleListQueue(std::shared_ptr<Client> client, ListKey<T> key)
      : client_(std::move(client)), key_(std::move(key)) {}

  a11::Future<std::int64_t> Push(const T& value,
                                 absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(RPush(key_, value), deadline);
  }

  a11::Future<std::optional<T>> TryPop(
      absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(LPop(key_), deadline);
  }

  a11::Future<std::optional<PoppedItem<T>>> BlockingPop(
      absl::Duration timeout, absl::Time deadline = absl::InfiniteFuture()) {
    return client_->ExecuteBlocking(BLPop(key_, timeout), deadline);
  }

 private:
  std::shared_ptr<Client> client_;
  ListKey<T> key_;
};

// ---- 2. Fenced Distributed Lease & Semaphore ----

struct LeaseToken {
  std::string owner_id;
  std::int64_t fencing_token = 0;
};

/**
 * Atomic owner-checked distributed lease with monotonic fencing tokens.
 *
 * Uses TrustedScript Lua for atomic acquire (SET NX PX + INCR fencing counter),
 * owner-checked renew, and owner-checked release. Note: external resources must
 * check `fencing_token` to remain safe across asynchronous Redis failover.
 */
class DistributedLease {
 public:
  DistributedLease(std::shared_ptr<Client> client, Key lock_key,
                   Key fence_key);

  /** Attempt atomic acquire; returns `std::nullopt` if held by another owner. */
  a11::Future<std::optional<LeaseToken>> TryAcquire(
      std::string owner_id, absl::Duration ttl,
      absl::Time deadline = absl::InfiniteFuture());

  /** Owner-checked renewal; returns false if ownership was lost/expired. */
  a11::Future<bool> Renew(const LeaseToken& token, absl::Duration ttl,
                          absl::Time deadline = absl::InfiniteFuture());

  /** Owner-checked release; returns false if ownership was already lost. */
  a11::Future<bool> Release(const LeaseToken& token,
                            absl::Time deadline = absl::InfiniteFuture());

 private:
  std::shared_ptr<Client> client_;
  Key lock_key_;
  Key fence_key_;
};

/** Bounded owner-checked distributed semaphore backed by a Redis sorted set. */
class DistributedSemaphore {
 public:
  DistributedSemaphore(std::shared_ptr<Client> client, Key key,
                       std::int64_t capacity);

  a11::Future<bool> TryAcquire(std::string permit_id, absl::Duration ttl,
                               absl::Time deadline = absl::InfiniteFuture());

  a11::Future<bool> Renew(std::string permit_id, absl::Duration ttl,
                          absl::Time deadline = absl::InfiniteFuture());

  a11::Future<bool> Release(std::string permit_id,
                            absl::Time deadline = absl::InfiniteFuture());

 private:
  std::shared_ptr<Client> client_;
  Key key_;
  std::int64_t capacity_ = 1;
};

// ---- 3. Coalescing Typed Cache with Pub/Sub Invalidation ----

/**
 * Typed Redis cache with local single-flight request coalescing and optional
 * Pub/Sub generation invalidation + reconnect-gap authoritative refresh.
 */
template <typename T>
class TypedCache {
 public:
  TypedCache(std::shared_ptr<Client> client, Namespace ns,
             absl::Duration default_ttl)
      : client_(std::move(client)),
        ns_(std::move(ns)),
        default_ttl_(default_ttl) {}

  a11::Future<std::optional<T>> Get(
      std::string_view item_key, absl::Time deadline = absl::InfiniteFuture()) {
    auto k = ns_.String<T>(item_key);
    if (!k.ok()) return a11::FailedFuture<std::optional<T>>(k.status());
    return client_->Get(*k, deadline);
  }

  a11::Future<SetResult> Put(std::string_view item_key, const T& value,
                             std::optional<absl::Duration> ttl = std::nullopt,
                             absl::Time deadline = absl::InfiniteFuture()) {
    auto k = ns_.String<T>(item_key);
    if (!k.ok()) return a11::FailedFuture<SetResult>(k.status());
    return client_->Set(*k, value, ExpireAfter(ttl.value_or(default_ttl_)),
                        deadline);
  }

  a11::Future<std::int64_t> Invalidate(
      std::string_view item_key,
      std::optional<Channel> notify_channel = std::nullopt,
      absl::Time deadline = absl::InfiniteFuture()) {
    auto k = ns_.MakeKey({item_key});
    if (!k.ok()) return a11::FailedFuture<std::int64_t>(k.status());
    auto del = client_->Del(*k, deadline);
    if (!notify_channel.has_value()) {
      return del;
    }
    return a11::ThenAsync(
        std::move(del),
        [client = client_, ch = *notify_channel,
         key_str = std::string(item_key),
         deadline](const absl::StatusOr<std::int64_t>& deleted)
            -> a11::Future<std::int64_t> {
          if (!deleted.ok()) {
            return a11::FailedFuture<std::int64_t>(deleted.status());
          }
          const std::int64_t count = *deleted;
          return a11::Then(
              client->Publish(ch, key_str, deadline),
              [count](const absl::StatusOr<std::int64_t>& pub)
                  -> absl::StatusOr<std::int64_t> {
                if (!pub.ok()) return pub.status();
                return count;
              });
        });
  }

  /**
   * Local single-flight get-or-load: concurrent callers for the same key share
   * one in-flight Redis lookup + loader execution.
   */
  a11::Future<T> GetOrLoad(
      std::string item_key,
      std::function<a11::Future<T>()> loader,
      absl::Time deadline = absl::InfiniteFuture()) {
    std::shared_ptr<a11::SharedPromise<T>> flight;
    bool is_leader = false;
    {
      thread::MutexLock lock(&mu_);
      auto it = inflight_.find(item_key);
      if (it != inflight_.end()) {
        return it->second->future();
      }
      flight = std::make_shared<a11::SharedPromise<T>>();
      inflight_.emplace(item_key, flight);
      is_leader = true;
    }
    if (!is_leader) {
      return flight->future();
    }
    a11::Future<T> result = flight->future();
    auto lookup = Get(item_key, deadline);
    lookup.OnReady([this, item_key, loader = std::move(loader), flight,
                    deadline](const absl::StatusOr<std::optional<T>>& hit) mutable {
      auto finish = [&](absl::StatusOr<T> val) {
        {
          thread::MutexLock lock(&mu_);
          inflight_.erase(item_key);
        }
        flight->SetResult(std::move(val)).IgnoreError();
      };
      if (hit.ok() && hit->has_value()) {
        finish(std::move(**hit));
        return;
      }
      auto loaded = loader();
      loaded.OnReady([this, item_key, flight,
                      deadline](const absl::StatusOr<T>& val) mutable {
        if (val.ok()) {
          (void)Put(item_key, *val, std::nullopt, deadline);
        }
        {
          thread::MutexLock lock(&mu_);
          inflight_.erase(item_key);
        }
        flight->SetResult(val).IgnoreError();
      });
    });
    return result;
  }

 private:
  std::shared_ptr<Client> client_;
  Namespace ns_;
  absl::Duration default_ttl_;
  thread::Mutex mu_;
  absl::flat_hash_map<std::string, std::shared_ptr<a11::SharedPromise<T>>>
      inflight_ ABSL_GUARDED_BY(mu_);
};

// ---- 4. Atomic Counter, Typed Map, & GCRA Rate Limiter ----

class AtomicCounter {
 public:
  AtomicCounter(std::shared_ptr<Client> client, CounterKey key)
      : client_(std::move(client)), key_(std::move(key)) {}

  a11::Future<std::int64_t> Add(std::int64_t delta,
                                absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Increment(key_, delta, deadline);
  }

  a11::Future<std::int64_t> Get(absl::Time deadline = absl::InfiniteFuture()) {
    return a11::Then(
        client_->Get(StringKey<std::int64_t>(key_.key()), deadline),
        [](const absl::StatusOr<std::optional<std::int64_t>>& v)
            -> absl::StatusOr<std::int64_t> {
          if (!v.ok()) return v.status();
          return v->value_or(0);
        });
  }

  a11::Future<bool> Expire(absl::Duration ttl,
                           absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(redis::Expire(key_.key(), ttl), deadline);
  }

 private:
  std::shared_ptr<Client> client_;
  CounterKey key_;
};

template <typename V = std::string>
class TypedMap {
 public:
  TypedMap(std::shared_ptr<Client> client, HashKey<std::string, V> key)
      : client_(std::move(client)), key_(std::move(key)) {}

  a11::Future<std::optional<V>> Get(
      const std::string& field, absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(HGet(key_, field), deadline);
  }

  a11::Future<std::int64_t> Set(const std::string& field, const V& value,
                                absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(HSet(key_, field, value), deadline);
  }

  a11::Future<std::int64_t> Delete(
      const std::string& field, absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(HDel(key_, field), deadline);
  }

  a11::Future<std::vector<std::pair<std::string, V>>> Entries(
      absl::Time deadline = absl::InfiniteFuture()) {
    return client_->Execute(HGetAll(key_), deadline);
  }

 private:
  std::shared_ptr<Client> client_;
  HashKey<std::string, V> key_;
};

struct RateLimitDecision {
  bool allowed = false;
  std::int64_t remaining = 0;
  absl::Duration retry_after = absl::ZeroDuration();
};

/**
 * Atomic GCRA (Generic Cell Rate Algorithm) rate limiter using Redis server
 * `TIME` inside a TrustedScript so distributed nodes share a single clock.
 */
class GcraRateLimiter {
 public:
  explicit GcraRateLimiter(std::shared_ptr<Client> client)
      : client_(std::move(client)) {}

  a11::Future<RateLimitDecision> Check(
      const Key& key, double rate_per_sec, std::int64_t burst,
      std::int64_t cost = 1, absl::Time deadline = absl::InfiniteFuture());

 private:
  std::shared_ptr<Client> client_;
};

// ---- 5. Idempotency Store ----

enum class IdempotencyStatus : std::uint8_t {
  /** This caller claimed the operation ID and should now execute & Complete(). */
  kClaimed = 0,
  /** Another caller currently holds the in-progress claim. */
  kInProgress = 1,
  /** Operation already completed within the retention window; cached result returned. */
  kCompleted = 2,
  /** Operation ID was previously claimed with a different request fingerprint. */
  kConflict = 3,
};

struct IdempotencyOutcome {
  IdempotencyStatus status = IdempotencyStatus::kClaimed;
  std::string result_payload{};
};

/**
 * Atomic claim / complete / conflict-detection idempotency store with bounded
 * TTL retention. Guarantees deduplication strictly within the configured
 * retention window and Redis durability boundaries.
 */
class IdempotencyStore {
 public:
  IdempotencyStore(std::shared_ptr<Client> client, Namespace ns)
      : client_(std::move(client)), ns_(std::move(ns)) {}

  a11::Future<IdempotencyOutcome> TryClaim(
      std::string_view operation_id, std::string fingerprint,
      absl::Duration in_progress_ttl,
      absl::Time deadline = absl::InfiniteFuture());

  a11::Future<bool> Complete(std::string_view operation_id,
                             std::string fingerprint, std::string result_payload,
                             absl::Duration retention_ttl,
                             absl::Time deadline = absl::InfiniteFuture());

  a11::Future<bool> ReleaseClaim(std::string_view operation_id,
                                 std::string fingerprint,
                                 absl::Time deadline = absl::InfiniteFuture());

 private:
  std::shared_ptr<Client> client_;
  Namespace ns_;
};

}  // namespace a11::redis

#endif  // A11_REDIS_PRIMITIVES_H_
