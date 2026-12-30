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
 * @brief Typed Redis operations, command catalogue & policy classification,
 *        explicit pipelines, and blocking command types.
 */

#ifndef A11_REDIS_COMMAND_H_
#define A11_REDIS_COMMAND_H_

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>
#include <absl/types/span.h>

#include "redis/codec.h"
#include "redis/key.h"
#include "redis/reply.h"
#include "redis/script.h"

namespace a11::redis {

/** Routing scope for a Redis command in Standalone or Cluster mode. */
enum class CommandRouting : std::uint8_t {
  kAnyNode = 0,
  kSingleSlot = 1,
  kMultiKeySameSlot = 2,
};

/** Metadata derived from the Redis command catalogue and validated options. */
struct CommandDescriptor {
  std::string_view canonical_name{};
  bool is_known = false;
  bool read_only = false;
  ReplayPolicy replay_policy = ReplayPolicy::kSafeBeforeExecution;
  bool blocking = false;
  bool mutates_connection = false;
  bool sensitive = false;
  bool admin_only = false;
  CommandRouting routing = CommandRouting::kAnyNode;
  absl::InlinedVector<size_t, 8> key_indices{};
};

/**
 * Classify a RESP command vector case-insensitively, inspecting subcommands
 * and option-dependent effects (such as `XREAD ... BLOCK`, `SET ... NX/EX`).
 */
CommandDescriptor ClassifyCommand(absl::Span<const std::string> parts);

/**
 * Enforce shared-connection execution policy on a classified command:
 * rejects connection-mutating commands (MULTI/EXEC/WATCH/SELECT/AUTH/CLIENT
 * SETNAME/SUBSCRIBE/etc.) and blocking commands (BLPOP/BRPOP/XREAD BLOCK/WAIT)
 * on the shared multiplexed connection.
 */
absl::Status ValidateSharedConnectionCommand(
    const CommandDescriptor& descriptor, bool allow_unsafe_raw = false);

/**
 * Compute and validate the single Redis Cluster slot shared by all keys of a
 * command. Returns `std::nullopt` if the command has no keys; returns
 * `InvalidArgumentError` if multi-key arguments map to different slots.
 */
absl::StatusOr<std::optional<std::uint16_t>> ResolveSingleClusterSlot(
    absl::Span<const std::string> parts, const CommandDescriptor& descriptor);

/**
 * Encoded binary-safe Redis command ready for execution, carrying its
 * descriptor and optional pre-validated error status.
 */
struct EncodedCommand {
  absl::InlinedVector<std::string, 8> parts;
  CommandDescriptor descriptor{};
  absl::Status build_error = absl::OkStatus();
  // Optional script metadata for EVALSHA + NOSCRIPT fallback.
  std::shared_ptr<const std::string> fallback_script{};
  std::string observability_name{};

  [[nodiscard]] bool ok() const noexcept { return build_error.ok(); }
};

/** Explicit wrapper for low-level / admin / module commands. */
struct ExplicitUnsafeCommand {
  std::vector<std::string> parts;
  std::optional<std::uint16_t> target_slot{};

  explicit ExplicitUnsafeCommand(std::vector<std::string> args,
                                 std::optional<std::uint16_t> slot = std::nullopt)
      : parts(std::move(args)), target_slot(slot) {}
};

/** Typed non-blocking Redis operation yielding `ResultT`. */
template <typename ResultT>
struct TypedCommand {
  using result_type = ResultT;
  EncodedCommand encoded;
  std::function<absl::StatusOr<ResultT>(const Reply&)> decode;
};

/**
 * Typed blocking Redis operation yielding `ResultT`.
 * Statically distinct from `TypedCommand<ResultT>` so it cannot be submitted
 * onto the shared multiplexed connection — callers must use
 * `Client::ExecuteBlocking(...)` or a `BlockingLease`.
 */
template <typename ResultT>
struct BlockingCommand {
  using result_type = ResultT;
  EncodedCommand encoded;
  absl::Duration server_timeout = absl::ZeroDuration();
  std::function<absl::StatusOr<ResultT>(const Reply&)> decode;
};

// ---- Structured Options ----

enum class SetCondition : std::uint8_t {
  kAlways = 0,
  kIfNotExists = 1,  // NX
  kIfExists = 2,     // XX
};

enum class ExpiryMode : std::uint8_t {
  kNone = 0,
  kExpireAfter = 1,  // PX
  kExpireAt = 2,     // PXAT
  kKeepTtl = 3,      // KEEPTTL
};

struct SetOptions {
  SetCondition condition = SetCondition::kAlways;
  ExpiryMode expiry_mode = ExpiryMode::kNone;
  absl::Duration ttl = absl::ZeroDuration();
  absl::Time expire_at = absl::InfiniteFuture();
  bool get_old = false;
};

inline SetOptions ExpireAfter(absl::Duration ttl,
                              SetCondition cond = SetCondition::kAlways) {
  return SetOptions{.condition = cond,
                    .expiry_mode = ExpiryMode::kExpireAfter,
                    .ttl = ttl};
}

inline SetOptions ExpireAt(absl::Time deadline,
                           SetCondition cond = SetCondition::kAlways) {
  return SetOptions{.condition = cond,
                    .expiry_mode = ExpiryMode::kExpireAt,
                    .expire_at = deadline};
}

inline SetOptions KeepTtl(SetCondition cond = SetCondition::kAlways) {
  return SetOptions{.condition = cond, .expiry_mode = ExpiryMode::kKeepTtl};
}

inline SetOptions IfNotExists(absl::Duration ttl = absl::ZeroDuration()) {
  if (ttl > absl::ZeroDuration()) {
    return ExpireAfter(ttl, SetCondition::kIfNotExists);
  }
  return SetOptions{.condition = SetCondition::kIfNotExists};
}

inline SetOptions IfExists(absl::Duration ttl = absl::ZeroDuration()) {
  if (ttl > absl::ZeroDuration()) {
    return ExpireAfter(ttl, SetCondition::kIfExists);
  }
  return SetOptions{.condition = SetCondition::kIfExists};
}

/** Structured outcome of `SET` (distinguishes applied vs conditional skip). */
struct SetResult {
  bool applied = false;
  std::optional<std::string> previous_value{};
};

/** Stream entry returned by XRANGE / XREAD / XREADGROUP / XAUTOCLAIM. */
struct StreamEntry {
  std::string id;
  std::vector<std::pair<std::string, std::string>> fields;
};

/** Result of a blocking list pop (`BLPOP` / `BRPOP`). */
template <typename ElemT = std::string>
struct PoppedItem {
  std::string key;
  ElemT value;
};

/** Result of `ZRANGE ... WITHSCORES`. */
template <typename MemberT = std::string>
struct ScoredMember {
  MemberT member;
  double score = 0.0;
};

// ---- Typed Command Builders ----

/** `GET key` -> `std::optional<T>` (missing = nullopt, empty string = ""). */
template <typename T = std::string>
TypedCommand<std::optional<T>> Get(const StringKey<T>& key) {
  TypedCommand<std::optional<T>> cmd;
  if (key.bytes().empty()) {
    cmd.encoded.build_error = absl::InvalidArgumentError("Redis key is empty");
    return cmd;
  }
  cmd.encoded.parts = {"GET", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return DecodeReply<std::optional<T>>(r); };
  return cmd;
}

inline TypedCommand<std::optional<std::string>> Get(const Key& key) {
  return Get(StringKey<std::string>(key));
}

/** `SET key value [NX|XX] [PX|PXAT|KEEPTTL] [GET]` -> `SetResult`. */
template <typename KeyT, typename ValT>
requires Encodable<ValT>
TypedCommand<SetResult> Set(const StringKey<KeyT>& key, const ValT& value,
                            SetOptions opts = {}) {
  TypedCommand<SetResult> cmd;
  if (key.bytes().empty()) {
    cmd.encoded.build_error = absl::InvalidArgumentError("Redis key is empty");
    return cmd;
  }
  auto encoded_val = EncodeValue(value);
  if (!encoded_val.ok()) {
    cmd.encoded.build_error = encoded_val.status();
    return cmd;
  }
  cmd.encoded.parts.reserve(7);
  cmd.encoded.parts.emplace_back("SET");
  cmd.encoded.parts.emplace_back(key.bytes());
  cmd.encoded.parts.push_back(std::move(*encoded_val));
  if (opts.condition == SetCondition::kIfNotExists) {
    cmd.encoded.parts.emplace_back("NX");
  } else if (opts.condition == SetCondition::kIfExists) {
    cmd.encoded.parts.emplace_back("XX");
  }
  if (opts.get_old) {
    cmd.encoded.parts.emplace_back("GET");
  }
  if (opts.expiry_mode == ExpiryMode::kExpireAfter) {
    if (opts.ttl <= absl::ZeroDuration() ||
        opts.ttl == absl::InfiniteDuration()) {
      cmd.encoded.build_error = absl::InvalidArgumentError(
          "SET ExpireAfter ttl must be positive and finite");
      return cmd;
    }
    const std::int64_t ms =
        std::max<std::int64_t>(1, absl::ToInt64Milliseconds(opts.ttl));
    cmd.encoded.parts.emplace_back("PX");
    cmd.encoded.parts.push_back(std::to_string(ms));
  } else if (opts.expiry_mode == ExpiryMode::kExpireAt) {
    if (opts.expire_at == absl::InfiniteFuture() ||
        opts.expire_at == absl::InfinitePast()) {
      cmd.encoded.build_error =
          absl::InvalidArgumentError("SET ExpireAt time must be finite");
      return cmd;
    }
    const std::int64_t ms = absl::ToUnixMillis(opts.expire_at);
    if (ms <= 0) {
      cmd.encoded.build_error =
          absl::InvalidArgumentError("SET ExpireAt timestamp must be > 0");
      return cmd;
    }
    cmd.encoded.parts.emplace_back("PXAT");
    cmd.encoded.parts.push_back(std::to_string(ms));
  } else if (opts.expiry_mode == ExpiryMode::kKeepTtl) {
    cmd.encoded.parts.emplace_back("KEEPTTL");
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  const bool want_old = opts.get_old;
  cmd.decode = [want_old](const Reply& r) -> absl::StatusOr<SetResult> {
    if (r.is_null()) {
      // With GET, null means key did not previously exist (still applied if
      // unconditional; without GET, null means NX/XX condition failed).
      return SetResult{.applied = want_old, .previous_value = std::nullopt};
    }
    auto sv = r.AsStringView();
    if (!sv.ok()) return sv.status();
    if (want_old) {
      return SetResult{.applied = true, .previous_value = std::string(*sv)};
    }
    return SetResult{.applied = (*sv == "OK"), .previous_value = std::nullopt};
  };
  return cmd;
}

template <typename ValT>
requires Encodable<ValT>
TypedCommand<SetResult> Set(const Key& key, const ValT& value,
                            SetOptions opts = {}) {
  return Set(StringKey<std::string>(key), value, opts);
}

/** `DEL key [key ...]` -> number of deleted keys. */
TypedCommand<std::int64_t> Del(const Key& key);
TypedCommand<std::int64_t> Del(absl::Span<const Key> keys);

/** `UNLINK key [key ...]` -> number of unlinked keys. */
TypedCommand<std::int64_t> Unlink(const Key& key);
TypedCommand<std::int64_t> Unlink(absl::Span<const Key> keys);

/** `EXISTS key` -> bool. */
TypedCommand<bool> Exists(const Key& key);

/** `PEXPIRE key ms` -> bool (whether expiry was set). */
TypedCommand<bool> Expire(const Key& key, absl::Duration ttl);

/** `PTTL key` -> remaining duration (`nullopt` if missing or no expiry). */
TypedCommand<std::optional<absl::Duration>> PTtl(const Key& key);

/** `INCRBY key delta` -> new value. */
TypedCommand<std::int64_t> Increment(const CounterKey& key,
                                     std::int64_t delta = 1);
/** `DECRBY key delta` -> new value. */
TypedCommand<std::int64_t> Decrement(const CounterKey& key,
                                     std::int64_t delta = 1);

/** `HGET key field` -> `std::optional<V>`. */
template <typename F = std::string, typename V = std::string>
TypedCommand<std::optional<V>> HGet(const HashKey<F, V>& key, const F& field) {
  TypedCommand<std::optional<V>> cmd;
  auto enc_f = EncodeValue(field);
  if (!enc_f.ok()) {
    cmd.encoded.build_error = enc_f.status();
    return cmd;
  }
  cmd.encoded.parts = {"HGET", std::string(key.bytes()), std::move(*enc_f)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return DecodeReply<std::optional<V>>(r); };
  return cmd;
}

/** `HSET key field value` -> number of fields added (0 if updated, 1 if new). */
template <typename F = std::string, typename V = std::string>
TypedCommand<std::int64_t> HSet(const HashKey<F, V>& key, const F& field,
                                const V& value) {
  TypedCommand<std::int64_t> cmd;
  auto enc_f = EncodeValue(field);
  if (!enc_f.ok()) {
    cmd.encoded.build_error = enc_f.status();
    return cmd;
  }
  auto enc_v = EncodeValue(value);
  if (!enc_v.ok()) {
    cmd.encoded.build_error = enc_v.status();
    return cmd;
  }
  cmd.encoded.parts = {"HSET", std::string(key.bytes()), std::move(*enc_f),
                       std::move(*enc_v)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `HDEL key field` -> number of fields removed. */
template <typename F = std::string, typename V = std::string>
TypedCommand<std::int64_t> HDel(const HashKey<F, V>& key, const F& field) {
  TypedCommand<std::int64_t> cmd;
  auto enc_f = EncodeValue(field);
  if (!enc_f.ok()) {
    cmd.encoded.build_error = enc_f.status();
    return cmd;
  }
  cmd.encoded.parts = {"HDEL", std::string(key.bytes()), std::move(*enc_f)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `HINCRBY key field delta` -> new value. */
template <typename F = std::string, typename V = std::string>
TypedCommand<std::int64_t> HIncrBy(const HashKey<F, V>& key, const F& field,
                                   std::int64_t delta) {
  TypedCommand<std::int64_t> cmd;
  auto enc_f = EncodeValue(field);
  if (!enc_f.ok()) {
    cmd.encoded.build_error = enc_f.status();
    return cmd;
  }
  cmd.encoded.parts = {"HINCRBY", std::string(key.bytes()), std::move(*enc_f),
                       std::to_string(delta)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `HGETALL key` -> vector of `(F, V)` pairs. */
template <typename F = std::string, typename V = std::string>
TypedCommand<std::vector<std::pair<F, V>>> HGetAll(const HashKey<F, V>& key) {
  TypedCommand<std::vector<std::pair<F, V>>> cmd;
  cmd.encoded.parts = {"HGETALL", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) -> absl::StatusOr<std::vector<std::pair<F, V>>> {
    auto elems = r.AsElements();
    if (!elems.ok()) return elems.status();
    if ((*elems)->size() % 2 != 0) {
      return absl::DataLossError("HGETALL reply has odd element count");
    }
    std::vector<std::pair<F, V>> out;
    out.reserve((*elems)->size() / 2);
    for (size_t i = 0; i < (*elems)->size(); i += 2) {
      auto fk = DecodeReply<F>((**elems)[i]);
      if (!fk.ok()) return fk.status();
      auto fv = DecodeReply<V>((**elems)[i + 1]);
      if (!fv.ok()) return fv.status();
      out.emplace_back(std::move(*fk), std::move(*fv));
    }
    return out;
  };
  return cmd;
}

/** `SADD key member` -> number added. */
template <typename M = std::string>
TypedCommand<std::int64_t> SAdd(const SetKey<M>& key, const M& member) {
  TypedCommand<std::int64_t> cmd;
  auto enc = EncodeValue(member);
  if (!enc.ok()) {
    cmd.encoded.build_error = enc.status();
    return cmd;
  }
  cmd.encoded.parts = {"SADD", std::string(key.bytes()), std::move(*enc)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `SREM key member` -> number removed. */
template <typename M = std::string>
TypedCommand<std::int64_t> SRem(const SetKey<M>& key, const M& member) {
  TypedCommand<std::int64_t> cmd;
  auto enc = EncodeValue(member);
  if (!enc.ok()) {
    cmd.encoded.build_error = enc.status();
    return cmd;
  }
  cmd.encoded.parts = {"SREM", std::string(key.bytes()), std::move(*enc)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `SMEMBERS key` -> `std::vector<M>`. */
template <typename M = std::string>
TypedCommand<std::vector<M>> Members(const SetKey<M>& key) {
  TypedCommand<std::vector<M>> cmd;
  cmd.encoded.parts = {"SMEMBERS", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) -> absl::StatusOr<std::vector<M>> {
    auto elems = r.AsElements();
    if (!elems.ok()) return elems.status();
    std::vector<M> out;
    out.reserve((*elems)->size());
    for (const Reply& child : **elems) {
      auto v = DecodeReply<M>(child);
      if (!v.ok()) return v.status();
      out.push_back(std::move(*v));
    }
    return out;
  };
  return cmd;
}

/** `ZADD key score member` -> number of new elements added. */
template <typename M = std::string>
TypedCommand<std::int64_t> ZAdd(const SortedSetKey<M>& key, double score,
                                const M& member) {
  TypedCommand<std::int64_t> cmd;
  auto enc_s = EncodeValue(score);
  if (!enc_s.ok()) {
    cmd.encoded.build_error = enc_s.status();
    return cmd;
  }
  auto enc_m = EncodeValue(member);
  if (!enc_m.ok()) {
    cmd.encoded.build_error = enc_m.status();
    return cmd;
  }
  cmd.encoded.parts = {"ZADD", std::string(key.bytes()), std::move(*enc_s),
                       std::move(*enc_m)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `ZREM key member` -> number of members removed. */
template <typename M = std::string>
TypedCommand<std::int64_t> ZRem(const SortedSetKey<M>& key, const M& member) {
  TypedCommand<std::int64_t> cmd;
  auto enc_m = EncodeValue(member);
  if (!enc_m.ok()) {
    cmd.encoded.build_error = enc_m.status();
    return cmd;
  }
  cmd.encoded.parts = {"ZREM", std::string(key.bytes()), std::move(*enc_m)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `ZREMRANGEBYSCORE key min max` -> number of members removed. */
template <typename M = std::string>
TypedCommand<std::int64_t> ZRemRangeByScore(const SortedSetKey<M>& key,
                                            std::string min_score,
                                            std::string max_score) {
  TypedCommand<std::int64_t> cmd;
  cmd.encoded.parts = {"ZREMRANGEBYSCORE", std::string(key.bytes()),
                       std::move(min_score), std::move(max_score)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `ZRANGE key start stop` -> vector of members. */
template <typename M = std::string>
TypedCommand<std::vector<M>> ZRange(const SortedSetKey<M>& key,
                                    std::int64_t start, std::int64_t stop) {
  TypedCommand<std::vector<M>> cmd;
  cmd.encoded.parts = {"ZRANGE", std::string(key.bytes()),
                       std::to_string(start), std::to_string(stop)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) -> absl::StatusOr<std::vector<M>> {
    auto elems = r.AsElements();
    if (!elems.ok()) return elems.status();
    std::vector<M> out;
    out.reserve((*elems)->size());
    for (const Reply& child : **elems) {
      auto v = DecodeReply<M>(child);
      if (!v.ok()) return v.status();
      out.push_back(std::move(*v));
    }
    return out;
  };
  return cmd;
}

/** `ZCARD key` -> cardinality. */
template <typename M = std::string>
TypedCommand<std::int64_t> ZCard(const SortedSetKey<M>& key) {
  TypedCommand<std::int64_t> cmd;
  cmd.encoded.parts = {"ZCARD", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `LPUSH` / `RPUSH` / `LPOP` / `RPOP` / `LLEN` / `LRANGE`. */
template <typename E = std::string>
TypedCommand<std::int64_t> LPush(const ListKey<E>& key, const E& value) {
  TypedCommand<std::int64_t> cmd;
  auto enc = EncodeValue(value);
  if (!enc.ok()) {
    cmd.encoded.build_error = enc.status();
    return cmd;
  }
  cmd.encoded.parts = {"LPUSH", std::string(key.bytes()), std::move(*enc)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

template <typename E = std::string>
TypedCommand<std::int64_t> RPush(const ListKey<E>& key, const E& value) {
  TypedCommand<std::int64_t> cmd;
  auto enc = EncodeValue(value);
  if (!enc.ok()) {
    cmd.encoded.build_error = enc.status();
    return cmd;
  }
  cmd.encoded.parts = {"RPUSH", std::string(key.bytes()), std::move(*enc)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

template <typename E = std::string>
TypedCommand<std::optional<E>> LPop(const ListKey<E>& key) {
  TypedCommand<std::optional<E>> cmd;
  cmd.encoded.parts = {"LPOP", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return DecodeReply<std::optional<E>>(r); };
  return cmd;
}

template <typename E = std::string>
TypedCommand<std::optional<E>> RPop(const ListKey<E>& key) {
  TypedCommand<std::optional<E>> cmd;
  cmd.encoded.parts = {"RPOP", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return DecodeReply<std::optional<E>>(r); };
  return cmd;
}

template <typename E = std::string>
TypedCommand<std::int64_t> LLen(const ListKey<E>& key) {
  TypedCommand<std::int64_t> cmd;
  cmd.encoded.parts = {"LLEN", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

/** `PUBLISH channel payload` -> subscriber count. */
TypedCommand<std::int64_t> Publish(const Channel& channel,
                                   std::string payload);

/** `PING` -> "PONG". */
TypedCommand<std::string> Ping();

/** `XADD key * field value ...` -> generated stream ID. */
TypedCommand<std::string> XAdd(
    const StreamKey& key,
    absl::Span<const std::pair<std::string, std::string>> fields,
    std::string entry_id = "*", std::optional<std::int64_t> max_len = std::nullopt);

/** `XGROUP CREATE key group id MKSTREAM` (returns false on BUSYGROUP if `ignore_exists`). */
TypedCommand<bool> XGroupCreate(const StreamKey& key, std::string group,
                                std::string start_id = "0",
                                bool mkstream = true);

/** `XACK key group id [id ...]` -> acknowledged count. */
TypedCommand<std::int64_t> XAck(const StreamKey& key, std::string group,
                                absl::Span<const std::string> ids);

/** `XLEN key` -> stream length. */
TypedCommand<std::int64_t> XLen(const StreamKey& key);

/**
 * Blocking list pop (`BLPOP key timeout`).
 * Rounds bounded non-zero timeouts conservatively up to >= 1ms (or fractional
 * seconds in Redis 6+) so a bounded wait NEVER accidentally becomes `0`
 * (infinite wait in Redis)!
 */
template <typename E = std::string>
BlockingCommand<std::optional<PoppedItem<E>>> BLPop(
    const ListKey<E>& key, absl::Duration server_timeout) {
  BlockingCommand<std::optional<PoppedItem<E>>> cmd;
  if (server_timeout <= absl::ZeroDuration() ||
      server_timeout == absl::InfiniteDuration()) {
    cmd.encoded.build_error = absl::InvalidArgumentError(
        "BLPOP server_timeout must be strictly positive and finite (use a "
        "bounded timeout rather than 0/infinite)");
    return cmd;
  }
  const double secs =
      std::max(0.001, absl::FDivDuration(server_timeout, absl::Seconds(1)));
  auto enc_t = EncodeValue(secs);
  if (!enc_t.ok()) {
    cmd.encoded.build_error = enc_t.status();
    return cmd;
  }
  cmd.server_timeout = server_timeout;
  cmd.encoded.parts = {"BLPOP", std::string(key.bytes()), std::move(*enc_t)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode =
      [](const Reply& r) -> absl::StatusOr<std::optional<PoppedItem<E>>> {
    if (r.is_null()) {
      return std::nullopt;
    }
    auto elems = r.AsElements();
    if (!elems.ok()) return elems.status();
    if ((*elems)->size() != 2) {
      return absl::DataLossError("BLPOP reply does not have two elements");
    }
    auto k = (**elems)[0].AsString();
    if (!k.ok()) return k.status();
    auto v = DecodeReply<E>((**elems)[1]);
    if (!v.ok()) return v.status();
    return PoppedItem<E>{.key = std::move(*k), .value = std::move(*v)};
  };
  return cmd;
}

/** Blocking `XREADGROUP GROUP group consumer COUNT n BLOCK ms STREAMS key id`. */
BlockingCommand<std::vector<StreamEntry>> XReadGroupBlock(
    const StreamKey& key, std::string group, std::string consumer,
    absl::Duration block_timeout, std::int64_t count = 1,
    std::string start_id = ">");

/**
 * Explicit pipeline batching multiple non-blocking commands into a single
 * loop submission and write flush. Pipeline submission does NOT imply
 * atomicity; every entry receives an independent `absl::StatusOr<Reply>` with
 * its own `DispatchState`.
 */
class Pipeline {
 public:
  void Add(EncodedCommand cmd) { commands_.push_back(std::move(cmd)); }

  template <typename ResultT>
  void Add(TypedCommand<ResultT> cmd) {
    commands_.push_back(std::move(cmd.encoded));
  }

  void AddRaw(std::vector<std::string> parts);

  void AddScript(const TrustedScript& script,
                 absl::Span<const std::string> keys,
                 std::vector<std::string> args);

  [[nodiscard]] size_t size() const noexcept { return commands_.size(); }
  [[nodiscard]] bool empty() const noexcept { return commands_.empty(); }
  [[nodiscard]] const std::vector<EncodedCommand>& commands() const noexcept {
    return commands_;
  }
  [[nodiscard]] std::vector<EncodedCommand>& mutable_commands() noexcept {
    return commands_;
  }

 private:
  std::vector<EncodedCommand> commands_;
};

/** Helper to encode a TrustedScript invocation into an EncodedCommand. */
EncodedCommand EncodeScriptCommand(const TrustedScript& script,
                                   absl::Span<const std::string> keys,
                                   std::vector<std::string> args);

}  // namespace a11::redis

#endif  // A11_REDIS_COMMAND_H_
