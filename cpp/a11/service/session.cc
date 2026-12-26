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

#include "a11/service/session.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>
#include <absl/functional/any_invocable.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/cord.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <nlohmann/json.hpp>

#include "a11/actions/action.h"
#include "a11/actions/dispatch.h"
#include "a11/actions/reference_mirror.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/parallel.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/net/wire_stream.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"
#include "a11/service/internal/exception_guarded_callbacks.h"
#include "a11/status.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/internal/spinlock.h"
#include "thread/internal/striped_rw_lock.h"

namespace a11::service {
namespace {

bool IsLocalTerminalConflict(const std::shared_ptr<nodes::AsyncNode>& node,
                             const absl::Status& status, bool normal_close) {
  if (!absl::IsFailedPrecondition(status)) {
    return false;
  }
  if (node->WasWriterCancelled() || node->GetWriterAbortStatus().has_value()) {
    return true;
  }
  if (!normal_close) {
    const std::optional<std::optional<absl::Status>> write_status =
        node->GetChunkStore()->TryGetWriteStatusSync();
    if (write_status.has_value() && write_status->has_value()) {
      return true;
    }
  }
  return false;
}

bool IsLocalAbortWriteConflict(const std::shared_ptr<nodes::AsyncNode>& node,
                               const absl::Status& status) {
  const std::optional<absl::Status> abort = node->GetWriterAbortStatus();
  if (abort.has_value()) {
    return *abort == status || absl::IsFailedPrecondition(status);
  }
  return node->WasWriterCancelled() &&
         (absl::IsAborted(status) || absl::IsCancelled(status) ||
          absl::IsFailedPrecondition(status));
}

enum class Phase { kOpen, kClosing, kAborted };

std::string NewSessionId() {
  return NewStreamId();
}

absl::Status SessionStreamAbortStatus() {
  return absl::AbortedError("Session has aborted its streams");
}

bool IsSessionStreamAbortStatus(const absl::Status& status) {
  const absl::Status expected = SessionStreamAbortStatus();
  return status.code() == expected.code() &&
         status.message() == expected.message();
}

std::optional<std::pair<std::string_view, std::string_view>> ActionSpecialNode(
    std::string_view node_id) {
  for (const std::string_view name :
       {actions::kActionDispatchStatusOutput, actions::kActionStatusOutput}) {
    if (node_id.size() > name.size() + 1 && node_id.ends_with(name) &&
        node_id[node_id.size() - name.size() - 1] == '#') {
      return std::pair(node_id.substr(0, node_id.size() - name.size() - 1),
                       name);
    }
  }
  return std::nullopt;
}

void KeepFirstError(absl::Status candidate, absl::Status* first) {
  if (first->ok() && !candidate.ok()) {
    *first = std::move(candidate);
  }
}

}  // namespace

struct Session::DispatchFailure {
  std::string element_type;
  size_t element_index;
  absl::Status status;
};

struct Session::StreamState {
  StreamState(std::shared_ptr<net::WireStream> value, std::string value_id)
      : stream(std::move(value)), id(std::move(value_id)) {}

  // StreamState instances are owned by State and accessed only while the
  // owning State::mutex is held. The external guard cannot be expressed as a
  // member thread annotation without adding a second lock per stream.
  std::shared_ptr<net::WireStream> stream;
  std::string id;
  size_t outstanding_messages = 0;
  size_t outstanding_bytes = 0;
  std::deque<std::pair<data::WireMessage, size_t>> pending_messages;
  thread::CondVar pump_cv;
  bool pump_waiting = false;
  bool message_pump_running = false;
  std::function<void()> message_pump_cancel;
  bool accepting_messages = true;
  bool remote_half_closed = false;
  bool half_close_delivered = false;
  bool done_started = false;
  bool done = false;
};

struct Session::State {
  State(std::string value_id, data::ByteMap value_headers,
        SessionOptions value_options, std::shared_ptr<nodes::NodeMap> nodes,
        std::shared_ptr<actions::ActionRegistry> registry,
        std::shared_ptr<actions::ActionLimiter> root,
        std::shared_ptr<actions::ActionLimiter> nested,
        OnSessionStreamMessage message_callback,
        OnSessionStreamDone done_callback, bool default_dispatcher)
      : id(std::move(value_id)),
        headers(std::move(value_headers)),
        options(value_options),
        node_map(std::move(nodes)),
        action_registry(std::move(registry)),
        // Guarded on the way in, so every invocation below runs on an A11 fiber
        // without a try of its own. See
        // service/internal/exception_guarded_callbacks.h.
        on_message(internal::GuardOnStreamMessage(std::move(message_callback))),
        on_done(internal::GuardOnStreamDone(std::move(done_callback))),
        uses_default_dispatcher(default_dispatcher),
        root_limiter(std::move(root)),
        nested_limiter(std::move(nested)),
        deadline(value_options.deadline),
        no_stream_since(absl::Now()),
        done_promise(),
        done_future(done_promise.future()) {}

  mutable thread::Mutex mu;
  thread::CondVar changed;
  const std::string id;
  const data::ByteMap headers;
  const SessionOptions options;
  mutable thread::internal::StripedRwLock config_lock;
  std::shared_ptr<nodes::NodeMap> node_map;
  std::shared_ptr<actions::ActionRegistry> action_registry;
  const OnSessionStreamMessage on_message;
  const OnSessionStreamDone on_done;
  const bool uses_default_dispatcher;
  const std::shared_ptr<actions::ActionLimiter> root_limiter;
  const std::shared_ptr<actions::ActionLimiter> nested_limiter;

  Phase phase ABSL_GUARDED_BY(mu) = Phase::kOpen;
  absl::Status status ABSL_GUARDED_BY(mu);
  bool remote_closed ABSL_GUARDED_BY(mu) = false;
  bool destroyed ABSL_GUARDED_BY(mu) = false;
  size_t changed_waiters ABSL_GUARDED_BY(mu) = 0;
  absl::Time deadline ABSL_GUARDED_BY(mu);
  std::optional<absl::Time> no_stream_since ABSL_GUARDED_BY(mu);

  absl::flat_hash_map<std::string, std::shared_ptr<StreamState>> streams
      ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<net::WireStream*, std::shared_ptr<StreamState>>
      stream_states ABSL_GUARDED_BY(mu);
  std::vector<net::WireStream*> stream_order ABSL_GUARDED_BY(mu);
  size_t round_robin_index ABSL_GUARDED_BY(mu) = 0;
  size_t buffered_messages ABSL_GUARDED_BY(mu) = 0;
  size_t buffered_bytes ABSL_GUARDED_BY(mu) = 0;
  absl::flat_hash_set<std::string> retired_action_statuses ABSL_GUARDED_BY(mu);

  // 16 cache-line-padded shards for active actions so concurrent per-RPC
  // TrackAction/GetAction/UntrackAction never contend on a single lock or
  // with stream message admission.
  // Lock ordering: always acquire `mu` before any shard's `mu` when both are
  // held, and acquire shards in ascending index order when iterating all.
  static constexpr size_t kActionShards = 16;

  struct alignas(128) ActionShard {
    mutable thread::internal::SpinLock mu;
    absl::flat_hash_map<std::string, std::shared_ptr<actions::Action>> actions
        ABSL_GUARDED_BY(mu);
  };

  ActionShard& ShardForAction(std::string_view action_id) {
    return action_shards[absl::HashOf(action_id) & (kActionShards - 1)];
  }

  const ActionShard& ShardForAction(std::string_view action_id) const {
    return action_shards[absl::HashOf(action_id) & (kActionShards - 1)];
  }

  std::atomic<bool> accepting_actions{true};
  std::atomic<bool> has_custom_action_ids{false};
  std::atomic<size_t> active_action_count{0};
  std::array<ActionShard, kActionShards> action_shards;

  a11::Promise<a11::Unit> done_promise ABSL_GUARDED_BY(mu);
  const a11::Task done_future;

  // Span covering the session lifetime. Each session is its own trace, pinned
  // (when possible) to the session id so external systems can correlate.
  obs::Span span ABSL_GUARDED_BY(mu);
};

absl::Status SessionOptions::Validate() const {
  if (max_buffered_messages_total == 0 || max_buffered_messages_total > 1024 ||
      max_buffered_messages_per_stream == 0 ||
      max_buffered_messages_per_stream > 1024) {
    return absl::InvalidArgumentError(
        "Session message limits must be between 1 and 1024");
  }
  if (max_concurrent_root_actions == 0 || max_concurrent_root_actions > 65536 ||
      max_concurrent_nested_actions == 0 ||
      max_concurrent_nested_actions > 65536) {
    return absl::InvalidArgumentError(
        "Session action limits must be between 1 and 65536");
  }
  if (max_single_message_size < data::EmptyWireMessageSize() ||
      max_single_message_size > kMaxSingleMessageSize) {
    return absl::InvalidArgumentError("Invalid max_single_message_size");
  }
  if (max_buffered_bytes_total < data::EmptyWireMessageSize() ||
      max_buffered_bytes_per_stream < data::EmptyWireMessageSize()) {
    return absl::InvalidArgumentError(
        "Session byte limits are smaller than an empty WireMessage");
  }
  if (no_stream_timeout < absl::ZeroDuration()) {
    return absl::InvalidArgumentError("no_stream_timeout must not be negative");
  }
  return absl::OkStatus();
}

absl::StatusOr<data::ByteMap> NormalizeSessionHeaders(data::ByteMap headers) {
  data::ByteMap result;
  for (auto& [name, value] : headers) {
    ABSL_RETURN_IF_ERROR(data::ValidateName(name));
    result.insert_or_assign(absl::AsciiStrToLower(name), std::move(value));
  }
  return result;
}

Session::Session(std::string session_id,
                 OnSessionStreamMessage on_stream_message,
                 OnSessionStreamDone on_stream_done, data::ByteMap headers,
                 SessionOptions options,
                 std::shared_ptr<nodes::NodeMap> node_map,
                 std::shared_ptr<actions::ActionRegistry> action_registry)
    : init_params_(InitParams{
          .session_id = std::move(session_id),
          .on_stream_message = std::move(on_stream_message),
          .on_stream_done = std::move(on_stream_done),
          .headers = std::move(headers),
          .options = options,
          .node_map = std::move(node_map),
          .action_registry = std::move(action_registry),
      }) {}

absl::StatusOr<std::shared_ptr<Session>> Session::CreateShared(
    std::string session_id, OnSessionStreamMessage on_stream_message,
    OnSessionStreamDone on_stream_done, data::ByteMap headers,
    SessionOptions options, std::shared_ptr<nodes::NodeMap> node_map,
    std::shared_ptr<actions::ActionRegistry> action_registry) {
  return a11::Factory<Session>::CreateShared(
      std::move(session_id), std::move(on_stream_message),
      std::move(on_stream_done), std::move(headers), options,
      std::move(node_map), std::move(action_registry));
}

absl::Status Session::Initialize() {
  InitParams params;
  if (init_params_.has_value()) {
    params = std::move(*init_params_);
    init_params_.reset();
  }
  return InitializeSession(
      std::move(params.session_id), std::move(params.on_stream_message),
      std::move(params.on_stream_done), std::move(params.headers),
      params.options, std::move(params.node_map),
      std::move(params.action_registry));
}

absl::Status Session::InitializeSession(
    std::string session_id, OnSessionStreamMessage on_stream_message,
    OnSessionStreamDone on_stream_done, data::ByteMap headers,
    SessionOptions options, std::shared_ptr<nodes::NodeMap> node_map,
    std::shared_ptr<actions::ActionRegistry> action_registry) {
  std::weak_ptr<Session> weak_self = weak_from_this();
  if (weak_self.expired()) {
    return absl::FailedPreconditionError(
        "Session must be created via CreateShared");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_ASSIGN_OR_RETURN(data::ByteMap normalized,
                        NormalizeSessionHeaders(std::move(headers)));
  if (node_map == nullptr) {
    ABSL_ASSIGN_OR_RETURN(node_map, nodes::NodeMap::CreateShared());
  }
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<actions::ActionLimiter> root,
      actions::ActionLimiter::Create(options.max_concurrent_root_actions));
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<actions::ActionLimiter> nested,
      actions::ActionLimiter::Create(options.max_concurrent_nested_actions));
  if (session_id.empty()) {
    session_id = NewSessionId();
  }
  const bool uses_default_dispatcher = !on_stream_message;
  OnSessionStreamMessage message_callback =
      on_stream_message
          ? std::move(on_stream_message)
          : OnSessionStreamMessage(
                [weak_self](std::optional<data::WireMessage> message,
                            std::shared_ptr<net::WireStream> stream,
                            const std::shared_ptr<Session>&) {
                  std::shared_ptr<Session> locked = weak_self.lock();
                  if (locked == nullptr || !message.has_value()) {
                    return a11::ReadyTask();
                  }
                  return locked->DispatchWireMessage(std::move(*message),
                                                     std::move(stream));
                });
  OnSessionStreamDone done_callback =
      on_stream_done
          ? std::move(on_stream_done)
          : OnSessionStreamDone([](const std::shared_ptr<net::WireStream>&,
                                   const std::shared_ptr<Session>&) {
              return a11::ReadyTask();
            });
  state_ = std::make_shared<State>(
      std::move(session_id), std::move(normalized), options,
      std::move(node_map), std::move(action_registry), std::move(root),
      std::move(nested), std::move(message_callback), std::move(done_callback),
      uses_default_dispatcher);

  {
    // Open the session span. Its trace id is pinned to the session id (a 32
    // hex-char value), giving each session its own trace.
    thread::MutexLock lock(&state_->mu);
    state_->span = obs::Tracer::StartRootSpan(
        "a11.session", obs::SpanKind::kServer, state_->id);
    if (state_->span.IsRecording()) {
      state_->span.SetAttribute("a11.session.id", state_->id);
    }
  }

  std::weak_ptr<State> weak_state = state_;
  a11::Schedule([weak_self, weak_state]() mutable {
    while (true) {
      std::shared_ptr<State> state = weak_state.lock();
      std::shared_ptr<Session> session = weak_self.lock();
      if (state == nullptr || session == nullptr) {
        return;
      }
      bool deadline_due = false;
      bool no_stream_due = false;
      {
        thread::MutexLock lock(&state->mu);
        while (true) {
          if (state->phase != Phase::kOpen || state->destroyed) {
            return;
          }
          const absl::Time now = absl::Now();
          deadline_due = state->deadline <= now;
          no_stream_due =
              state->stream_states.empty() &&
              state->no_stream_since.has_value() &&
              state->options.no_stream_timeout != absl::InfiniteDuration() &&
              *state->no_stream_since + state->options.no_stream_timeout <= now;
          if (deadline_due || no_stream_due) {
            break;
          }
          absl::Time wake = state->deadline;
          if (state->no_stream_since.has_value() &&
              state->options.no_stream_timeout != absl::InfiniteDuration()) {
            wake = std::min(wake, *state->no_stream_since +
                                      state->options.no_stream_timeout);
          }
          if (state->changed.WaitCancelable(&state->mu, wake) ==
              thread::WaitResult::kCancelled) {
            return;
          }
        }
      }
      if (deadline_due) {
        session
            ->Abort(absl::DeadlineExceededError(
                "The Session deadline has been exceeded"))
            .IgnoreError();
        return;
      }
      if (no_stream_due) {
        session
            ->Abort(absl::DeadlineExceededError(
                "The Session expired without an active stream"))
            .IgnoreError();
        return;
      }
    }
  });
  return absl::OkStatus();
}

void Session::NotifyStateChanged() {
  state_->changed.SignalAll();
}

absl::StatusOr<
    std::vector<std::pair<std::string, std::shared_ptr<net::WireStream>>>>
Session::Streams() const {
  std::vector<std::pair<std::string, std::shared_ptr<net::WireStream>>> result;
  thread::MutexLock lock(&state_->mu);
  result.reserve(state_->streams.size());
  for (net::WireStream* stream : state_->stream_order) {
    const auto found = state_->stream_states.find(stream);
    if (found != state_->stream_states.end()) {
      result.emplace_back(found->second->id, found->second->stream);
    }
  }
  return result;
}

absl::StatusOr<std::shared_ptr<net::WireStream>> Session::GetStream(
    std::string_view stream_id) const {
  thread::MutexLock lock(&state_->mu);
  const auto found = state_->streams.find(stream_id);
  if (found == state_->streams.end()) {
    return absl::NotFoundError(
        absl::StrCat("Stream ", stream_id, " is not attached to the Session"));
  }
  return found->second->stream;
}

std::string Session::GetId() const {
  thread::MutexLock lock(&state_->mu);
  return state_->id;
}

std::shared_ptr<nodes::NodeMap> Session::GetNodeMap() const {
  thread::internal::StripedReadLockGuard lock(&state_->config_lock);
  return state_->node_map;
}

absl::Status Session::SetNodeMap(
    const std::shared_ptr<nodes::NodeMap>& node_map) {
  if (node_map == nullptr) {
    return absl::InvalidArgumentError("node_map must not be null");
  }
  std::vector<std::shared_ptr<actions::Action>> actions;
  {
    thread::MutexLock lock(&state_->mu);
    {
      thread::internal::StripedWriteLockGuard config_guard(
          &state_->config_lock);
      state_->node_map = node_map;
    }
    for (auto& shard : state_->action_shards) {
      thread::internal::SpinLockGuard actions_lock(&shard.mu);
      for (const auto& [unused, action] : shard.actions) {
        (void)unused;
        actions.push_back(action);
      }
    }
  }
  absl::Status first;
  for (const auto& action : actions) {
    KeepFirstError(action->BindNodeMap(node_map), &first);
  }
  return first;
}

std::shared_ptr<actions::ActionRegistry> Session::GetActionRegistry() const {
  thread::internal::StripedReadLockGuard lock(&state_->config_lock);
  return state_->action_registry;
}

absl::Status Session::SetActionRegistry(
    const std::shared_ptr<actions::ActionRegistry>& registry) {
  std::vector<std::shared_ptr<actions::Action>> actions;
  {
    thread::MutexLock lock(&state_->mu);
    {
      thread::internal::StripedWriteLockGuard config_guard(
          &state_->config_lock);
      state_->action_registry = registry;
    }
    for (auto& shard : state_->action_shards) {
      thread::internal::SpinLockGuard actions_lock(&shard.mu);
      for (const auto& [unused, action] : shard.actions) {
        (void)unused;
        actions.push_back(action);
      }
    }
  }
  absl::Status first;
  for (const auto& action : actions) {
    KeepFirstError(action->BindRegistry(registry), &first);
  }
  return first;
}

std::vector<std::pair<std::string, std::shared_ptr<actions::Action>>>
Session::Actions() const {
  std::vector<std::pair<std::string, std::shared_ptr<actions::Action>>> result;
  for (const auto& shard : state_->action_shards) {
    thread::internal::SpinLockGuard lock(&shard.mu);
    for (const auto& entry : shard.actions) {
      result.push_back(entry);
    }
  }
  return result;
}

absl::StatusOr<std::shared_ptr<actions::Action>> Session::GetAction(
    std::string_view action_id) const {
  const auto& shard = state_->ShardForAction(action_id);
  thread::internal::SpinLockGuard lock(&shard.mu);
  const auto found = shard.actions.find(action_id);
  if (found == shard.actions.end()) {
    return absl::NotFoundError(
        absl::StrCat("Action '", action_id, "' is not active in the Session"));
  }
  return found->second;
}

absl::Status Session::CancelAction(std::string_view action_id) {
  absl::StatusOr<std::shared_ptr<actions::Action>> action =
      GetAction(action_id);
  return action.ok() ? (*action)->Cancel() : action.status();
}

absl::Status Session::ExpectRetiredActionStatus(std::string_view action_id) {
  if (action_id.empty() || action_id.size() > 128) {
    return absl::InvalidArgumentError(
        "Retired Action id must contain 1..128 bytes");
  }
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_id));
  thread::MutexLock lock(&state_->mu);
  if (state_->phase != Phase::kOpen) {
    return absl::FailedPreconditionError("The Session is not open");
  }
  {
    auto& shard = state_->ShardForAction(action_id);
    thread::internal::SpinLockGuard actions_lock(&shard.mu);
    if (shard.actions.contains(action_id)) {
      return absl::AlreadyExistsError("The Action is still tracked");
    }
  }
  if (!state_->retired_action_statuses.contains(action_id) &&
      state_->retired_action_statuses.size() >= 1024) {
    return absl::ResourceExhaustedError(
        "Too many expected retired Action statuses");
  }
  state_->retired_action_statuses.emplace(action_id);
  return absl::OkStatus();
}

absl::Status Session::AbandonCallAfterStreamDone(
    std::string_view action_id,
    const std::shared_ptr<net::WireStream>& stream) {
  std::shared_ptr<actions::Action> action;
  {
    thread::MutexLock lock(&state_->mu);
    const auto transport = state_->stream_states.find(stream.get());
    if (!stream || transport == state_->stream_states.end() ||
        !transport->second->done_started) {
      return absl::FailedPreconditionError(
          "Call abandonment requires its actual stream-done callback");
    }
    auto& shard = state_->ShardForAction(action_id);
    thread::internal::SpinLockGuard actions_lock(&shard.mu);
    const auto found = shard.actions.find(action_id);
    if (found == shard.actions.end()) {
      return absl::NotFoundError("The outgoing Call is not tracked");
    }
    action = found->second;
  }
  if (!action->HasBeenCalled() || action->GetStream() != stream) {
    return absl::FailedPreconditionError(
        "Only an outgoing Call on the completed stream may be abandoned");
  }
  {
    thread::MutexLock lock(&state_->mu);
    if (!state_->retired_action_statuses.contains(action_id) &&
        state_->retired_action_statuses.size() >= 1024) {
      return absl::ResourceExhaustedError(
          "Too many expected retired Action statuses");
    }
    state_->retired_action_statuses.emplace(action_id);
  }
  const auto cancelled = action->Cancel();
  action->SetCompletionStatus(absl::UnavailableError(
      "Call delivery abandoned after transport loss; remote outcome unknown"));
  // A lost transport cannot supply the remaining mirror close markers. Join
  // local cancellation before discarding only this Call's owned port ids;
  // caller-borrowed nodes remain under their supplying owner's lifetime.
  action->WaitForCleanup().OnReady([action, nodes = GetNodeMap()](const auto&) {
    const auto message = action->GetActionMessage();
    std::vector<std::string> owned;
    for (const auto* ports : {&message.inputs, &message.outputs}) {
      for (const auto& port : *ports) {
        const auto expected =
            actions::Action::MakeNodeId(action->GetId(), port.name);
        if (expected.ok() && *expected == port.id) {
          owned.push_back(port.id);
        }
      }
    }
    for (const auto name :
         {actions::kActionStatusOutput, actions::kActionDispatchStatusOutput,
          actions::kActionLogOutput, actions::kActionStreamsOutput}) {
      const auto expected = actions::Action::MakeNodeId(action->GetId(), name);
      if (expected.ok()) {
        owned.push_back(*expected);
      }
    }
    for (const auto& id : owned) {
      auto discarded = nodes->Discard(id);
      if (discarded.ok() && *discarded) {
        (*discarded)->Cancel();
      }
    }
  });
  return cancelled;
}

bool Session::ConsumeRetiredActionStatus(std::string_view action_id) {
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->retired_action_statuses.erase(action_id) == 0) {
      return false;
    }
  }
  std::shared_ptr<nodes::NodeMap> nodes = GetNodeMap();
  const std::string prefix = absl::StrCat(action_id, "#");
  for (const auto& id : nodes->Ids()) {
    if (id.starts_with(prefix)) {
      nodes->Discard(id).IgnoreError();
    }
  }
  return true;
}

absl::Status Session::CancelAllActions() {
  std::vector<std::shared_ptr<actions::Action>> actions;
  for (const auto& shard : state_->action_shards) {
    thread::internal::SpinLockGuard lock(&shard.mu);
    for (const auto& [unused, action] : shard.actions) {
      (void)unused;
      actions.push_back(action);
    }
  }
  absl::Status first;
  for (const auto& action : actions) {
    KeepFirstError(action->Cancel(), &first);
  }
  return first;
}

a11::Task Session::AwaitAllActions(absl::Duration timeout) {
  if (timeout < absl::ZeroDuration()) {
    return a11::FailedTask(
        absl::InvalidArgumentError("timeout must not be negative"));
  }
  if (state_->active_action_count.load(std::memory_order_acquire) == 0) {
    return a11::ReadyTask();
  }
  std::shared_ptr<Session> self = shared_from_this();
  return a11::SubmitTask([self = std::move(self), timeout]() -> absl::Status {
    const absl::Time deadline = timeout == absl::InfiniteDuration()
                                    ? absl::InfiniteFuture()
                                    : absl::Now() + timeout;
    absl::flat_hash_set<actions::Action*> observed;
    std::vector<absl::Status> failures;
    while (true) {
      std::vector<std::shared_ptr<actions::Action>> pending;
      for (const auto& shard : self->state_->action_shards) {
        thread::internal::SpinLockGuard lock(&shard.mu);
        for (const auto& [unused, action] : shard.actions) {
          (void)unused;
          if (observed.find(action.get()) == observed.end()) {
            pending.push_back(action);
          }
        }
      }
      if (pending.empty()) {
        break;
      }
      for (const auto& action : pending) {
        observed.insert(action.get());
        if (absl::Status result = action->Wait().Await(deadline).status();
            !result.ok()) {
          if (result.code() == absl::StatusCode::kDeadlineExceeded &&
              !action->IsDone()) {
            return result;
          }
          failures.push_back(result);
        }
      }
    }
    if (failures.empty()) {
      return absl::OkStatus();
    }
    absl::StatusCode code = failures.front().code();
    for (const absl::Status& failure : failures) {
      if (failure.code() != code) {
        code = absl::StatusCode::kUnknown;
        break;
      }
    }
    nlohmann::json details = nlohmann::json::array();
    for (const absl::Status& failure : failures) {
      details.push_back({{"status", StatusToJsonOrEmptyDetails(failure)}});
    }
    return MakeStatus(
        code, absl::StrCat(failures.size(), " Actions completed with errors."),
        details);
  });
}

bool Session::HasCustomActionIds() const {
  return state_->has_custom_action_ids.load(std::memory_order_acquire);
}

void Session::MarkCustomActionId() {
  state_->has_custom_action_ids.store(true, std::memory_order_release);
}

absl::Status Session::TrackAction(
    const std::shared_ptr<actions::Action>& action) {
  if (action == nullptr) {
    return absl::InvalidArgumentError("action must not be null");
  }
  const std::string id = action->GetId();
  auto& shard = state_->ShardForAction(id);
  thread::internal::SpinLockGuard lock(&shard.mu);
  if (!state_->accepting_actions.load(std::memory_order_acquire)) {
    return absl::FailedPreconditionError(
        "Session is no longer accepting Actions");
  }
  const auto [it, inserted] = shard.actions.try_emplace(id, action);
  if (!inserted && it->second != action) {
    return absl::AlreadyExistsError(
        absl::StrCat("Action '", id, "' already exists in the Session"));
  }
  if (inserted) {
    state_->active_action_count.fetch_add(1, std::memory_order_release);
  }
  return absl::OkStatus();
}

void Session::UntrackAction(const std::shared_ptr<actions::Action>& action) {
  if (action == nullptr) {
    return;
  }
  const std::string id = action->GetId();
  size_t remaining = 0;
  {
    auto& shard = state_->ShardForAction(id);
    thread::internal::SpinLockGuard lock(&shard.mu);
    const auto found = shard.actions.find(id);
    if (found == shard.actions.end() || found->second != action) {
      return;
    }
    shard.actions.erase(found);
    remaining =
        state_->active_action_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
  }
  if (remaining > 0 ||
      state_->accepting_actions.load(std::memory_order_acquire)) {
    return;
  }
  bool notify = false;
  bool should_finish = false;
  {
    thread::MutexLock lock(&state_->mu);
    const bool closing = state_->phase != Phase::kOpen || state_->remote_closed;
    if (closing &&
        state_->active_action_count.load(std::memory_order_acquire) == 0) {
      notify = true;
      should_finish = state_->stream_states.empty() && !state_->destroyed;
    }
  }
  if (notify) {
    NotifyStateChanged();
  }
  if (should_finish) {
    FinishIfPossible();
  }
}

void Session::UntrackActionAndExpectRetiredStatus(
    const std::shared_ptr<actions::Action>& action) {
  if (action == nullptr) {
    return;
  }
  const std::string id = action->GetId();
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->phase == Phase::kOpen &&
        !state_->retired_action_statuses.contains(id) &&
        state_->retired_action_statuses.size() < 1024) {
      state_->retired_action_statuses.emplace(id);
    }
  }
  UntrackAction(action);
}

std::shared_ptr<actions::ActionLimiter> Session::GetActionLimiter(
    bool nested) const {
  thread::MutexLock lock(&state_->mu);
  return nested ? state_->nested_limiter : state_->root_limiter;
}

size_t Session::MaxSingleMessageSize() const {
  return state_->options.max_single_message_size;
}

a11::Future<std::uint32_t> Session::DispatchNodeFragment(
    data::NodeFragment fragment) {
  absl::Status validation = fragment.Validate();
  if (!validation.ok()) {
    return a11::FailedFuture<std::uint32_t>(validation);
  }
  return DispatchNodeFragmentValidated(std::move(fragment));
}

a11::Future<std::uint32_t> Session::DispatchNodeFragmentValidated(
    data::NodeFragment fragment,
    const std::shared_ptr<nodes::NodeMap>& cached_node_map) {
  if (fragment.id.empty()) {
    return a11::FailedFuture<std::uint32_t>(
        absl::InvalidArgumentError("NodeFragment id must not be empty"));
  }
  const std::shared_ptr<nodes::NodeMap> node_map =
      cached_node_map != nullptr ? cached_node_map : GetNodeMap();
  if (const auto* reference = std::get_if<data::NodeRef>(&fragment.data);
      reference != nullptr && !reference->storage.has_value() &&
      reference->length != 0 &&
      reference->id.starts_with(actions::kReferenceMirrorPrefix)) {
    auto expected = node_map->GetValidated(reference->id);
    if (!expected.ok()) {
      return a11::FailedFuture<std::uint32_t>(expected.status());
    }
  }

  const data::Chunk* reference_chunk = std::get_if<data::Chunk>(&fragment.data);
  if (fragment.id.size() > actions::kActionStreamsOutput.size() + 1 &&
      fragment.id.ends_with(actions::kActionStreamsOutput) &&
      fragment.id[fragment.id.size() - actions::kActionStreamsOutput.size() -
                  1] == '#' &&
      reference_chunk != nullptr && reference_chunk->metadata.has_value() &&
      reference_chunk->metadata->attributes.find(
          actions::kStreamReferenceAttribute) !=
          reference_chunk->metadata->attributes.end()) {
    auto self = shared_from_this();
    return a11::Submit<std::uint32_t>([self,
                                       fragment = std::move(fragment)]() mutable
                                          -> absl::StatusOr<std::uint32_t> {
      ABSL_ASSIGN_OR_RETURN(
          auto action,
          self->GetAction(
              std::string_view(fragment.id)
                  .substr(0, fragment.id.size() -
                                 actions::kActionStreamsOutput.size() - 1)));
      ABSL_ASSIGN_OR_RETURN(
          auto reference, actions::StreamReferenceFromChunk(
                              std::move(std::get<data::Chunk>(fragment.data))));
      ABSL_RETURN_IF_ERROR(action->ReceiveStreamReference(reference));
      return fragment.seq.value_or(0);
    });
  }

  // An ordinary data fragment for an ordinary node -- the overwhelming majority
  // of what a busy session dispatches -- is handled here without a fiber. So
  // the fiber this
  const auto fast_special = ActionSpecialNode(fragment.id);
  const data::Chunk* fast_chunk = std::get_if<data::Chunk>(&fragment.data);
  // Only two shapes genuinely need the fiber, and both await more than once
  // with the control flow depending on what came back: a close marker (which
  // reads the mirror's writability, then applies a close), and a status chunk.
  const bool close_marker =
      fast_chunk != nullptr && actions::IsCloseStatusChunk(*fast_chunk);
  const bool status_chunk =
      fast_chunk != nullptr && actions::IsStatusChunk(*fast_chunk);
  const bool needs_the_slow_path =
      close_marker || (status_chunk && !fast_special.has_value());
  if (!needs_the_slow_path) {
    // A status node's own preamble, all of it synchronous.
    std::shared_ptr<actions::Action> action;
    std::optional<absl::Status> protocol_status;
    bool sets_dispatch_status = false;
    if (fast_special.has_value()) {
      if (!status_chunk) {
        return a11::FailedFuture<std::uint32_t>(absl::InvalidArgumentError(
            "An Action status node requires a status Chunk"));
      }
      absl::StatusOr<absl::Status> decoded =
          actions::StatusFromChunk(*fast_chunk);
      if (!decoded.ok()) {
        return a11::FailedFuture<std::uint32_t>(decoded.status());
      }
      protocol_status = *std::move(decoded);
      absl::StatusOr<std::shared_ptr<actions::Action>> found =
          GetAction(fast_special->first);
      if (!found.ok()) {
        if (absl::IsNotFound(found.status()) &&
            fast_special->second == actions::kActionStatusOutput &&
            ConsumeRetiredActionStatus(fast_special->first)) {
          return a11::CompletedFuture<std::uint32_t>(fragment.seq.value_or(0));
        }
        // Completion can retire a call before its dispatch receipt arrives.
        // A validated receipt without a pending call has no remaining effect.
        if (absl::IsNotFound(found.status()) &&
            fast_special->second == actions::kActionDispatchStatusOutput) {
          return a11::CompletedFuture<std::uint32_t>(fragment.seq.value_or(0));
        }
        return a11::FailedFuture<std::uint32_t>(
            absl::NotFoundError("Received status for an unknown Action"));
      }
      action = *std::move(found);
      sets_dispatch_status =
          fast_special->second == actions::kActionDispatchStatusOutput;
    }
    absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node =
        sets_dispatch_status ? node_map->GetIfExistsValidated(fragment.id)
                             : node_map->GetValidated(fragment.id);
    if (!node.ok()) {
      return a11::FailedFuture<std::uint32_t>(node.status());
    }
    const std::uint32_t fallback_seq = fragment.seq.value_or(0);
    if (*node == nullptr) {
      action->SetDispatchStatus(*protocol_status);
      return a11::CompletedFuture<std::uint32_t>(fallback_seq);
    }
    if ((*node)->GetWriterAbortStatus().has_value() ||
        (*node)->WasWriterCancelled()) {
      return a11::CompletedFuture<std::uint32_t>(fallback_seq);
    }
    std::shared_ptr<nodes::AsyncNode> owned = *std::move(node);
    a11::Future<std::uint32_t> stored_future =
        owned->PutFragmentValidated(std::move(fragment));
    if (stored_future.IsReady()) {
      absl::StatusOr<std::uint32_t> stored = stored_future.Await();
      if (!stored.ok()) {
        if (IsLocalAbortWriteConflict(owned, stored.status())) {
          return a11::CompletedFuture<std::uint32_t>(fallback_seq);
        }
        return a11::FailedFuture<std::uint32_t>(stored.status());
      }
      if (action != nullptr) {
        if (sets_dispatch_status) {
          action->SetDispatchStatus(*protocol_status);
        } else {
          action->SetCompletionStatus(*protocol_status);
        }
      }
      return a11::CompletedFuture<std::uint32_t>(*stored);
    }
    return a11::ThenAfterWaiting(
        std::move(stored_future), absl::InfiniteFuture(),
        [owned, fallback_seq, action = std::move(action),
         protocol_status = std::move(protocol_status),
         sets_dispatch_status](const absl::StatusOr<std::uint32_t>& stored)
            -> absl::StatusOr<std::uint32_t> {
          if (!stored.ok()) {
            // A write refused because the writer was aborted is not this
            // dispatch's failure: the peer is told through the abort, and the
            // fragment is accounted for. Same rule as the fiber path had.
            if (IsLocalAbortWriteConflict(owned, stored.status())) {
              return fallback_seq;
            }
            return stored.status();
          }
          // Published only after the write succeeded, exactly as the fiber path
          // did: a status the Action reports is a claim that the status node
          // carries it.
          if (action != nullptr) {
            if (sets_dispatch_status) {
              action->SetDispatchStatus(*protocol_status);
            } else {
              action->SetCompletionStatus(*protocol_status);
            }
          }
          return *stored;
        });
  }

  // The last two shapes: a close marker, and a status chunk on an ordinary
  // node. The second await needs no fiber either way: what follows it only maps
  // a status to a sequence number.
  if (close_marker || (status_chunk && !fast_special.has_value())) {
    absl::StatusOr<absl::Status> carried =
        actions::StatusFromChunk(*fast_chunk);
    if (!carried.ok()) {
      return a11::FailedFuture<std::uint32_t>(carried.status());
    }
    // A retired call's final status already removed its terminal mirrors.
    // Its later closure marker carries no data and must not recreate them.
    if (close_marker && fast_special.has_value() &&
        absl::IsNotFound(GetAction(fast_special->first).status()) &&
        !node_map->Contains(fragment.id)) {
      return a11::CompletedFuture<std::uint32_t>(fragment.seq.value_or(0));
    }
    if (!close_marker && carried->ok()) {
      return a11::FailedFuture<std::uint32_t>(absl::InvalidArgumentError(
          "An ordinary node cannot be aborted with an OK status"));
    }
    const std::uint32_t seq = fragment.seq.value_or(0);
    // Created if absent, not looked up: a marker can arrive before whatever
    // would have materialised its node, and dropping it hangs the reader for
    // good. The fiber path's own note explains this at length.
    absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> node =
        node_map->GetValidated(fragment.id);
    if (!node.ok()) {
      return a11::FailedFuture<std::uint32_t>(node.status());
    }
    if (*node == nullptr) {
      return a11::CompletedFuture<std::uint32_t>(seq);
    }
    a11::Future<bool> writability = (*node)->IsWritable();
    if (writability.IsReady()) {
      const absl::StatusOr<bool> writable = writability.Await();
      if (!writable.ok()) {
        return a11::FailedFuture<std::uint32_t>(writable.status());
      }
      if ((*node)->GetWriterAbortStatus().has_value() ||
          (*node)->WasWriterCancelled() || (!*writable && !close_marker)) {
        return a11::CompletedFuture<std::uint32_t>(seq);
      }
      const bool normal_close = close_marker && carried->ok();
      a11::Task applied =
          normal_close ? (*node)->Close() : (*node)->AbortWithStatus(*carried);
      if (applied.IsReady()) {
        const absl::Status done = applied.Await().status();
        if (!done.ok() && !IsLocalTerminalConflict(*node, done, normal_close)) {
          return a11::FailedFuture<std::uint32_t>(done);
        }
        return a11::CompletedFuture<std::uint32_t>(seq);
      }
      return a11::Then(std::move(applied),
                       [seq, normal_close,
                        mirror = *node](const absl::StatusOr<a11::Unit>& done)
                           -> absl::StatusOr<std::uint32_t> {
                         if (!done.ok()) {
                           // Cancellation can win after IsWritable. Account for
                           // its marker; genuine storage closure failures have
                           // no writer abort status and still propagate.
                           if (IsLocalTerminalConflict(mirror, done.status(),
                                                       normal_close)) {
                             return seq;
                           }
                           return done.status();
                         }
                         return seq;
                       });
    }
    // Writability is not settled: fall through and let a fiber wait for it.
  }

  std::shared_ptr<Session> self = shared_from_this();
  return a11::Submit<std::uint32_t>([self = std::move(self),
                                     fragment = std::move(fragment)]() mutable
                                        -> absl::StatusOr<std::uint32_t> {
    const auto special = ActionSpecialNode(fragment.id);
    const data::Chunk* chunk = std::get_if<data::Chunk>(&fragment.data);
    std::shared_ptr<actions::Action> action;
    std::optional<absl::Status> protocol_status;

    // A closure marker reports that the peer drained the node and closed its
    // write half; it carries no value, so it is applied to the local mirror
    // rather than stored.
    if (chunk != nullptr && actions::IsCloseStatusChunk(*chunk)) {
      ABSL_ASSIGN_OR_RETURN(absl::Status closed,
                            actions::StatusFromChunk(*chunk));
      const std::uint32_t seq = fragment.seq.value_or(0);
      // Create the node
      ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> mirror,
                            self->GetNodeMap()->Get(fragment.id));
      if (mirror == nullptr) {
        return seq;
      }
      ABSL_RETURN_IF_ERROR(mirror->IsWritable().Await().status());
      if (mirror->GetWriterAbortStatus().has_value() ||
          mirror->WasWriterCancelled()) {
        return seq;
      }
      const bool normal_close = closed.ok();
      const a11::Task applied =
          normal_close ? mirror->Close()
                       : mirror->AbortWithStatus(std::move(closed));
      const absl::Status applied_status = applied.Await().status();
      if (!applied_status.ok() &&
          !IsLocalTerminalConflict(mirror, applied_status, normal_close)) {
        return applied_status;
      }
      return seq;
    }

    if (special.has_value()) {
      if (!chunk || !actions::IsStatusChunk(*chunk)) {
        return absl::InvalidArgumentError(
            "An Action status node requires a status Chunk");
      }
      ABSL_ASSIGN_OR_RETURN(absl::Status decoded,
                            actions::StatusFromChunk(*chunk));
      protocol_status = decoded;
      absl::StatusOr<std::shared_ptr<actions::Action>> found =
          self->GetAction(special->first);
      if (!found.ok()) {
        if (absl::IsNotFound(found.status()) &&
            special->second == actions::kActionStatusOutput &&
            self->ConsumeRetiredActionStatus(special->first)) {
          return fragment.seq.value_or(0);
        }
        if (absl::IsNotFound(found.status()) &&
            special->second == actions::kActionDispatchStatusOutput) {
          return fragment.seq.value_or(0);
        }
        return absl::NotFoundError("Received status for an unknown Action");
      }
      action = std::move(*found);
    }
    std::shared_ptr<nodes::NodeMap> node_map = self->GetNodeMap();
    const bool cleanup_receipt =
        special.has_value() &&
        special->second == actions::kActionDispatchStatusOutput;
    ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> node,
                          cleanup_receipt ? node_map->GetIfExists(fragment.id)
                                          : node_map->Get(fragment.id));
    if (node == nullptr) {
      action->SetDispatchStatus(*protocol_status);
      return fragment.seq.value_or(0);
    }

    if (chunk && actions::IsStatusChunk(*chunk) && !special.has_value()) {
      ABSL_ASSIGN_OR_RETURN(absl::Status decoded,
                            actions::StatusFromChunk(*chunk));
      if (decoded.ok()) {
        return absl::InvalidArgumentError(
            "An ordinary node cannot be aborted with an OK status");
      }
      ABSL_ASSIGN_OR_RETURN(bool writable, node->IsWritable().Await());
      if (writable && !node->GetWriterAbortStatus().has_value() &&
          !node->WasWriterCancelled()) {
        const auto applied = node->AbortWithStatus(decoded).Await().status();
        if (!applied.ok() && !IsLocalTerminalConflict(node, applied, false)) {
          return applied;
        }
      }
      return fragment.seq.value_or(0);
    }
    if (node->GetWriterAbortStatus().has_value() ||
        node->WasWriterCancelled()) {
      return fragment.seq.value_or(0);
    }
    absl::StatusOr<std::uint32_t> stored = node->PutFragment(fragment).Await();
    if (!stored.ok()) {
      if (IsLocalAbortWriteConflict(node, stored.status())) {
        return fragment.seq.value_or(0);
      }
      return stored.status();
    }
    if (special.has_value()) {
      if (special->second == actions::kActionDispatchStatusOutput) {
        action->SetDispatchStatus(*protocol_status);
      } else {
        action->SetCompletionStatus(*protocol_status);
      }
    }
    return *stored;
  });
}

a11::Task Session::DispatchActionMessage(
    data::ActionMessage message,
    std::shared_ptr<net::WireStream> origin_stream) {
  absl::Status validation = message.Validate();
  if (!validation.ok()) {
    return a11::FailedTask(validation);
  }
  if (thread::GetPerThreadFiberPtr() != nullptr) {
    absl::Status status = DispatchActionMessageValidated(
        std::move(message), std::move(origin_stream));
    return status.ok() ? a11::ReadyTask() : a11::FailedTask(std::move(status));
  }
  std::shared_ptr<Session> self = shared_from_this();
  return a11::SubmitTask([self = std::move(self), message = std::move(message),
                          origin_stream = std::move(origin_stream)]() mutable {
    return self->DispatchActionMessageValidated(std::move(message),
                                                std::move(origin_stream));
  });
}

struct Session::PiggybackIndex {
  absl::flat_hash_map<std::string_view, absl::InlinedVector<size_t, 2>>
      by_node_id;
};

absl::Status Session::DispatchActionMessageValidated(
    data::ActionMessage message, std::shared_ptr<net::WireStream> origin_stream,
    const std::shared_ptr<nodes::NodeMap>& cached_node_map,
    std::vector<data::NodeFragment>* absl_nullable piggybacked_fragments,
    absl::InlinedVector<std::uint8_t, 8>* absl_nullable dispatched_flags,
    std::vector<DispatchFailure>* absl_nullable pre_dispatch_failures,
    const PiggybackIndex* absl_nullable piggybacked_index) {
  if (message.name == actions::kCancelActionName) {
    std::optional<std::string> action_id;
    for (const auto& [name, value] : message.headers) {
      if (absl::AsciiStrToLower(name) == actions::kCancelActionHeader) {
        action_id = value;
        break;
      }
    }
    if (!action_id.has_value()) {
      return absl::InvalidArgumentError(
          "Cancel Action requires the __action header");
    }
    ABSL_RETURN_IF_ERROR(data::ValidateName(*action_id));
    absl::StatusOr<std::shared_ptr<actions::Action>> action =
        GetAction(*action_id);
    if (action.ok()) {
      const bool acknowledge = origin_stream != nullptr &&
                               origin_stream != (*action)->GetStream() &&
                               (*action)->HasBeenRun();
      ABSL_RETURN_IF_ERROR((*action)->Cancel());
      if (acknowledge) {
        // Recovery can cancel a retained Run through another Session
        // stream while its original transport is still blackholed.
        // Return completion to this cancellation's origin after cleanup;
        // rebinding the live ports would replay unrelated payloads.
        auto retired = (*action)->WaitForCleanup();
        retired.OnReady([active = *action, origin_stream, id = *action_id](
                            const absl::StatusOr<a11::Unit>& done) {
          auto status = actions::StatusToChunk(done.ok() ? active->GetStatus()
                                                         : done.status());
          auto node_id =
              actions::Action::MakeNodeId(id, actions::kActionStatusOutput);
          if (!status.ok() || !node_id.ok()) {
            return;
          }
          origin_stream
              ->Send({.node_fragments = {{.id = *std::move(node_id),
                                          .data = *std::move(status),
                                          .seq = 0,
                                          .continued = false}}})
              .IgnoreError();
        });
      }
      return absl::OkStatus();
    }
    if (action.status().code() == absl::StatusCode::kNotFound) {
      return absl::OkStatus();
    }
    return action.status();
  }

  absl::Status dispatch_status;
  bool unknown_action = false;
  bool action_has_no_handler = false;
  bool coalescing_started = false;
  std::shared_ptr<actions::Action> created_action;
  std::shared_ptr<actions::ActionRegistry> registry;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->phase != Phase::kOpen || state_->remote_closed) {
      dispatch_status = absl::FailedPreconditionError(
          "Session is no longer accepting Actions");
    } else {
      registry = GetActionRegistry();
      if (registry == nullptr) {
        dispatch_status =
            absl::FailedPreconditionError("Session has no ActionRegistry");
      } else {
        auto& shard = state_->ShardForAction(message.id);
        thread::internal::SpinLockGuard actions_lock(&shard.mu);
        if (shard.actions.find(message.id) != shard.actions.end()) {
          dispatch_status =
              absl::AlreadyExistsError("Action already exists in the Session");
        }
      }
    }
  }
  if (dispatch_status.ok()) {
    const std::shared_ptr<nodes::NodeMap>& effective_node_map =
        cached_node_map != nullptr ? cached_node_map : GetNodeMap();
    absl::StatusOr<std::shared_ptr<actions::Action>> action =
        registry->MakeAction(message.name, message.id, effective_node_map,
                             origin_stream, shared_from_this());
    if (!action.ok()) {
      dispatch_status = action.status();
      unknown_action = absl::IsNotFound(dispatch_status);
    } else {
      created_action = *std::move(action);
      dispatch_status = created_action->MapPortsFromValidatedMessage(message);
      for (const auto& [name, value] : message.headers) {
        if (!dispatch_status.ok()) {
          break;
        }
        dispatch_status = created_action->SetHeader(name, value);
      }
      if (dispatch_status.ok()) {
        dispatch_status = registry->ResolveAuthorization(created_action);
      }
      if (dispatch_status.ok()) {
        (void)created_action->ClearInputsAfterRun();
        (void)created_action->ClearOutputsAfterRun();
        // The receiver applies its own input autofills (which may differ
        // from the caller's) before running and before this WireMessage's
        // node fragments are dispatched.
        dispatch_status = created_action->ApplyInputAutofills();
        if (dispatch_status.ok()) {
          action_has_no_handler = !created_action->HasHandler();
          bool pre_dispatch_failed = false;
          if (!action_has_no_handler && piggybacked_fragments != nullptr &&
              dispatched_flags != nullptr && pre_dispatch_failures != nullptr &&
              !created_action->HasInputAutofills() && !message.inputs.empty()) {
            // Deliver piggybacked fragments targeting this action's mapped
            // inputs ahead of Run() so synchronous handlers read them inline
            // without suspending.
            auto dispatch_piggybacked = [&](size_t frag_index) {
              if ((*dispatched_flags)[frag_index] != 0) {
                return;
              }
              (*dispatched_flags)[frag_index] = 1;
              absl::Status frag_status =
                  DispatchNodeFragmentValidated(
                      std::move((*piggybacked_fragments)[frag_index]),
                      effective_node_map)
                      .Await()
                      .status();
              if (!frag_status.ok()) {
                pre_dispatch_failed = true;
                pre_dispatch_failures->push_back(DispatchFailure{
                    .element_type = "node_fragment",
                    .element_index = frag_index,
                    .status = std::move(frag_status),
                });
              }
            };
            if (piggybacked_index != nullptr) {
              if (message.inputs.size() == 1) {
                const auto it =
                    piggybacked_index->by_node_id.find(message.inputs[0].id);
                if (it != piggybacked_index->by_node_id.end()) {
                  for (const size_t frag_index : it->second) {
                    dispatch_piggybacked(frag_index);
                  }
                }
              } else {
                absl::InlinedVector<size_t, 8> matched_indices;
                for (const data::Port& port : message.inputs) {
                  const auto it = piggybacked_index->by_node_id.find(port.id);
                  if (it != piggybacked_index->by_node_id.end()) {
                    matched_indices.insert(matched_indices.end(),
                                           it->second.begin(),
                                           it->second.end());
                  }
                }
                std::sort(matched_indices.begin(), matched_indices.end());
                for (const size_t frag_index : matched_indices) {
                  dispatch_piggybacked(frag_index);
                }
              }
            } else {
              for (size_t index = 0; index < piggybacked_fragments->size();
                   ++index) {
                if ((*dispatched_flags)[index] != 0) {
                  continue;
                }
                const std::string& frag_id = (*piggybacked_fragments)[index].id;
                bool matches_input = false;
                for (const data::Port& port : message.inputs) {
                  if (port.id == frag_id) {
                    matches_input = true;
                    break;
                  }
                }
                if (!matches_input) {
                  continue;
                }
                dispatch_piggybacked(index);
              }
            }
          }
          if (!action_has_no_handler && origin_stream != nullptr &&
              !pre_dispatch_failed) {
            created_action->BeginCoalescedDispatch(
                origin_stream, state_->options.max_single_message_size);
            coalescing_started = true;
          }
          absl::StatusOr<std::shared_ptr<actions::Action>> started =
              created_action->Run();
          dispatch_status = started.status();
          if (!dispatch_status.ok() && coalescing_started) {
            created_action->AbortCoalescedDispatch();
            coalescing_started = false;
          } else if (dispatch_status.ok() && pre_dispatch_failed) {
            created_action->Cancel().IgnoreError();
          }
        }
      }
    }
  }

  if (origin_stream != nullptr) {
    if (dispatch_status.ok() && coalescing_started) {
      return created_action->FinishCoalescedDispatch(origin_stream);
    }
    if (!dispatch_status.ok()) {
      const auto reason = unknown_action ? actions::kUnknownActionDispatchReason
                          : action_has_no_handler
                              ? actions::kDisabledActionDispatchReason
                              : actions::kOtherDispatchReason;
      auto details = StatusDetails(dispatch_status);
      if (!details.is_array()) {
        details = nlohmann::json::array();
      }
      details.push_back(
          {{"type", actions::kDispatchRejectedPayload}, {"reason", reason}});
      dispatch_status = MakeStatus(dispatch_status.code(),
                                   dispatch_status.message(), details);
      dispatch_status.SetPayload(actions::kDispatchRejectedPayload,
                                 absl::Cord(reason));
    }
    ABSL_ASSIGN_OR_RETURN(data::Chunk chunk,
                          actions::StatusToChunk(dispatch_status));
    ABSL_ASSIGN_OR_RETURN(
        std::string dispatch_id,
        actions::Action::MakeNodeId(message.id,
                                    actions::kActionDispatchStatusOutput));
    data::WireMessage report;
    report.node_fragments.push_back(data::NodeFragment{
        .id = dispatch_id,
        .data = chunk,
        .seq = 0,
        .continued = false,
    });
    if (!dispatch_status.ok()) {
      for (const auto& port : message.outputs) {
        report.node_fragments.push_back(data::NodeFragment{
            .id = port.id, .data = chunk, .seq = 0, .continued = false});
      }
      ABSL_ASSIGN_OR_RETURN(std::string status_id,
                            actions::Action::MakeNodeId(
                                message.id, actions::kActionStatusOutput));
      report.node_fragments.push_back(data::NodeFragment{
          .id = status_id,
          .data = chunk,
          .seq = 0,
          .continued = false,
      });
      ABSL_ASSIGN_OR_RETURN(auto closed,
                            data::MakeStatusChunk(absl::OkStatus(), true));
      report.node_fragments.push_back(data::NodeFragment{
          .id = std::move(status_id),
          .data = std::move(closed),
          .seq = 0,
          .continued = false,
      });
    }
    ABSL_RETURN_IF_ERROR(origin_stream->Send(std::move(report)));
    // A successfully reported dispatch failure is local to the Action,
    // not a reason to abort its shared stream.
    return absl::OkStatus();
  }
  return dispatch_status;
}

a11::Task Session::DispatchAction(
    const std::shared_ptr<actions::Action>& action) {
  if (action == nullptr) {
    return a11::FailedTask(
        absl::InvalidArgumentError("action must not be null"));
  }
  if (action->GetNodeMap() == nullptr) {
    action->BindNodeMap(GetNodeMap()).IgnoreError();
  }
  if (action->GetRegistry() == nullptr) {
    action->BindRegistry(GetActionRegistry()).IgnoreError();
  }
  if (absl::Status status = action->BindSession(shared_from_this());
      !status.ok()) {
    return a11::FailedTask(std::move(status));
  }
  const absl::StatusOr<std::shared_ptr<actions::Action>> started =
      action->Run();
  return started.ok() ? a11::ReadyTask() : a11::FailedTask(started.status());
}

a11::Task Session::DispatchWireMessage(
    data::WireMessage message, std::shared_ptr<net::WireStream> origin_stream) {
  if (const absl::Status validation_status = message.Validate();
      !validation_status.ok()) {
    return a11::FailedTask(validation_status);
  }
  if (thread::GetPerThreadFiberPtr() != nullptr) {
    absl::Status status =
        DispatchWireMessageImpl(std::move(message), std::move(origin_stream));
    return status.ok() ? a11::ReadyTask() : a11::FailedTask(std::move(status));
  }
  std::shared_ptr<Session> self = shared_from_this();
  return a11::SubmitTask([self = std::move(self), message = std::move(message),
                          origin_stream = std::move(origin_stream)]() mutable {
    return self->DispatchWireMessageImpl(std::move(message),
                                         std::move(origin_stream));
  });
}

absl::Status Session::DispatchWireMessageImpl(
    data::WireMessage message, std::shared_ptr<net::WireStream> origin_stream) {
  std::vector<DispatchFailure> failures;
  std::vector<DispatchFailure> fragment_failures;
  absl::InlinedVector<std::uint8_t, 8> dispatched_flags;

  const std::shared_ptr<nodes::NodeMap> cached_node_map = GetNodeMap();
  // Actions are dispatched before node fragments so a receiver applies
  // its own input autofills (and closes those inputs) ahead of any
  // fragments in the same WireMessage that target them.
  const bool try_piggyback =
      !message.actions.empty() && !message.node_fragments.empty();
  std::optional<PiggybackIndex> piggybacked_index;
  if (try_piggyback) {
    dispatched_flags.assign(message.node_fragments.size(), 0);
    if (message.actions.size() > 1) {
      piggybacked_index.emplace();
      piggybacked_index->by_node_id.reserve(message.node_fragments.size());
      for (size_t frag_idx = 0; frag_idx < message.node_fragments.size();
           ++frag_idx) {
        piggybacked_index->by_node_id[message.node_fragments[frag_idx].id]
            .push_back(frag_idx);
      }
    }
  }
  const bool batch_action_replies =
      message.actions.size() > 1 && origin_stream != nullptr;
  if (batch_action_replies) {
    origin_stream->BeginSendBatch();
  }
  size_t actions_in_batch = 0;
  for (size_t index = 0; index < message.actions.size(); ++index) {
    data::ActionMessage& action = message.actions[index];
    absl::Status status = DispatchActionMessageValidated(
        std::move(action), origin_stream, cached_node_map,
        try_piggyback ? &message.node_fragments : nullptr,
        try_piggyback ? &dispatched_flags : nullptr,
        try_piggyback ? &fragment_failures : nullptr,
        piggybacked_index.has_value() ? &*piggybacked_index : nullptr);
    if (!status.ok()) {
      failures.push_back(DispatchFailure{
          .element_type = "action_message",
          .element_index = index,
          .status = std::move(status),
      });
    }
    ++actions_in_batch;
    if (batch_action_replies && actions_in_batch >= 32 &&
        index + 1 < message.actions.size()) {
      origin_stream->EndSendBatch();
      origin_stream->BeginSendBatch();
      actions_in_batch = 0;
    }
  }
  if (batch_action_replies) {
    origin_stream->EndSendBatch();
  }

  auto record_fragment_error = [&](size_t index, std::string_view fragment_id,
                                   absl::Status status) {
    // A rejected write to an Action input (e.g. a caller trying to
    // populate a receiver-autofilled, now-closed input) cancels the
    // owning Action so the failure propagates back to the caller.
    const size_t separator = fragment_id.find('#');
    if (separator != std::string_view::npos) {
      CancelAction(fragment_id.substr(0, separator)).IgnoreError();
    }
    fragment_failures.push_back(DispatchFailure{
        .element_type = "node_fragment",
        .element_index = index,
        .status = std::move(status),
    });
  };

  size_t remaining_count = 0;
  size_t single_index = 0;
  if (try_piggyback) {
    for (size_t index = 0; index < dispatched_flags.size(); ++index) {
      if (dispatched_flags[index] == 0) {
        single_index = index;
        ++remaining_count;
      }
    }
  } else {
    remaining_count = message.node_fragments.size();
    single_index = 0;
  }

  if (remaining_count == 1) {
    // Single-fragment zero-allocation fast path.
    data::NodeFragment& fragment = message.node_fragments[single_index];
    char id_buf[256];
    std::string id_overflow;
    std::string_view fragment_id;
    if (fragment.id.size() <= sizeof(id_buf)) {
      std::memcpy(id_buf, fragment.id.data(), fragment.id.size());
      fragment_id = std::string_view(id_buf, fragment.id.size());
    } else {
      id_overflow = fragment.id;
      fragment_id = id_overflow;
    }
    absl::Status status =
        DispatchNodeFragmentValidated(std::move(fragment), cached_node_map)
            .Await()
            .status();
    if (!status.ok()) {
      record_fragment_error(single_index, fragment_id, std::move(status));
    }
  } else if (remaining_count > 1) {
    // Inline synchronous fast path for N > 1 fragments: deliver ready sync
    // fragments directly in element order with zero map/vector/closure
    // allocations or fiber spawns; only materialize async node groups when a
    // fragment actually suspends.
    struct AsyncNodeGroup {
      size_t head_index = 0;
      std::string node_id;
      a11::Future<std::uint32_t> head_future;
      std::vector<size_t> remaining_indices;
    };

    struct AsyncDispatchState {
      std::vector<std::string> group_order;
      absl::flat_hash_map<std::string, AsyncNodeGroup> groups;
    };

    std::optional<AsyncDispatchState> async_state;
    absl::InlinedVector<std::uint8_t, 16> skipped_indices;

    const auto is_ok_close_for = [&](size_t candidate_idx,
                                     std::string_view target_id) -> bool {
      if (candidate_idx >= message.node_fragments.size()) {
        return false;
      }
      if (try_piggyback && dispatched_flags[candidate_idx] != 0) {
        return false;
      }
      if (candidate_idx < skipped_indices.size() &&
          skipped_indices[candidate_idx] != 0) {
        return false;
      }
      const data::NodeFragment& cand = message.node_fragments[candidate_idx];
      if (cand.id != target_id) {
        return false;
      }
      const data::Chunk* cand_chunk = std::get_if<data::Chunk>(&cand.data);
      if (cand_chunk == nullptr || !actions::IsCloseStatusChunk(*cand_chunk)) {
        return false;
      }
      absl::StatusOr<absl::Status> carried =
          actions::StatusFromChunk(*cand_chunk);
      return carried.ok() && carried->ok();
    };

    for (size_t index = 0; index < message.node_fragments.size(); ++index) {
      if (try_piggyback && dispatched_flags[index] != 0) {
        continue;
      }
      if (index < skipped_indices.size() && skipped_indices[index] != 0) {
        continue;
      }
      data::NodeFragment& fragment = message.node_fragments[index];
      if (async_state.has_value()) {
        const auto existing = async_state->groups.find(fragment.id);
        if (existing != async_state->groups.end()) {
          // Preserve strict element ordering for fragments sharing a node id.
          existing->second.remaining_indices.push_back(index);
          continue;
        }
      }

      // Coalesced reply fast path: avoid materializing transient __log__ and
      // __status__ AsyncNodes when their close markers arrive in the exact same
      // WireMessage and no caller has opened those nodes.
      if (const data::Chunk* fast_chunk =
              std::get_if<data::Chunk>(&fragment.data);
          fast_chunk != nullptr) {
        // 1. <id>#__log__ OK close chunk paired with <id>#__status__ + close
        //    later in the same WireMessage.
        if (fragment.id.size() > actions::kActionLogOutput.size() + 1 &&
            fragment.id.ends_with(actions::kActionLogOutput) &&
            fragment.id[fragment.id.size() - actions::kActionLogOutput.size() -
                        1] == '#' &&
            actions::IsCloseStatusChunk(*fast_chunk)) {
          const absl::StatusOr<absl::Status> carried =
              actions::StatusFromChunk(*fast_chunk);
          if (carried.ok() && carried->ok()) {
            const auto existing_log =
                cached_node_map->GetIfExistsValidated(fragment.id);
            if (existing_log.ok() && *existing_log == nullptr) {
              const std::string_view action_id =
                  std::string_view(fragment.id)
                      .substr(0, fragment.id.size() -
                                     actions::kActionLogOutput.size() - 1);
              const auto found_action = GetAction(action_id);
              if (found_action.ok() &&
                  (*found_action)->ClearOutputsAfterRunEnabled()) {
                // Verify <action_id>#__status__ + OK close follow in this
                // WireMessage (typical coalesced reply layout: index+1, index+2).
                char status_buf[256];
                std::string status_overflow;
                std::string_view status_id_view;
                const size_t needed =
                    action_id.size() + 1 + actions::kActionStatusOutput.size();
                if (needed <= sizeof(status_buf)) {
                  std::memcpy(status_buf, action_id.data(), action_id.size());
                  status_buf[action_id.size()] = '#';
                  std::memcpy(status_buf + action_id.size() + 1,
                              actions::kActionStatusOutput.data(),
                              actions::kActionStatusOutput.size());
                  status_id_view = std::string_view(status_buf, needed);
                } else {
                  status_overflow = absl::StrCat(action_id, "#",
                                                 actions::kActionStatusOutput);
                  status_id_view = status_overflow;
                }
                bool has_status_pair = false;
                const size_t look_limit =
                    std::min(message.node_fragments.size() - 1, index + 8);
                for (size_t look = index + 1; look < look_limit; ++look) {
                  if (message.node_fragments[look].id == status_id_view &&
                      is_ok_close_for(look + 1, status_id_view)) {
                    has_status_pair = true;
                    break;
                  }
                }
                if (has_status_pair) {
                  (*found_action)->MarkCoalescedLogClosed();
                  continue;
                }
              }
            }
          }
        }
        // 2. <id>#__status__ status chunk immediately followed by its OK close
        //    chunk in the same WireMessage.
        if (fragment.id.size() > actions::kActionStatusOutput.size() + 1 &&
            fragment.id.ends_with(actions::kActionStatusOutput) &&
            fragment.id[fragment.id.size() -
                        actions::kActionStatusOutput.size() - 1] == '#' &&
            actions::IsStatusChunk(*fast_chunk) &&
            !actions::IsCloseStatusChunk(*fast_chunk) &&
            is_ok_close_for(index + 1, fragment.id)) {
          const absl::StatusOr<absl::Status> decoded =
              actions::StatusFromChunk(*fast_chunk);
          if (decoded.ok()) {
            const std::string_view action_id =
                std::string_view(fragment.id)
                    .substr(0, fragment.id.size() -
                                   actions::kActionStatusOutput.size() - 1);
            const auto found_action = GetAction(action_id);
            if (found_action.ok() &&
                (*found_action)->ClearOutputsAfterRunEnabled()) {
              const auto existing_status =
                  cached_node_map->GetIfExistsValidated(fragment.id);
              if (existing_status.ok() && *existing_status == nullptr) {
                if (skipped_indices.empty()) {
                  skipped_indices.assign(message.node_fragments.size(), 0);
                }
                skipped_indices[index + 1] = 1;
                (*found_action)->MarkCoalescedStatusClosed();
                (*found_action)->SetCompletionStatus(*decoded);
                continue;
              }
            }
          }
        }
      }

      char id_buf[256];
      std::string id_overflow;
      std::string_view fragment_id;
      if (fragment.id.size() <= sizeof(id_buf)) {
        std::memcpy(id_buf, fragment.id.data(), fragment.id.size());
        fragment_id = std::string_view(id_buf, fragment.id.size());
      } else {
        id_overflow = fragment.id;
        fragment_id = id_overflow;
      }

      a11::Future<std::uint32_t> pending =
          DispatchNodeFragmentValidated(std::move(fragment), cached_node_map);
      if (pending.IsReady()) {
        absl::Status status = pending.Await().status();
        if (!status.ok()) {
          record_fragment_error(index, fragment_id, std::move(status));
        }
        continue;
      }

      if (!async_state.has_value()) {
        async_state.emplace();
      }
      std::string owned_id(fragment_id);
      async_state->group_order.push_back(owned_id);
      async_state->groups.emplace(owned_id,
                                  AsyncNodeGroup{
                                      .head_index = index,
                                      .node_id = owned_id,
                                      .head_future = std::move(pending),
                                      .remaining_indices = {},
                                  });
    }

    if (async_state.has_value()) {
      thread::Mutex failure_mu;
      auto run_group = [this, &message, &fragment_failures,
                        &failure_mu](AsyncNodeGroup* absl_nonnull group) {
        auto record_async_error = [&](size_t index,
                                      std::string_view fragment_id,
                                      absl::Status status) {
          const size_t separator = fragment_id.find('#');
          if (separator != std::string_view::npos) {
            CancelAction(fragment_id.substr(0, separator)).IgnoreError();
          }
          thread::MutexLock lock(&failure_mu);
          fragment_failures.push_back(DispatchFailure{
              .element_type = "node_fragment",
              .element_index = index,
              .status = std::move(status),
          });
        };
        absl::Status head_status = group->head_future.Await().status();
        if (!head_status.ok()) {
          record_async_error(group->head_index, group->node_id,
                             std::move(head_status));
        }
        for (const size_t index : group->remaining_indices) {
          data::NodeFragment& fragment = message.node_fragments[index];
          absl::Status status =
              DispatchNodeFragmentValidated(std::move(fragment))
                  .Await()
                  .status();
          if (!status.ok()) {
            record_async_error(index, group->node_id, std::move(status));
          }
        }
      };

      if (async_state->group_order.size() == 1) {
        run_group(&async_state->groups.at(async_state->group_order.front()));
      } else {
        std::vector<absl::AnyInvocable<absl::Status() &&>> dispatches;
        dispatches.reserve(async_state->group_order.size());
        for (const std::string& id : async_state->group_order) {
          AsyncNodeGroup* group = &async_state->groups.at(id);
          dispatches.emplace_back([run_group, group]() -> absl::Status {
            run_group(group);
            return absl::OkStatus();
          });
        }
        a11::RunAllToCompletion(std::move(dispatches)).IgnoreError();
      }
    }
  }

  // In element order regardless of which group finished first, so the
  // same message always produces the same error whichever way it was
  // scheduled.
  if (fragment_failures.size() > 1) {
    std::sort(fragment_failures.begin(), fragment_failures.end(),
              [](const DispatchFailure& left, const DispatchFailure& right) {
                return left.element_index < right.element_index;
              });
  }
  for (DispatchFailure& failure : fragment_failures) {
    failures.push_back(std::move(failure));
  }
  if (failures.empty()) {
    return absl::OkStatus();
  }
  absl::StatusCode code = failures.front().status.code();
  nlohmann::json details = nlohmann::json::array();
  for (const DispatchFailure& failure : failures) {
    if (failure.status.code() != code) {
      code = absl::StatusCode::kUnknown;
    }
    details.push_back({{"element_type", failure.element_type},
                       {"element_index", failure.element_index},
                       {"status", StatusToJsonOrEmptyDetails(failure.status)}});
  }
  return MakeStatus(
      code,
      absl::StrCat("Failed to dispatch ", failures.size(), " of ",
                   message.node_fragments.size() + message.actions.size(),
                   " WireMessage elements"),
      details);
}

bool Session::IsClosed() const {
  thread::MutexLock lock(&state_->mu);
  return state_->remote_closed || state_->phase != Phase::kOpen;
}

bool Session::IsDone() const {
  thread::MutexLock lock(&state_->mu);
  return state_->destroyed;
}

a11::Task Session::Done() const {
  thread::MutexLock lock(&state_->mu);
  return state_->done_future;
}

absl::Status Session::GetStatus() const {
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    expired = state_->phase == Phase::kOpen && state_->deadline <= absl::Now();
  }
  if (expired) {
    (void)const_cast<Session*>(this)->Abort(
        absl::DeadlineExceededError("The Session deadline has been exceeded"));
  }
  thread::MutexLock lock(&state_->mu);
  return state_->status;
}

absl::StatusOr<a11::Task> Session::AddStream(
    std::shared_ptr<net::WireStream> stream, StreamMode mode) {
  if (stream == nullptr) {
    return absl::InvalidArgumentError("stream must not be null");
  }
  if (deadline() <= absl::Now()) {
    (void)Abort(
        absl::DeadlineExceededError("The Session deadline has been exceeded"));
  }
  std::string stream_id = stream->GetId();
  auto stream_state = std::make_shared<StreamState>(stream, stream_id);
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->phase != Phase::kOpen || state_->remote_closed) {
      return absl::FailedPreconditionError(
          "No streams can be attached after the Session ends");
    }
    if (state_->streams.find(stream_id) != state_->streams.end() ||
        state_->stream_states.find(stream.get()) !=
            state_->stream_states.end()) {
      return absl::AlreadyExistsError(
          "Stream is already attached to the Session");
    }
    state_->streams.emplace(stream_id, stream_state);
    state_->stream_states.emplace(stream.get(), stream_state);
    state_->stream_order.push_back(stream.get());
    state_->no_stream_since.reset();
  }
  NotifyStateChanged();
  std::weak_ptr<Session> weak = shared_from_this();
  // The Session owns StreamState, which owns the transport. Installed
  // transport callbacks borrow that state to avoid retaining their own owner.
  std::weak_ptr<StreamState> weak_stream_state = stream_state;
  net::OnMessage on_message =
      [weak,
       weak_stream_state](std::optional<data::WireMessage> message) mutable {
        std::shared_ptr<Session> self = weak.lock();
        auto active = weak_stream_state.lock();
        return self != nullptr && active != nullptr
                   ? self->HandleStreamMessage(active, std::move(message))
                   : a11::FailedTask(
                         absl::CancelledError("Session stream was removed"));
      };
  net::OnDone on_done = [weak, weak_stream_state]() {
    std::shared_ptr<Session> self = weak.lock();
    auto active = weak_stream_state.lock();
    return self != nullptr && active != nullptr ? self->HandleStreamDone(active)
                                                : a11::ReadyTask();
  };
  // Run the transport's Start()/Accept() on the runtime's fiber pool rather
  // than the caller's thread.
  a11::Task startup = a11::SubmitTask(
      [stream = std::move(stream), mode, on_message = std::move(on_message),
       on_done = std::move(on_done)]() mutable -> absl::Status {
        a11::Task started =
            mode == StreamMode::kStart
                ? stream->Start(std::move(on_message), std::move(on_done))
                : stream->Accept(std::move(on_message), std::move(on_done));
        return started.Await().status();
      });
  a11::SharedPromise<a11::Unit> promise;
  a11::Task attached = promise.future();
  std::weak_ptr<Session> cleanup = shared_from_this();
  startup.OnReady([cleanup, stream_state,
                   promise](const absl::StatusOr<a11::Unit>& result) {
    if (!result.ok()) {
      std::shared_ptr<Session> session = cleanup.lock();
      if (session != nullptr) {
        session->RemoveStream(stream_state);
      }
    }
    promise.SetResult(result).IgnoreError();
  });
  promise
      .SetCancellationCallback([cleanup, stream_state, startup,
                                promise]() mutable {
        startup.Cancel().IgnoreError();
        std::shared_ptr<Session> session = cleanup.lock();
        if (session != nullptr) {
          session->RemoveStream(stream_state);
        }
        promise
            .SetStatus(
                absl::CancelledError("Session stream startup was cancelled"))
            .IgnoreError();
      })
      .IgnoreError();
  return attached;
}

a11::Task Session::HandleStreamMessage(
    const std::shared_ptr<StreamState>& stream_state,
    std::optional<data::WireMessage> message) {
  auto run_impl = [self = shared_from_this(), stream_state,
                   message = std::move(message)]() mutable -> absl::Status {
    if (!message.has_value()) {
      {
        thread::MutexLock lock(&self->state_->mu);
        stream_state->remote_half_closed = true;
        if (stream_state->pump_waiting) {
          stream_state->pump_cv.SignalAll();
        }
        ++self->state_->changed_waiters;
        const thread::WaitResult waited =
            self->state_->changed.WaitUntil(&self->state_->mu, [&]() {
              self->state_->mu.AssertHeld();
              return !stream_state->accepting_messages ||
                     self->state_->phase == Phase::kAborted ||
                     stream_state->half_close_delivered ||
                     stream_state->outstanding_messages == 0;
            });
        --self->state_->changed_waiters;
        if (!stream_state->accepting_messages ||
            self->state_->phase == Phase::kAborted ||
            stream_state->half_close_delivered) {
          return absl::OkStatus();
        }
        if (waited == thread::WaitResult::kCancelled) {
          return absl::CancelledError("Session stream callback was cancelled");
        }
      }
      std::optional<data::ByteMap> trailers =
          stream_state->stream->GetTrailers();
      if (trailers.has_value()) {
        const data::Bytes* session_status = nullptr;
        for (const auto& [name, value] : *trailers) {
          if (absl::AsciiStrToLower(name) == kSessionStatusHeader) {
            session_status = &value;
            break;
          }
        }
        if (session_status != nullptr) {
          ABSL_ASSIGN_OR_RETURN(absl::Status decoded,
                                data::UnpackStatus(*session_status));
          if (!decoded.ok()) {
            return absl::FailedPreconditionError(
                "A peer must abort, not half-close, a failed Session");
          }
          thread::MutexLock lock(&self->state_->mu);
          self->state_->remote_closed = true;
          self->state_->accepting_actions.store(false,
                                                std::memory_order_release);
        }
      }
      OnSessionStreamMessage callback;
      {
        thread::MutexLock lock(&self->state_->mu);
        if (!stream_state->accepting_messages ||
            self->state_->phase == Phase::kAborted) {
          return absl::OkStatus();
        }
        stream_state->half_close_delivered = true;
        callback = self->state_->on_message;
      }
      return callback(std::nullopt, stream_state->stream, self)
          .Await()
          .status();
    }

    size_t size = message->ApproxBytes();
    if (!stream_state->stream->PreservesObjects()) {
      if (!stream_state->stream->ValidatesIncomingMessages()) {
        ABSL_RETURN_IF_ERROR(message->Validate());
      }
      if (size > self->state_->options.max_single_message_size / 2) {
        size = message->EncodedMsgpackSize();
      }
    }
    if (size > self->state_->options.max_single_message_size) {
      return absl::OutOfRangeError(
          "Incoming WireMessage exceeds max_single_message_size");
    }
    if (thread::GetPerThreadFiberPtr() != nullptr &&
        self->state_->uses_default_dispatcher) {
      bool run_inline = false;
      {
        thread::MutexLock lock(&self->state_->mu);
        if (!stream_state->message_pump_running &&
            stream_state->pending_messages.empty()) {
          const auto can_admit =
              [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(self->state_->mu) {
                if (!stream_state->accepting_messages ||
                    self->state_->phase == Phase::kAborted) {
                  return true;
                }
                const bool counts_fit =
                    self->state_->buffered_messages <
                        self->state_->options.max_buffered_messages_total &&
                    stream_state->outstanding_messages <
                        self->state_->options.max_buffered_messages_per_stream;
                const bool total_bytes_fit =
                    self->state_->buffered_bytes == 0 ||
                    self->state_->buffered_bytes + size <=
                        self->state_->options.max_buffered_bytes_total;
                const bool stream_bytes_fit =
                    stream_state->outstanding_bytes == 0 ||
                    stream_state->outstanding_bytes + size <=
                        self->state_->options.max_buffered_bytes_per_stream;
                return counts_fit && total_bytes_fit && stream_bytes_fit;
              };
          if (can_admit()) {
            if (!stream_state->accepting_messages ||
                self->state_->phase == Phase::kAborted) {
              return absl::OkStatus();
            }
            ++self->state_->buffered_messages;
            self->state_->buffered_bytes += size;
            ++stream_state->outstanding_messages;
            stream_state->outstanding_bytes += size;
            run_inline = true;
          }
        }
      }
      if (run_inline) {
        absl::Status callback_status = self->DispatchWireMessageImpl(
            std::move(*message), stream_state->stream);
        if (thread::Cancelled()) {
          callback_status =
              absl::CancelledError("Session message callback was cancelled");
        }
        bool session_aborted = false;
        bool notify = false;
        {
          thread::MutexLock lock(&self->state_->mu);
          session_aborted = self->state_->phase == Phase::kAborted;
          --self->state_->buffered_messages;
          self->state_->buffered_bytes -= size;
          --stream_state->outstanding_messages;
          stream_state->outstanding_bytes -= size;
          if (!callback_status.ok()) {
            stream_state->accepting_messages = false;
          }
          notify = self->state_->changed_waiters > 0 ||
                   stream_state->remote_half_closed ||
                   stream_state->done_started ||
                   self->state_->phase != Phase::kOpen || !callback_status.ok();
        }
        if (notify) {
          self->NotifyStateChanged();
        }
        if (!callback_status.ok() && !session_aborted) {
          LOG(WARNING) << "Session " << self->state_->id << " aborting stream "
                       << stream_state->id
                       << " after message callback failure: "
                       << callback_status;
          (void)stream_state->stream->Abort(callback_status);
        }
        return absl::OkStatus();
      }
    }

    bool start_pump = false;
    bool wake_pump = false;
    {
      thread::MutexLock lock(&self->state_->mu);
      const auto can_admit =
          [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(self->state_->mu) {
            if (!stream_state->accepting_messages ||
                self->state_->phase == Phase::kAborted) {
              return true;
            }
            const bool counts_fit =
                self->state_->buffered_messages <
                    self->state_->options.max_buffered_messages_total &&
                stream_state->outstanding_messages <
                    self->state_->options.max_buffered_messages_per_stream;
            const bool total_bytes_fit =
                self->state_->buffered_bytes == 0 ||
                self->state_->buffered_bytes + size <=
                    self->state_->options.max_buffered_bytes_total;
            const bool stream_bytes_fit =
                stream_state->outstanding_bytes == 0 ||
                stream_state->outstanding_bytes + size <=
                    self->state_->options.max_buffered_bytes_per_stream;
            return counts_fit && total_bytes_fit && stream_bytes_fit;
          };
      if (!can_admit()) {
        ++self->state_->changed_waiters;
        const thread::WaitResult waited =
            self->state_->changed.WaitUntil(&self->state_->mu, [&]() {
              self->state_->mu.AssertHeld();
              return can_admit();
            });
        --self->state_->changed_waiters;
        if (waited == thread::WaitResult::kCancelled) {
          return absl::CancelledError(
              "Session message buffering was cancelled");
        }
      }
      if (!stream_state->accepting_messages ||
          self->state_->phase == Phase::kAborted) {
        return absl::OkStatus();
      }
      ++self->state_->buffered_messages;
      self->state_->buffered_bytes += size;
      ++stream_state->outstanding_messages;
      stream_state->outstanding_bytes += size;
      stream_state->pending_messages.emplace_back(std::move(*message), size);
      if (!stream_state->message_pump_running) {
        stream_state->message_pump_running = true;
        start_pump = true;
      } else if (stream_state->pump_waiting) {
        wake_pump = true;
      }
    }
    if (wake_pump) {
      stream_state->pump_cv.Signal();
    } else if (start_pump) {
      // The persistent pump runs the session message callback synchronously
      // (msgpack decode, action creation, exception unwinding, and any tracing
      // spans) before Await()-ing, so it needs a full-size stack.
      std::function<void()> cancel = a11::ScheduleCancelable(
          [self, stream_state] { self->ProcessStreamMessages(stream_state); });
      thread::MutexLock lock(&self->state_->mu);
      if (stream_state->message_pump_running) {
        stream_state->message_pump_cancel = std::move(cancel);
      }
    }
    // Transport backpressure covers bounded admission. User callbacks run in
    // the per-stream pump so one slow callback does not hold the transport's
    // delivery stack or reorder later Action messages on the same stream.
    return absl::OkStatus();
  };

  if (thread::GetPerThreadFiberPtr() != nullptr) {
    absl::Status status = run_impl();
    return status.ok() ? a11::ReadyTask() : a11::FailedTask(std::move(status));
  }
  return a11::SubmitTask(std::move(run_impl));
}

void Session::ProcessStreamMessages(
    const std::shared_ptr<StreamState>& stream_state) {
  std::shared_ptr<Session> self = shared_from_this();
  std::deque<std::pair<data::WireMessage, size_t>> batch;
  while (true) {
    {
      thread::MutexLock lock(&state_->mu);
      while (stream_state->pending_messages.empty()) {
        if (!stream_state->accepting_messages ||
            state_->phase == Phase::kAborted || stream_state->done_started ||
            stream_state->done ||
            (stream_state->remote_half_closed &&
             stream_state->outstanding_messages == 0)) {
          stream_state->message_pump_running = false;
          stream_state->message_pump_cancel = {};
          return;
        }
        stream_state->pump_waiting = true;
        const thread::WaitResult waited =
            stream_state->pump_cv.WaitUntil(&state_->mu, [&]() {
              state_->mu.AssertHeld();
              return !stream_state->pending_messages.empty() ||
                     !stream_state->accepting_messages ||
                     state_->phase == Phase::kAborted ||
                     stream_state->done_started || stream_state->done ||
                     (stream_state->remote_half_closed &&
                      stream_state->outstanding_messages == 0);
            });
        stream_state->pump_waiting = false;
        if (waited == thread::WaitResult::kCancelled) {
          stream_state->message_pump_running = false;
          stream_state->message_pump_cancel = {};
          return;
        }
      }
      batch.swap(stream_state->pending_messages);
    }

    size_t completed_count = 0;
    size_t completed_bytes = 0;
    absl::Status callback_status;
    const bool batching_writes = batch.size() > 1;
    if (batching_writes) {
      stream_state->stream->BeginSendBatch();
    }
    while (!batch.empty()) {
      data::WireMessage message = std::move(batch.front().first);
      const size_t size = batch.front().second;
      batch.pop_front();

      if (state_->uses_default_dispatcher) {
        callback_status =
            DispatchWireMessageImpl(std::move(message), stream_state->stream);
        if (thread::Cancelled()) {
          callback_status =
              absl::CancelledError("Session message callback was cancelled");
        }
      } else {
        a11::Task callback_task = state_->on_message(
            std::optional<data::WireMessage>(std::move(message)),
            stream_state->stream, self);
        callback_status = callback_task.Await().status();
        if (thread::Cancelled()) {
          (void)callback_task.Cancel();
          callback_status =
              absl::CancelledError("Session message callback was cancelled");
        }
      }
      ++completed_count;
      completed_bytes += size;
      if (!callback_status.ok()) {
        break;
      }
      // Periodically flush coalesced writes and release backpressure credits
      // during very large bursts so tail latency remains bounded.
      if (completed_count >= 32) {
        if (batching_writes) {
          stream_state->stream->EndSendBatch();
          stream_state->stream->BeginSendBatch();
        }
        bool notify = false;
        {
          thread::MutexLock lock(&state_->mu);
          state_->buffered_messages -= completed_count;
          state_->buffered_bytes -= completed_bytes;
          stream_state->outstanding_messages -= completed_count;
          stream_state->outstanding_bytes -= completed_bytes;
          notify = state_->changed_waiters > 0;
        }
        completed_count = 0;
        completed_bytes = 0;
        if (notify) {
          NotifyStateChanged();
        }
      }
    }
    if (batching_writes) {
      stream_state->stream->EndSendBatch();
    }

    bool session_aborted = false;
    bool notify = false;
    {
      thread::MutexLock lock(&state_->mu);
      session_aborted = state_->phase == Phase::kAborted;
      state_->buffered_messages -= completed_count;
      state_->buffered_bytes -= completed_bytes;
      stream_state->outstanding_messages -= completed_count;
      stream_state->outstanding_bytes -= completed_bytes;
      if (!callback_status.ok()) {
        stream_state->accepting_messages = false;
        for (const auto& [unused_message, pending_size] : batch) {
          (void)unused_message;
          --state_->buffered_messages;
          state_->buffered_bytes -= pending_size;
          --stream_state->outstanding_messages;
          stream_state->outstanding_bytes -= pending_size;
        }
        batch.clear();
        for (const auto& [unused_message, pending_size] :
             stream_state->pending_messages) {
          (void)unused_message;
          --state_->buffered_messages;
          state_->buffered_bytes -= pending_size;
          --stream_state->outstanding_messages;
          stream_state->outstanding_bytes -= pending_size;
        }
        stream_state->pending_messages.clear();
        stream_state->message_pump_running = false;
        stream_state->message_pump_cancel = {};
      }
      notify = state_->changed_waiters > 0 ||
               stream_state->remote_half_closed || stream_state->done_started ||
               state_->phase != Phase::kOpen || !callback_status.ok();
    }
    if (notify) {
      NotifyStateChanged();
    }
    if (!callback_status.ok() && !session_aborted) {
      LOG(WARNING) << "Session " << state_->id << " aborting stream "
                   << stream_state->id
                   << " after message callback failure: " << callback_status;
      (void)stream_state->stream->Abort(callback_status);
      return;
    }
    if (!callback_status.ok()) {
      return;
    }
  }
}

a11::Task Session::HandleStreamDone(
    const std::shared_ptr<StreamState>& stream_state) {
  std::shared_ptr<Session> self = shared_from_this();
  return a11::SubmitTask([self = std::move(self),
                          stream_state]() -> absl::Status {
    {
      thread::MutexLock lock(&self->state_->mu);
      if (stream_state->done || stream_state->done_started) {
        return absl::OkStatus();
      }
      stream_state->done_started = true;
    }
    const absl::Status stream_status = stream_state->stream->GetStatus();
    bool remote_session_abort = IsSessionStreamAbortStatus(stream_status);
    std::vector<std::shared_ptr<actions::Action>> actions_to_cancel;
    std::vector<std::shared_ptr<StreamState>> streams_to_wake;
    {
      thread::MutexLock lock(&self->state_->mu);
      if (remote_session_abort && self->state_->phase != Phase::kAborted) {
        self->state_->remote_closed = true;
        self->state_->phase = Phase::kAborted;
        self->state_->accepting_actions.store(false, std::memory_order_release);
        self->state_->retired_action_statuses.clear();
        self->state_->status = stream_status;
        for (auto& shard : self->state_->action_shards) {
          thread::internal::SpinLockGuard actions_lock(&shard.mu);
          for (const auto& [unused, action] : shard.actions) {
            (void)unused;
            actions_to_cancel.push_back(action);
          }
        }
        for (const auto& [unused, state] : self->state_->stream_states) {
          (void)unused;
          state->accepting_messages = false;
          streams_to_wake.push_back(state);
        }
      }
      if (!stream_status.ok()) {
        stream_state->accepting_messages = false;
      }
      streams_to_wake.push_back(stream_state);
    }
    for (const auto& s : streams_to_wake) {
      s->pump_cv.SignalAll();
    }
    for (const auto& action : actions_to_cancel) {
      (void)action->Cancel();
      action->SetCompletionStatus(stream_status);
    }
    self->NotifyStateChanged();

    {
      thread::MutexLock lock(&self->state_->mu);
      ++self->state_->changed_waiters;
      (void)self->state_->changed.WaitUntil(&self->state_->mu, [&]() {
        self->state_->mu.AssertHeld();
        return stream_state->outstanding_messages == 0;
      });
      --self->state_->changed_waiters;
    }
    OnSessionStreamDone callback;
    {
      thread::MutexLock lock(&self->state_->mu);
      callback = self->state_->on_done;
    }
    absl::Status callback_status;
    callback_status = callback(stream_state->stream, self).Await().status();
    self->RemoveStream(stream_state);
    return callback_status;
  });
}

void Session::RemoveStream(const std::shared_ptr<StreamState>& stream_state) {
  {
    thread::MutexLock lock(&state_->mu);
    if (stream_state->done) {
      return;
    }
    stream_state->done = true;
    stream_state->accepting_messages = false;
    state_->stream_states.erase(stream_state->stream.get());
    state_->stream_order.erase(
        std::remove(state_->stream_order.begin(), state_->stream_order.end(),
                    stream_state->stream.get()),
        state_->stream_order.end());
    const auto found = state_->streams.find(stream_state->id);
    if (found != state_->streams.end() && found->second == stream_state) {
      state_->streams.erase(found);
    }
    if (state_->stream_states.empty() && state_->phase == Phase::kOpen &&
        !state_->remote_closed) {
      state_->no_stream_since = absl::Now();
    }
  }
  stream_state->pump_cv.SignalAll();
  NotifyStateChanged();
  FinishIfPossible();
}

void Session::FinishIfPossible() {
  std::optional<a11::Promise<a11::Unit>> promise;
  obs::Span span;
  absl::Status status;
  {
    thread::MutexLock lock(&state_->mu);
    const bool actions_empty =
        state_->active_action_count.load(std::memory_order_acquire) == 0;
    if ((state_->phase == Phase::kOpen && !state_->remote_closed) ||
        !state_->stream_states.empty() || !actions_empty || state_->destroyed) {
      return;
    }
    state_->destroyed = true;
    promise.emplace(std::move(state_->done_promise));
    span = std::move(state_->span);
    status = state_->status;
  }
  if (span.IsRecording()) {
    span.SetStatus(status);
    span.End();
  }
  (void)promise->SetValue(a11::Unit{});
  NotifyStateChanged();
}

absl::Status Session::HalfClose() {
  data::ByteMap trailers;
  std::vector<std::shared_ptr<StreamState>> streams;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->phase != Phase::kOpen) {
      return absl::OkStatus();
    }
    if (state_->deadline <= absl::Now()) {
      // Abort below without holding the state lock.
    } else {
      absl::StatusOr<std::string> packed = data::PackStatus(absl::OkStatus());
      if (!packed.ok()) {
        return packed.status();
      }
      trailers = state_->headers;
      trailers.insert_or_assign(std::string(kSessionStatusHeader),
                                std::move(*packed));
      state_->phase = Phase::kClosing;
      state_->accepting_actions.store(false, std::memory_order_release);
      state_->status = absl::OkStatus();
      for (const auto& [unused, stream] : state_->stream_states) {
        (void)unused;
        if (!stream->done && !stream->done_started) {
          streams.push_back(stream);
        }
      }
    }
  }
  if (trailers.empty() && deadline() <= absl::Now()) {
    return Abort(
        absl::DeadlineExceededError("The Session deadline has been exceeded"));
  }
  NotifyStateChanged();
  absl::Status first;
  for (const auto& stream : streams) {
    KeepFirstError(stream->stream->HalfClose(trailers), &first);
  }
  FinishIfPossible();
  return first;
}

absl::Status Session::Abort(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError(
        "An aborted Session needs a non-OK status");
  }
  std::vector<std::shared_ptr<StreamState>> streams;
  std::vector<std::shared_ptr<StreamState>> all_streams;
  std::vector<std::shared_ptr<actions::Action>> actions;
  std::vector<std::function<void()>> callback_cancellations;
  data::WireMessage terminal;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->phase == Phase::kAborted || state_->destroyed) {
      return absl::OkStatus();
    }
    if (state_->deadline <= absl::Now()) {
      status =
          absl::DeadlineExceededError("The Session deadline has been exceeded");
    }
    absl::StatusOr<std::string> session_status = data::PackStatus(status);
    if (!session_status.ok()) {
      return session_status.status();
    }
    absl::StatusOr<std::string> stream_status =
        data::PackStatus(SessionStreamAbortStatus());
    if (!stream_status.ok()) {
      return stream_status.status();
    }
    terminal.headers = state_->headers;
    terminal.headers.insert_or_assign(std::string(kSessionStatusHeader),
                                      std::move(*session_status));
    terminal.headers.insert_or_assign(std::string(net::kAbortStatusHeader),
                                      std::move(*stream_status));
    state_->phase = Phase::kAborted;
    state_->accepting_actions.store(false, std::memory_order_release);
    state_->retired_action_statuses.clear();
    state_->status = status;
    for (const auto& [unused, stream] : state_->stream_states) {
      (void)unused;
      stream->accepting_messages = false;
      all_streams.push_back(stream);
      if (stream->message_pump_cancel) {
        callback_cancellations.push_back(stream->message_pump_cancel);
      }
      if (!stream->done && !stream->done_started) {
        streams.push_back(stream);
      }
    }
    for (auto& shard : state_->action_shards) {
      thread::internal::SpinLockGuard actions_lock(&shard.mu);
      for (const auto& [unused, action] : shard.actions) {
        (void)unused;
        actions.push_back(action);
      }
    }
  }
  for (const auto& stream : all_streams) {
    stream->pump_cv.SignalAll();
  }
  NotifyStateChanged();
  for (auto& cancel : callback_cancellations) {
    cancel();
  }
  for (const auto& action : actions) {
    (void)action->Cancel();
    // A terminal Session cannot receive a late completion for a canceled Call.
    action->SetCompletionStatus(status);
  }
  absl::Status first;
  for (const auto& stream : streams) {
    absl::Status sent = stream->stream->Send(terminal);
    if (!sent.ok()) {
      KeepFirstError(sent, &first);
      (void)stream->stream->Abort(SessionStreamAbortStatus());
    }
  }
  FinishIfPossible();
  return first;
}

absl::Status Session::Send(data::WireMessage message,
                           std::string_view stream_id) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  std::shared_ptr<net::WireStream> stream;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->phase != Phase::kOpen) {
      return absl::FailedPreconditionError(
          "Messages cannot be sent after the Session ends");
    }
    if (!stream_id.empty()) {
      const auto found = state_->streams.find(stream_id);
      if (found == state_->streams.end()) {
        return absl::NotFoundError("Session stream was not found");
      }
      stream = found->second->stream;
    } else {
      absl::InlinedVector<StreamState*, 4> available;
      for (net::WireStream* candidate : state_->stream_order) {
        const auto found = state_->stream_states.find(candidate);
        if (found != state_->stream_states.end() && !found->second->done &&
            !found->second->done_started) {
          available.push_back(found->second.get());
        }
      }
      if (available.empty()) {
        return absl::NotFoundError("Session has no attached streams");
      }
      const size_t index = state_->round_robin_index % available.size();
      state_->round_robin_index = (index + 1) % available.size();
      stream = available[index]->stream;
    }
  }
  return stream->Send(std::move(message));
}

absl::Time Session::deadline() const {
  thread::MutexLock lock(&state_->mu);
  return state_->deadline;
}

absl::Status Session::SetDeadline(absl::Time deadline) {
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    state_->deadline = deadline;
    expired = state_->phase == Phase::kOpen && deadline <= absl::Now();
  }
  NotifyStateChanged();
  return expired ? Abort(absl::DeadlineExceededError(
                       "The Session deadline has been exceeded"))
                 : absl::OkStatus();
}

struct SessionWithRecv::ReceiveState {
  thread::Mutex mu;
  thread::CondVar changed;
  std::deque<std::optional<ReceivedSessionMessage>> queue ABSL_GUARDED_BY(mu);
  std::optional<absl::Status> error ABSL_GUARDED_BY(mu);
  absl::flat_hash_set<net::WireStream*> ended_streams ABSL_GUARDED_BY(mu);
  bool session_half_closed ABSL_GUARDED_BY(mu) = false;
  bool eof_started ABSL_GUARDED_BY(mu) = false;
  bool eof_delivered ABSL_GUARDED_BY(mu) = false;
};

SessionWithRecv::SessionWithRecv(
    std::string session_id, data::ByteMap headers, SessionOptions options,
    std::shared_ptr<nodes::NodeMap> node_map,
    std::shared_ptr<actions::ActionRegistry> action_registry)
    : recv_init_params_(RecvInitParams{
          .session_id = std::move(session_id),
          .headers = std::move(headers),
          .options = options,
          .node_map = std::move(node_map),
          .action_registry = std::move(action_registry),
      }) {}

absl::StatusOr<std::shared_ptr<SessionWithRecv>> SessionWithRecv::CreateShared(
    std::string session_id, data::ByteMap headers, SessionOptions options,
    std::shared_ptr<nodes::NodeMap> node_map,
    std::shared_ptr<actions::ActionRegistry> action_registry) {
  return a11::Factory<SessionWithRecv>::CreateShared(
      std::move(session_id), std::move(headers), options, std::move(node_map),
      std::move(action_registry));
}

absl::Status SessionWithRecv::Initialize() {
  if (weak_from_this().expired()) {
    return absl::FailedPreconditionError(
        "SessionWithRecv must be created via CreateShared");
  }
  RecvInitParams params;
  if (recv_init_params_.has_value()) {
    params = std::move(*recv_init_params_);
    recv_init_params_.reset();
  }
  receive_state_ = std::make_shared<ReceiveState>();
  std::weak_ptr<SessionWithRecv> weak =
      std::static_pointer_cast<SessionWithRecv>(shared_from_this());
  OnSessionStreamMessage on_message =
      [weak](std::optional<data::WireMessage> message,
             std::shared_ptr<net::WireStream> stream,
             const std::shared_ptr<Session>&) {
        std::shared_ptr<SessionWithRecv> self = weak.lock();
        return self != nullptr
                   ? self->OnMessage(std::move(message), std::move(stream))
                   : a11::ReadyTask();
      };
  OnSessionStreamDone on_done = [weak](std::shared_ptr<net::WireStream> stream,
                                       const std::shared_ptr<Session>&) {
    std::shared_ptr<SessionWithRecv> self = weak.lock();
    return self != nullptr ? self->OnDone(std::move(stream)) : a11::ReadyTask();
  };
  return InitializeSession(std::move(params.session_id), std::move(on_message),
                           std::move(on_done), std::move(params.headers),
                           params.options, std::move(params.node_map),
                           std::move(params.action_registry));
}

a11::Task SessionWithRecv::OnMessage(std::optional<data::WireMessage> message,
                                     std::shared_ptr<net::WireStream> stream) {
  std::shared_ptr<SessionWithRecv> self =
      std::static_pointer_cast<SessionWithRecv>(shared_from_this());
  return a11::SubmitTask([self = std::move(self), message = std::move(message),
                          stream =
                              std::move(stream)]() mutable -> absl::Status {
    bool carries_session_close = false;
    std::vector<std::pair<std::string, std::shared_ptr<net::WireStream>>>
        attached;
    if (!message.has_value()) {
      const std::optional<data::ByteMap> trailers = stream->GetTrailers();
      carries_session_close =
          trailers.has_value() &&
          trailers->find(kSessionStatusHeader) != trailers->end();
      ABSL_ASSIGN_OR_RETURN(attached, self->Streams());
    }
    bool notify = false;
    {
      thread::MutexLock lock(&self->receive_state_->mu);
      while (true) {
        if (self->receive_state_->error.has_value()) {
          return absl::OkStatus();
        }
        if (!message.has_value()) {
          self->receive_state_->ended_streams.insert(stream.get());
          if (carries_session_close) {
            self->receive_state_->session_half_closed = true;
          }
          if (!self->receive_state_->session_half_closed ||
              self->receive_state_->eof_started) {
            return absl::OkStatus();
          }
          bool all_ended = true;
          for (const auto& entry : attached) {
            if (self->receive_state_->ended_streams.find(entry.second.get()) ==
                self->receive_state_->ended_streams.end()) {
              all_ended = false;
              break;
            }
          }
          if (!all_ended) {
            return absl::OkStatus();
          }
        }
        if (self->receive_state_->queue.empty()) {
          if (message.has_value()) {
            self->receive_state_->queue.emplace_back(ReceivedSessionMessage{
                .message = std::move(*message),
                .stream_id = stream->GetId(),
            });
          } else {
            self->receive_state_->queue.emplace_back(std::nullopt);
            self->receive_state_->eof_started = true;
          }
          notify = true;
          break;
        }
        if (self->receive_state_->changed.WaitCancelable(
                &self->receive_state_->mu) == thread::WaitResult::kCancelled) {
          return absl::CancelledError("Session receive callback cancelled");
        }
      }
    }
    if (notify) {
      self->receive_state_->changed.SignalAll();
    }
    return absl::OkStatus();
  });
}

a11::Task SessionWithRecv::OnDone(std::shared_ptr<net::WireStream> stream) {
  const absl::Status status = GetStatus();
  if (!status.ok()) {
    SignalReceiveError(status);
    return a11::ReadyTask();
  }
  {
    thread::MutexLock lock(&receive_state_->mu);
    receive_state_->ended_streams.insert(stream.get());
  }
  return OnMessage(std::nullopt, std::move(stream));
}

a11::Future<std::optional<ReceivedSessionMessage>>
SessionWithRecv::ReceiveWithStreamId(absl::Time deadline) {
  std::shared_ptr<SessionWithRecv> self =
      std::static_pointer_cast<SessionWithRecv>(shared_from_this());
  return a11::Submit<std::optional<ReceivedSessionMessage>>(
      [self = std::move(self),
       deadline]() -> absl::StatusOr<std::optional<ReceivedSessionMessage>> {
        std::optional<ReceivedSessionMessage> result;
        {
          thread::MutexLock lock(&self->receive_state_->mu);
          while (true) {
            if (thread::Cancelled()) {
              return absl::CancelledError("Session receive was cancelled");
            }
            if (self->receive_state_->error.has_value()) {
              return *self->receive_state_->error;
            }
            if (self->receive_state_->eof_delivered) {
              return absl::FailedPreconditionError(
                  "Remote Session half-close was already received");
            }
            if (!self->receive_state_->queue.empty()) {
              result = std::move(self->receive_state_->queue.front());
              self->receive_state_->queue.pop_front();
              if (!result.has_value()) {
                self->receive_state_->eof_delivered = true;
              }
              break;
            }
            const thread::WaitResult waited =
                self->receive_state_->changed.WaitCancelable(
                    &self->receive_state_->mu, deadline);
            if (waited == thread::WaitResult::kCancelled) {
              return absl::CancelledError("Session receive was cancelled");
            }
            if (waited == thread::WaitResult::kTimedOut) {
              return absl::DeadlineExceededError(
                  "The Session receive deadline has been exceeded");
            }
          }
        }
        self->receive_state_->changed.SignalAll();
        return result;
      });
}

a11::Future<std::optional<data::WireMessage>> SessionWithRecv::Receive(
    absl::Time deadline) {
  return a11::Then(
      ReceiveWithStreamId(deadline),
      [](const absl::StatusOr<std::optional<ReceivedSessionMessage>>& received)
          -> absl::StatusOr<std::optional<data::WireMessage>> {
        if (!received.ok()) {
          return received.status();
        }
        if (!received->has_value()) {
          return std::nullopt;
        }
        return std::optional<data::WireMessage>(received->value().message);
      });
}

void SessionWithRecv::SignalReceiveError(absl::Status status) {
  if (status.ok()) {
    return;
  }
  {
    thread::MutexLock lock(&receive_state_->mu);
    if (receive_state_->error.has_value()) {
      return;
    }
    receive_state_->error = std::move(status);
    receive_state_->queue.clear();
  }
  receive_state_->changed.SignalAll();
}

absl::Status SessionWithRecv::Abort(absl::Status status) {
  absl::Status result = Session::Abort(std::move(status));
  const absl::Status recorded = GetStatus();
  if (!recorded.ok()) {
    SignalReceiveError(recorded);
  }
  return result;
}

}  // namespace a11::service
