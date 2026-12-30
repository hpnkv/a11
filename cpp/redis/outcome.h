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
 * @brief Request dispatch disposition payloads and bounded client diagnostics.
 */

#ifndef A11_REDIS_OUTCOME_H_
#define A11_REDIS_OUTCOME_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/strings/cord.h>

namespace a11::redis {

inline constexpr std::string_view kRedisErrorPayload =
    "type.a11.dev/redis-error+text";
inline constexpr std::string_view kRedisDispositionPayload =
    "type.a11.dev/redis-disposition+text";

/**
 * Authoritative transport-level dispatch disposition attached to failed Redis
 * operations so callers can distinguish definite non-execution from uncertain
 * outcomes after bytes were handed off to the socket.
 */
enum class DispatchState : std::uint8_t {
  /** Definitely never submitted to Redis (validation, policy, expiry/cancel before handoff, queue full). */
  kNotSubmitted = 0,
  /** Redis returned a definite rejection before executing the operation (e.g. NOSCRIPT, MOVED, ASK, NOAUTH, NOPERM, CROSSSLOT). */
  kRejectedBeforeExecution = 1,
  /** Bytes were handed off to the transport, but the reply was lost, timed out, or disconnected; side effects may have occurred. */
  kSubmittedOutcomeUnknown = 2,
  /** Redis returned an authoritative reply (success or domain execution error). */
  kCompleted = 3,
};

inline std::string_view DispatchStateName(DispatchState state) noexcept {
  switch (state) {
    case DispatchState::kNotSubmitted:
      return "not_submitted";
    case DispatchState::kRejectedBeforeExecution:
      return "rejected_before_execution";
    case DispatchState::kSubmittedOutcomeUnknown:
      return "submitted_outcome_unknown";
    case DispatchState::kCompleted:
      return "completed";
  }
  return "submitted_outcome_unknown";
}

inline void AttachDispatchState(absl::Status* absl_nonnull status,
                                DispatchState state) {
  if (!status->ok()) {
    status->SetPayload(kRedisDispositionPayload,
                       absl::Cord(DispatchStateName(state)));
  }
}

inline absl::Status WithDispatchState(absl::Status status,
                                      DispatchState state) {
  AttachDispatchState(&status, state);
  return status;
}

inline std::optional<DispatchState> GetDispatchState(
    const absl::Status& status) {
  if (status.ok()) {
    return DispatchState::kCompleted;
  }
  const std::optional<absl::Cord> payload =
      status.GetPayload(kRedisDispositionPayload);
  if (!payload.has_value()) {
    return std::nullopt;
  }
  const std::string text(*payload);
  if (text == "not_submitted") {
    return DispatchState::kNotSubmitted;
  }
  if (text == "rejected_before_execution") {
    return DispatchState::kRejectedBeforeExecution;
  }
  if (text == "submitted_outcome_unknown") {
    return DispatchState::kSubmittedOutcomeUnknown;
  }
  if (text == "completed") {
    return DispatchState::kCompleted;
  }
  return std::nullopt;
}

inline std::optional<std::string> GetRedisErrorText(
    const absl::Status& status) {
  const std::optional<absl::Cord> payload =
      status.GetPayload(kRedisErrorPayload);
  if (!payload.has_value()) {
    return std::nullopt;
  }
  return std::string(*payload);
}

/**
 * Bounded-cardinality diagnostic counters for one Redis Client.
 * Never carries credentials, payloads, Lua source, keys, channels, or raw error
 * echoes.
 */
struct ClientMetrics {
  std::uint64_t admitted_commands = 0;
  std::uint64_t rejected_policy = 0;
  std::uint64_t rejected_overload = 0;
  std::uint64_t dispatched_commands = 0;
  std::uint64_t completed_commands = 0;
  std::uint64_t failed_commands = 0;
  std::uint64_t retries = 0;
  std::uint64_t unknown_outcomes = 0;
  std::uint64_t timeouts_connect = 0;
  std::uint64_t timeouts_queue = 0;
  std::uint64_t timeouts_inflight = 0;
  std::uint64_t timeouts_subscribe = 0;
  std::uint64_t script_misses = 0;
  std::uint64_t cluster_redirects = 0;
  std::uint64_t reconnects = 0;
  std::uint64_t pubsub_gaps = 0;
  std::uint64_t pending_commands = 0;
  std::uint64_t pending_bytes = 0;
  std::uint64_t active_command_connections = 0;
  std::uint64_t active_blocking_connections = 0;
  std::uint64_t active_transaction_connections = 0;
};

}  // namespace a11::redis

#endif  // A11_REDIS_OUTCOME_H_
