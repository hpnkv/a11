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

#include "redis/command.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <openssl/sha.h>

#include "redis/key.h"
#include "redis/outcome.h"

namespace a11::redis {

std::string ComputeScriptSha1Hex(std::string_view source) {
  std::array<unsigned char, SHA_DIGEST_LENGTH> digest{};
  SHA1(reinterpret_cast<const unsigned char*>(source.data()), source.size(),
       digest.data());
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex(digest.size() * 2, '\0');
  for (size_t i = 0; i < digest.size(); ++i) {
    hex[i * 2] = kHex[digest[i] >> 4U];
    hex[i * 2 + 1] = kHex[digest[i] & 0x0fU];
  }
  return hex;
}

namespace {

enum class KeySpecKind : std::uint8_t {
  kNone = 0,
  kArg1 = 1,          // Single key at index 1
  kAllFrom1 = 2,      // Every argument from index 1..N-1 is a key (DEL, MGET, EXISTS)
  kStep2From1 = 3,    // Alternating key/value from index 1 (MSET, MSETNX)
  kArg1And2 = 4,      // Keys at indices 1 and 2 (RENAME, COPY, LMOVE, SMOVE)
  kNumKeysAt2 = 5,    // EVAL / EVALSHA: argv[2] = numkeys, keys at 3..3+numkeys-1
  kStreamsKeyword = 6, // XREAD / XREADGROUP: keys follow STREAMS keyword (first half)
  kBlockingList = 7,  // BLPOP / BRPOP / BZPOPMIN / BZPOPMAX: keys at 1..N-2
  kNumKeysAt1 = 8,    // ZUNIONSTORE / ZINTERSTORE / BLMPOP / BZMPOP: numkeys at 1 or 2
};

struct StaticCommandEntry {
  std::string_view name;
  bool read_only = false;
  ReplayPolicy replay = ReplayPolicy::kSafeBeforeExecution;
  bool blocking = false;
  bool mutates_connection = false;
  bool sensitive = false;
  bool admin_only = false;
  KeySpecKind key_spec = KeySpecKind::kNone;
};

const absl::flat_hash_map<std::string_view, StaticCommandEntry>&
GetCommandTable() {
  static const auto* table = [] {
    auto* m = new absl::flat_hash_map<std::string_view, StaticCommandEntry>();
    auto add = [&](StaticCommandEntry e) { m->emplace(e.name, e); };

    // Connection / session / transaction mutators (forbidden on shared conn)
    add({"MULTI", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"EXEC", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"DISCARD", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"WATCH", true, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kAllFrom1});
    add({"UNWATCH", true, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"AUTH", false, ReplayPolicy::kNever, false, true, true, false, KeySpecKind::kNone});
    add({"SELECT", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"HELLO", false, ReplayPolicy::kNever, false, true, true, false, KeySpecKind::kNone});
    add({"CLIENT", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"SUBSCRIBE", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"PSUBSCRIBE", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"SSUBSCRIBE", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kAllFrom1});
    add({"UNSUBSCRIBE", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"PUNSUBSCRIBE", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"SUNSUBSCRIBE", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kAllFrom1});
    add({"MONITOR", true, ReplayPolicy::kNever, true, true, false, true, KeySpecKind::kNone});
    add({"RESET", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"QUIT", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});

    // Blocking commands (require BlockingLease)
    add({"BLPOP", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kBlockingList});
    add({"BRPOP", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kBlockingList});
    add({"BLMOVE", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kArg1And2});
    add({"BRPOPLPUSH", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kArg1And2});
    add({"BLMPOP", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kNumKeysAt2});
    add({"BZPOPMIN", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kBlockingList});
    add({"BZPOPMAX", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kBlockingList});
    add({"BZMPOP", false, ReplayPolicy::kNever, true, false, false, false, KeySpecKind::kNumKeysAt2});
    add({"WAIT", true, ReplayPolicy::kSafeBeforeExecution, true, false, false, false, KeySpecKind::kNone});
    add({"WAITAOF", true, ReplayPolicy::kSafeBeforeExecution, true, false, false, false, KeySpecKind::kNone});

    // Strings & counters
    add({"GET", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"MGET", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kAllFrom1});
    add({"SET", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"SETEX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"PSETEX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"SETNX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"MSET", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kStep2From1});
    add({"MSETNX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kStep2From1});
    add({"GETDEL", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"GETEX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"GETSET", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"APPEND", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"STRLEN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"INCR", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"INCRBY", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"INCRBYFLOAT", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"DECR", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"DECRBY", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});

    // Keys & expiration
    add({"DEL", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kAllFrom1});
    add({"UNLINK", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kAllFrom1});
    add({"EXISTS", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kAllFrom1});
    add({"TYPE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"EXPIRE", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"PEXPIRE", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"EXPIREAT", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"PEXPIREAT", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"PERSIST", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"TTL", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"PTTL", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"RENAME", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1And2});
    add({"RENAMENX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1And2});
    add({"COPY", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1And2});
    add({"SCAN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"KEYS", true, ReplayPolicy::kIdempotent, false, false, false, true, KeySpecKind::kNone});

    // Hashes
    add({"HGET", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HMGET", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HGETALL", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HEXISTS", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HLEN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HKEYS", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HVALS", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HSCAN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"HSET", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"HMSET", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"HSETNX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"HDEL", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"HINCRBY", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"HINCRBYFLOAT", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});

    // Sets
    add({"SADD", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"SREM", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"SPOP", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"SMEMBERS", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"SISMEMBER", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"SMISMEMBER", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"SCARD", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"SSCAN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});

    // Sorted Sets
    add({"ZADD", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"ZREM", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"ZINCRBY", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"ZREMRANGEBYSCORE", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"ZREMRANGEBYRANK", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"ZPOPMIN", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"ZPOPMAX", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"ZRANGE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"ZREVRANGE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"ZRANGEBYSCORE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"ZCARD", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"ZSCORE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"ZRANK", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"ZSCAN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});

    // Lists
    add({"LPUSH", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"RPUSH", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"LPOP", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"RPOP", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"LREM", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"LTRIM", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"LSET", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"LMOVE", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1And2});
    add({"LLEN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"LRANGE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"LINDEX", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});

    // Streams
    add({"XADD", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"XDEL", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"XTRIM", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"XSETID", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"XACK", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"XCLAIM", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"XAUTOCLAIM", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"XGROUP", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kNone});
    add({"XRANGE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"XREVRANGE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"XLEN", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"XPENDING", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kArg1});
    add({"XINFO", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"XREAD", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kStreamsKeyword});
    add({"XREADGROUP", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kStreamsKeyword});

    // Pub/Sub publish
    add({"PUBLISH", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kNone});
    add({"SPUBLISH", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kArg1});
    add({"PUBSUB", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});

    // Scripting
    add({"EVAL", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kNumKeysAt2});
    add({"EVALSHA", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kNumKeysAt2});
    add({"EVAL_RO", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNumKeysAt2});
    add({"EVALSHA_RO", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNumKeysAt2});
    add({"SCRIPT", false, ReplayPolicy::kSafeBeforeExecution, false, false, false, false, KeySpecKind::kNone});

    // Server / diagnostics / cluster
    add({"PING", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"ECHO", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"TIME", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"INFO", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"DBSIZE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"ROLE", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"CLUSTER", true, ReplayPolicy::kIdempotent, false, false, false, false, KeySpecKind::kNone});
    add({"ASKING", false, ReplayPolicy::kNever, false, true, false, false, KeySpecKind::kNone});
    add({"FLUSHDB", false, ReplayPolicy::kNever, false, false, false, true, KeySpecKind::kNone});
    add({"FLUSHALL", false, ReplayPolicy::kNever, false, false, false, true, KeySpecKind::kNone});
    add({"CONFIG", false, ReplayPolicy::kNever, false, false, true, true, KeySpecKind::kNone});
    add({"ACL", false, ReplayPolicy::kNever, false, false, true, true, KeySpecKind::kNone});
    add({"DEBUG", false, ReplayPolicy::kNever, false, false, false, true, KeySpecKind::kNone});
    add({"SHUTDOWN", false, ReplayPolicy::kNever, false, true, false, true, KeySpecKind::kNone});
    return m;
  }();
  return *table;
}

bool ParseNonNegSize(std::string_view sv, size_t* out) {
  if (sv.empty()) return false;
  size_t val = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
  *out = val;
  return true;
}

}  // namespace

CommandDescriptor ClassifyCommand(absl::Span<const std::string> parts) {
  CommandDescriptor desc;
  if (parts.empty() || parts[0].empty()) {
    return desc;
  }
  const std::string upper = absl::AsciiStrToUpper(parts[0]);
  const auto& table = GetCommandTable();
  const auto it = table.find(upper);
  if (it == table.end()) {
    desc.is_known = false;
    desc.replay_policy = ReplayPolicy::kNever;
    return desc;
  }
  const StaticCommandEntry& entry = it->second;
  desc.canonical_name = entry.name;
  desc.is_known = true;
  desc.read_only = entry.read_only;
  desc.replay_policy = entry.replay;
  desc.blocking = entry.blocking;
  desc.mutates_connection = entry.mutates_connection;
  desc.sensitive = entry.sensitive;
  desc.admin_only = entry.admin_only;

  // Subcommand / option-dependent overrides:
  if (upper == "CLIENT" && parts.size() >= 2) {
    const std::string sub = absl::AsciiStrToUpper(parts[1]);
    if (sub == "LIST" || sub == "INFO" || sub == "ID" || sub == "GETNAME") {
      desc.read_only = true;
      desc.mutates_connection = false;
      desc.replay_policy = ReplayPolicy::kIdempotent;
    }
  } else if (upper == "XGROUP" && parts.size() >= 3) {
    desc.key_indices.push_back(2);
  } else if (upper == "XINFO" && parts.size() >= 3) {
    const std::string sub = absl::AsciiStrToUpper(parts[1]);
    if (sub == "STREAM" || sub == "GROUPS" || sub == "CONSUMERS") {
      desc.key_indices.push_back(2);
    }
  } else if (upper == "XREAD" || upper == "XREADGROUP") {
    for (size_t i = 1; i < parts.size(); ++i) {
      if (absl::EqualsIgnoreCase(parts[i], "STREAMS")) {
        const size_t remaining = parts.size() - (i + 1);
        const size_t nkeys = remaining / 2;
        for (size_t k = 0; k < nkeys; ++k) {
          desc.key_indices.push_back(i + 1 + k);
        }
        break;
      }
      if (absl::EqualsIgnoreCase(parts[i], "BLOCK")) {
        desc.blocking = true;
        desc.replay_policy = ReplayPolicy::kNever;
      }
    }
  }

  // Extract key indices per KeySpecKind if not already populated above.
  if (desc.key_indices.empty()) {
    switch (entry.key_spec) {
      case KeySpecKind::kNone:
        break;
      case KeySpecKind::kArg1:
        if (parts.size() >= 2) desc.key_indices.push_back(1);
        break;
      case KeySpecKind::kAllFrom1:
        for (size_t i = 1; i < parts.size(); ++i) desc.key_indices.push_back(i);
        break;
      case KeySpecKind::kStep2From1:
        for (size_t i = 1; i < parts.size(); i += 2) {
          desc.key_indices.push_back(i);
        }
        break;
      case KeySpecKind::kArg1And2:
        if (parts.size() >= 2) desc.key_indices.push_back(1);
        if (parts.size() >= 3) desc.key_indices.push_back(2);
        break;
      case KeySpecKind::kNumKeysAt2:
        if (parts.size() >= 3) {
          size_t nkeys = 0;
          if (ParseNonNegSize(parts[2], &nkeys)) {
            const size_t end = std::min(parts.size(), size_t{3} + nkeys);
            for (size_t i = 3; i < end; ++i) desc.key_indices.push_back(i);
          }
        }
        break;
      case KeySpecKind::kBlockingList:
        if (parts.size() >= 3) {
          for (size_t i = 1; i + 1 < parts.size(); ++i) {
            desc.key_indices.push_back(i);
          }
        }
        break;
      case KeySpecKind::kStreamsKeyword:
        break;
      case KeySpecKind::kNumKeysAt1:
        if (parts.size() >= 2) {
          size_t nkeys = 0;
          if (ParseNonNegSize(parts[1], &nkeys)) {
            const size_t end = std::min(parts.size(), size_t{2} + nkeys);
            for (size_t i = 2; i < end; ++i) desc.key_indices.push_back(i);
          }
        }
        break;
    }
  }

  if (desc.key_indices.size() == 1) {
    desc.routing = CommandRouting::kSingleSlot;
  } else if (desc.key_indices.size() > 1) {
    desc.routing = CommandRouting::kMultiKeySameSlot;
  } else {
    desc.routing = CommandRouting::kAnyNode;
  }
  return desc;
}

absl::Status ValidateSharedConnectionCommand(
    const CommandDescriptor& descriptor, bool allow_unsafe_raw) {
  if (descriptor.mutates_connection) {
    return WithDispatchState(
        absl::FailedPreconditionError(absl::StrCat(
            "Redis command '", descriptor.canonical_name,
            "' mutates connection state and is forbidden on the shared "
            "multiplexed connection; use BeginTransaction(), Subscribe(), or "
            "ClientOptions instead")),
        DispatchState::kNotSubmitted);
  }
  if (descriptor.blocking) {
    return WithDispatchState(
        absl::FailedPreconditionError(absl::StrCat(
            "Blocking Redis command '", descriptor.canonical_name,
            "' is forbidden on the shared multiplexed connection; use "
            "ExecuteBlocking() or AcquireBlocking()")),
        DispatchState::kNotSubmitted);
  }
  if (!descriptor.is_known && !allow_unsafe_raw) {
    return WithDispatchState(
        absl::PermissionDeniedError(
            "Unrecognized Redis command is rejected by execution policy; use a "
            "typed command or explicitly enable unsafe raw commands"),
        DispatchState::kNotSubmitted);
  }
  return absl::OkStatus();
}

absl::StatusOr<std::optional<std::uint16_t>> ResolveSingleClusterSlot(
    absl::Span<const std::string> parts, const CommandDescriptor& descriptor) {
  if (descriptor.key_indices.empty()) {
    return std::optional<std::uint16_t>{std::nullopt};
  }
  std::optional<std::uint16_t> slot;
  for (size_t idx : descriptor.key_indices) {
    if (idx >= parts.size()) continue;
    if (parts[idx].empty()) continue;
    const std::uint16_t key_slot = KeySlot(parts[idx]);
    if (!slot.has_value()) {
      slot = key_slot;
    } else if (*slot != key_slot) {
      return WithDispatchState(
          absl::InvalidArgumentError(
              "Multi-key Redis operation touches keys in different cluster "
              "hash slots; co-locate keys with a shared HashTag"),
          DispatchState::kNotSubmitted);
    }
  }
  return slot;
}

TypedCommand<std::int64_t> Del(const Key& key) {
  return Del(absl::MakeConstSpan(&key, 1));
}

TypedCommand<std::int64_t> Del(absl::Span<const Key> keys) {
  TypedCommand<std::int64_t> cmd;
  if (keys.empty()) {
    cmd.encoded.build_error =
        absl::InvalidArgumentError("DEL requires at least one key");
    return cmd;
  }
  cmd.encoded.parts.reserve(keys.size() + 1);
  cmd.encoded.parts.emplace_back("DEL");
  for (const Key& k : keys) {
    cmd.encoded.parts.emplace_back(k.bytes());
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

TypedCommand<std::int64_t> Unlink(const Key& key) {
  return Unlink(absl::MakeConstSpan(&key, 1));
}

TypedCommand<std::int64_t> Unlink(absl::Span<const Key> keys) {
  TypedCommand<std::int64_t> cmd;
  if (keys.empty()) {
    cmd.encoded.build_error =
        absl::InvalidArgumentError("UNLINK requires at least one key");
    return cmd;
  }
  cmd.encoded.parts.reserve(keys.size() + 1);
  cmd.encoded.parts.emplace_back("UNLINK");
  for (const Key& k : keys) {
    cmd.encoded.parts.emplace_back(k.bytes());
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

TypedCommand<bool> Exists(const Key& key) {
  TypedCommand<bool> cmd;
  cmd.encoded.parts = {"EXISTS", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) -> absl::StatusOr<bool> {
    auto n = r.AsInteger();
    if (!n.ok()) return n.status();
    return *n > 0;
  };
  return cmd;
}

TypedCommand<bool> Expire(const Key& key, absl::Duration ttl) {
  TypedCommand<bool> cmd;
  if (ttl <= absl::ZeroDuration() || ttl == absl::InfiniteDuration()) {
    cmd.encoded.build_error =
        absl::InvalidArgumentError("EXPIRE ttl must be positive and finite");
    return cmd;
  }
  const std::int64_t ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(ttl));
  cmd.encoded.parts = {"PEXPIRE", std::string(key.bytes()), std::to_string(ms)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) -> absl::StatusOr<bool> {
    auto n = r.AsInteger();
    if (!n.ok()) return n.status();
    return *n == 1;
  };
  return cmd;
}

TypedCommand<std::optional<absl::Duration>> PTtl(const Key& key) {
  TypedCommand<std::optional<absl::Duration>> cmd;
  cmd.encoded.parts = {"PTTL", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode =
      [](const Reply& r) -> absl::StatusOr<std::optional<absl::Duration>> {
    auto ms = r.AsInteger();
    if (!ms.ok()) return ms.status();
    if (*ms < 0) return std::nullopt;
    return absl::Milliseconds(*ms);
  };
  return cmd;
}

TypedCommand<std::int64_t> Increment(const CounterKey& key,
                                     std::int64_t delta) {
  TypedCommand<std::int64_t> cmd;
  if (delta == 1) {
    cmd.encoded.parts = {"INCR", std::string(key.bytes())};
  } else {
    cmd.encoded.parts = {"INCRBY", std::string(key.bytes()),
                         std::to_string(delta)};
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

TypedCommand<std::int64_t> Decrement(const CounterKey& key,
                                     std::int64_t delta) {
  TypedCommand<std::int64_t> cmd;
  if (delta == 1) {
    cmd.encoded.parts = {"DECR", std::string(key.bytes())};
  } else {
    cmd.encoded.parts = {"DECRBY", std::string(key.bytes()),
                         std::to_string(delta)};
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

TypedCommand<std::int64_t> Publish(const Channel& channel,
                                   std::string payload) {
  TypedCommand<std::int64_t> cmd;
  cmd.encoded.parts = {"PUBLISH", std::string(channel.bytes()),
                       std::move(payload)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

TypedCommand<std::string> Ping() {
  TypedCommand<std::string> cmd;
  cmd.encoded.parts = {"PING"};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsString(); };
  return cmd;
}

TypedCommand<std::string> XAdd(
    const StreamKey& key,
    absl::Span<const std::pair<std::string, std::string>> fields,
    std::string entry_id, std::optional<std::int64_t> max_len) {
  TypedCommand<std::string> cmd;
  if (fields.empty()) {
    cmd.encoded.build_error =
        absl::InvalidArgumentError("XADD requires at least one field/value");
    return cmd;
  }
  cmd.encoded.parts.reserve(3 + (max_len.has_value() ? 3 : 0) +
                            fields.size() * 2);
  cmd.encoded.parts.emplace_back("XADD");
  cmd.encoded.parts.emplace_back(key.bytes());
  if (max_len.has_value()) {
    cmd.encoded.parts.emplace_back("MAXLEN");
    cmd.encoded.parts.emplace_back("~");
    cmd.encoded.parts.push_back(std::to_string(*max_len));
  }
  cmd.encoded.parts.push_back(std::move(entry_id));
  for (const auto& [k, v] : fields) {
    cmd.encoded.parts.push_back(k);
    cmd.encoded.parts.push_back(v);
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsString(); };
  return cmd;
}

TypedCommand<bool> XGroupCreate(const StreamKey& key, std::string group,
                                std::string start_id, bool mkstream) {
  TypedCommand<bool> cmd;
  cmd.encoded.parts = {"XGROUP", "CREATE", std::string(key.bytes()),
                       std::move(group), std::move(start_id)};
  if (mkstream) {
    cmd.encoded.parts.emplace_back("MKSTREAM");
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) -> absl::StatusOr<bool> {
    auto s = r.AsStringView();
    if (!s.ok()) return s.status();
    return *s == "OK";
  };
  return cmd;
}

TypedCommand<std::int64_t> XAck(const StreamKey& key, std::string group,
                                absl::Span<const std::string> ids) {
  TypedCommand<std::int64_t> cmd;
  if (ids.empty()) {
    cmd.encoded.build_error =
        absl::InvalidArgumentError("XACK requires at least one entry ID");
    return cmd;
  }
  cmd.encoded.parts.reserve(3 + ids.size());
  cmd.encoded.parts.emplace_back("XACK");
  cmd.encoded.parts.emplace_back(key.bytes());
  cmd.encoded.parts.push_back(std::move(group));
  for (const std::string& id : ids) {
    cmd.encoded.parts.push_back(id);
  }
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

TypedCommand<std::int64_t> XLen(const StreamKey& key) {
  TypedCommand<std::int64_t> cmd;
  cmd.encoded.parts = {"XLEN", std::string(key.bytes())};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) { return r.AsInteger(); };
  return cmd;
}

BlockingCommand<std::vector<StreamEntry>> XReadGroupBlock(
    const StreamKey& key, std::string group, std::string consumer,
    absl::Duration block_timeout, std::int64_t count, std::string start_id) {
  BlockingCommand<std::vector<StreamEntry>> cmd;
  if (block_timeout <= absl::ZeroDuration() ||
      block_timeout == absl::InfiniteDuration()) {
    cmd.encoded.build_error = absl::InvalidArgumentError(
        "XREADGROUP BLOCK timeout must be strictly positive and finite");
    return cmd;
  }
  if (count <= 0) {
    cmd.encoded.build_error =
        absl::InvalidArgumentError("XREADGROUP COUNT must be > 0");
    return cmd;
  }
  const std::int64_t ms =
      std::max<std::int64_t>(1, absl::ToInt64Milliseconds(block_timeout));
  cmd.server_timeout = block_timeout;
  cmd.encoded.parts = {"XREADGROUP",   "GROUP",
                       std::move(group), std::move(consumer),
                       "COUNT",        std::to_string(count),
                       "BLOCK",        std::to_string(ms),
                       "STREAMS",      std::string(key.bytes()),
                       std::move(start_id)};
  cmd.encoded.descriptor = ClassifyCommand(cmd.encoded.parts);
  cmd.decode = [](const Reply& r) -> absl::StatusOr<std::vector<StreamEntry>> {
    std::vector<StreamEntry> out;
    if (r.is_null()) {
      return out;
    }
    auto top = r.AsElements();
    if (!top.ok()) return top.status();
    // RESP2: [[stream_key, [[id, [f, v, ...]], ...]]]
    // RESP3 map: [stream_key, [[id, [f, v, ...]], ...]]
    const std::vector<Reply>* entries = nullptr;
    if (r.type() == ReplyType::kMap) {
      if ((*top)->size() >= 2) {
        auto e = (**top)[1].AsElements();
        if (!e.ok()) return e.status();
        entries = *e;
      }
    } else if (!(*top)->empty()) {
      auto stream_pair = (**top)[0].AsElements();
      if (!stream_pair.ok()) return stream_pair.status();
      if ((*stream_pair)->size() >= 2) {
        auto e = (**stream_pair)[1].AsElements();
        if (!e.ok()) return e.status();
        entries = *e;
      }
    }
    if (entries == nullptr) {
      return out;
    }
    out.reserve(entries->size());
    for (const Reply& entry_reply : *entries) {
      auto pair = entry_reply.AsElements();
      if (!pair.ok() || (*pair)->size() < 2) {
        return absl::DataLossError("Malformed XREADGROUP stream entry");
      }
      auto id = (**pair)[0].AsString();
      if (!id.ok()) return id.status();
      auto fvs = (**pair)[1].AsElements();
      if (!fvs.ok() || (*fvs)->size() % 2 != 0) {
        return absl::DataLossError("Malformed XREADGROUP entry field list");
      }
      StreamEntry entry;
      entry.id = std::move(*id);
      entry.fields.reserve((*fvs)->size() / 2);
      for (size_t i = 0; i < (*fvs)->size(); i += 2) {
        auto fk = (**fvs)[i].AsString();
        auto fv = (**fvs)[i + 1].AsString();
        if (!fk.ok() || !fv.ok()) {
          return absl::DataLossError("Non-string field in XREADGROUP entry");
        }
        entry.fields.emplace_back(std::move(*fk), std::move(*fv));
      }
      out.push_back(std::move(entry));
    }
    return out;
  };
  return cmd;
}

EncodedCommand EncodeScriptCommand(const TrustedScript& script,
                                   absl::Span<const std::string> keys,
                                   std::vector<std::string> args) {
  EncodedCommand cmd;
  if (script.expected_key_count().has_value() &&
      keys.size() != *script.expected_key_count()) {
    cmd.build_error = absl::InvalidArgumentError(absl::StrCat(
        "TrustedScript '", script.name(), "' expects ",
        *script.expected_key_count(), " keys, got ", keys.size()));
    return cmd;
  }
  cmd.parts.reserve(3 + keys.size() + args.size());
  cmd.parts.emplace_back("EVALSHA");
  cmd.parts.push_back(script.sha1());
  cmd.parts.push_back(std::to_string(keys.size()));
  for (const std::string& k : keys) {
    cmd.parts.push_back(k);
  }
  for (std::string& a : args) {
    cmd.parts.push_back(std::move(a));
  }
  cmd.descriptor = ClassifyCommand(cmd.parts);
  cmd.descriptor.read_only = script.read_only();
  cmd.descriptor.replay_policy = script.replay_policy();
  cmd.fallback_script = script.source();
  cmd.observability_name = script.name();
  return cmd;
}

void Pipeline::AddRaw(std::vector<std::string> parts) {
  EncodedCommand cmd;
  if (parts.empty() || parts.front().empty()) {
    cmd.build_error =
        absl::InvalidArgumentError("Redis command must not be empty");
  } else {
    cmd.parts.reserve(parts.size());
    for (std::string& p : parts) {
      cmd.parts.push_back(std::move(p));
    }
    cmd.descriptor = ClassifyCommand(cmd.parts);
  }
  commands_.push_back(std::move(cmd));
}

void Pipeline::AddScript(const TrustedScript& script,
                         absl::Span<const std::string> keys,
                         std::vector<std::string> args) {
  commands_.push_back(EncodeScriptCommand(script, keys, std::move(args)));
}

}  // namespace a11::redis
