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
 * @brief Immutable compile-time and host-approved Lua script descriptors with
 *        precomputed SHA-1 cache identifiers and declared replay/routing policy.
 */

#ifndef A11_REDIS_SCRIPT_H_
#define A11_REDIS_SCRIPT_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "thread/boost_primitives.h"

namespace a11::redis {

/** Conservative replay policy for Redis commands and Lua scripts. */
enum class ReplayPolicy : std::uint8_t {
  /** Never automatically replay after socket handoff (default for writes/scripts). */
  kNever = 0,
  /** Safe to retry only when guaranteed not submitted or rejected before execution (e.g. MOVED/ASK/NOSCRIPT). */
  kSafeBeforeExecution = 1,
  /** Pure read-only or provably idempotent operation safe to retry within budget. */
  kIdempotent = 2,
};

/** Provenance of a Redis Lua script. */
enum class ScriptProvenance : std::uint8_t {
  kCompileTime = 0,
  kApprovedRegistry = 1,
};

/** Compile-time immutable Lua source wrapper (NTTP). */
template <size_t N>
struct FixedLuaString {
  static_assert(N >= 1, "FixedLuaString must be NUL-terminated");
  char data[N]{};

  consteval FixedLuaString(const char (&lit)[N]) noexcept {
    std::copy_n(lit, N, data);
  }

  [[nodiscard]] constexpr std::string_view view() const noexcept {
    return std::string_view(data, N - 1);
  }
};

/** Compute lowercase 40-hex-character SHA-1 digest used by Redis EVALSHA cache. */
std::string ComputeScriptSha1Hex(std::string_view source);

/**
 * Immutable, trusted Lua script handle.
 *
 * The SHA-1 digest is derived from the exact immutable source used for NOSCRIPT
 * fallback. It is treated strictly as a Redis script-cache identifier, never as
 * proof of trust. Ordinary callers construct TrustedScript via `FromLiteral`
 * (compile-time source) or retrieve vetted deployment scripts from a sealed
 * `ApprovedScriptRegistry`.
 */
class TrustedScript {
 public:
  struct Spec {
    std::string name;
    ReplayPolicy replay_policy = ReplayPolicy::kSafeBeforeExecution;
    bool read_only = false;
    std::optional<size_t> expected_key_count{};
  };

  /** Construct a compile-time trusted Lua script from a string literal. */
  template <FixedLuaString Source>
  static TrustedScript FromLiteral(Spec spec) {
    static_assert(!Source.view().empty(), "Lua script source must not be empty");
    auto shared_src = std::make_shared<const std::string>(Source.view());
    std::string sha1 = ComputeScriptSha1Hex(*shared_src);
    return TrustedScript(std::move(spec.name), std::move(shared_src),
                         std::move(sha1), ScriptProvenance::kCompileTime,
                         spec.replay_policy, spec.read_only,
                         spec.expected_key_count);
  }

  /**
   * Construct a compile-time trusted Lua script from an `inline constexpr
   * std::string_view` constant (e.g. `kRedisChunkStoreScript`).
   */
  template <const std::string_view& Source>
  static TrustedScript FromConstexprView(Spec spec) {
    static_assert(!Source.empty(), "Lua script source must not be empty");
    auto shared_src = std::make_shared<const std::string>(Source);
    std::string sha1 = ComputeScriptSha1Hex(*shared_src);
    return TrustedScript(std::move(spec.name), std::move(shared_src),
                         std::move(sha1), ScriptProvenance::kCompileTime,
                         spec.replay_policy, spec.read_only,
                         spec.expected_key_count);
  }

  [[nodiscard]] const std::string& name() const noexcept { return name_; }
  [[nodiscard]] const std::string& sha1() const noexcept { return sha1_; }
  [[nodiscard]] const std::shared_ptr<const std::string>& source()
      const noexcept {
    return source_;
  }
  [[nodiscard]] ScriptProvenance provenance() const noexcept {
    return provenance_;
  }
  [[nodiscard]] ReplayPolicy replay_policy() const noexcept {
    return replay_policy_;
  }
  [[nodiscard]] bool read_only() const noexcept { return read_only_; }
  [[nodiscard]] std::optional<size_t> expected_key_count() const noexcept {
    return expected_key_count_;
  }

 private:
  friend class ApprovedScriptRegistry;

  TrustedScript(std::string name, std::shared_ptr<const std::string> source,
                std::string sha1, ScriptProvenance provenance,
                ReplayPolicy replay_policy, bool read_only,
                std::optional<size_t> expected_key_count)
      : name_(std::move(name)),
        source_(std::move(source)),
        sha1_(std::move(sha1)),
        provenance_(provenance),
        replay_policy_(replay_policy),
        read_only_(read_only),
        expected_key_count_(expected_key_count) {}

  std::string name_;
  std::shared_ptr<const std::string> source_;
  std::string sha1_;
  ScriptProvenance provenance_ = ScriptProvenance::kCompileTime;
  ReplayPolicy replay_policy_ = ReplayPolicy::kSafeBeforeExecution;
  bool read_only_ = false;
  std::optional<size_t> expected_key_count_{};
};

/**
 * Host-approved script registry for vetted deployment scripts (used by Python
 * and dynamic host configuration without promoting arbitrary runtime strings to
 * compile-time provenance).
 */
class ApprovedScriptRegistry {
 public:
  absl::Status Register(std::string name, std::string source,
                        ReplayPolicy replay_policy =
                            ReplayPolicy::kSafeBeforeExecution,
                        bool read_only = false,
                        std::optional<size_t> expected_key_count = std::nullopt) {
    if (name.empty()) {
      return absl::InvalidArgumentError("Script name must not be empty");
    }
    if (source.empty()) {
      return absl::InvalidArgumentError("Script source must not be empty");
    }
    thread::MutexLock lock(&mu_);
    if (sealed_) {
      return absl::PermissionDeniedError(
          "ApprovedScriptRegistry is sealed; runtime registration is forbidden");
    }
    if (scripts_.contains(name)) {
      return absl::AlreadyExistsError("Script name already registered");
    }
    auto shared_src = std::make_shared<const std::string>(std::move(source));
    std::string sha1 = ComputeScriptSha1Hex(*shared_src);
    scripts_.emplace(
        name, TrustedScript(name, std::move(shared_src), std::move(sha1),
                            ScriptProvenance::kApprovedRegistry, replay_policy,
                            read_only, expected_key_count));
    return absl::OkStatus();
  }

  void Seal() {
    thread::MutexLock lock(&mu_);
    sealed_ = true;
  }

  [[nodiscard]] bool sealed() const {
    thread::MutexLock lock(&mu_);
    return sealed_;
  }

  absl::StatusOr<TrustedScript> Lookup(std::string_view name) const {
    thread::MutexLock lock(&mu_);
    const auto it = scripts_.find(name);
    if (it == scripts_.end()) {
      return absl::NotFoundError("Approved Redis script not found");
    }
    return it->second;
  }

 private:
  mutable thread::Mutex mu_;
  bool sealed_ ABSL_GUARDED_BY(mu_) = false;
  absl::flat_hash_map<std::string, TrustedScript> scripts_ ABSL_GUARDED_BY(mu_);
};

}  // namespace a11::redis

#endif  // A11_REDIS_SCRIPT_H_
