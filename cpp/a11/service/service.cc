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

#include "a11/service/service.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/actions/describe.h"
#include "a11/actions/registry.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/wait_group.h"
#include "a11/service/session.h"
#include "thread/boost_primitives.h"

namespace a11::service {

struct Service::State {
  struct ActiveSession {
    std::shared_ptr<Session> session;
    a11::WaitGroup::Guard sessions_guard;
    a11::WaitGroup::Guard done_guard;
  };

  State() : accepting_guard(done_wg.Enter()) {}

  mutable thread::Mutex mu;
  // Declared before the guards and session map so any remaining guards release
  // before the WaitGroups are destroyed.
  a11::WaitGroup sessions_wg;
  a11::WaitGroup done_wg;

  bool accepting ABSL_GUARDED_BY(mu) = true;
  a11::WaitGroup::Guard accepting_guard ABSL_GUARDED_BY(mu);
  std::shared_ptr<actions::ActionRegistry> registry ABSL_GUARDED_BY(mu);
  OnServiceConnection on_connection ABSL_GUARDED_BY(mu);
  ServiceOptions options;  // immutable after Create

  absl::flat_hash_map<std::string, ActiveSession> sessions ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string, std::string> stream_to_session
      ABSL_GUARDED_BY(mu);

  void Unregister(std::string_view session_id) {
    std::shared_ptr<Session> removed;
    a11::WaitGroup::Guard sessions_guard;
    a11::WaitGroup::Guard done_guard;
    {
      thread::MutexLock lock(&mu);
      if (const auto it = sessions.find(session_id); it != sessions.end()) {
        removed = std::move(it->second.session);
        sessions_guard = std::move(it->second.sessions_guard);
        done_guard = std::move(it->second.done_guard);
        sessions.erase(it);
      }
      for (auto it = stream_to_session.begin();
           it != stream_to_session.end();) {
        if (it->second == session_id) {
          stream_to_session.erase(it++);
        } else {
          ++it;
        }
      }
    }
    sessions_guard.Release();
    done_guard.Release();
  }
};

namespace {

/**
 * Builds and registers a session for @p stream, runs the connection hook, and
 * attaches. Shared by Serve and StartStreamHandler, which differ only in what
 * they hand back.
 */
absl::StatusOr<std::shared_ptr<Session>> Admit(
    const std::shared_ptr<Service::State>& state,
    const std::shared_ptr<net::WireStream>& stream, StreamMode mode) {
  if (stream == nullptr) {
    return absl::InvalidArgumentError("Service cannot serve a null stream");
  }

  std::shared_ptr<actions::ActionRegistry> registry;
  OnServiceConnection on_connection;
  {
    thread::MutexLock lock(&state->mu);
    if (!state->accepting) {
      return absl::FailedPreconditionError(
          "The service is no longer accepting connections");
    }
    registry = state->registry;
    on_connection = state->on_connection;
  }
  if (state->options.copy_registry_per_connection && registry != nullptr) {
    registry = registry->Copy();
  }

  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<Session> session,
      Session::CreateShared(
          /*session_id=*/{}, state->options.on_stream_message,
          state->options.on_stream_done, state->options.session_headers,
          state->options.session_options, /*node_map=*/nullptr, registry));

  const std::string session_id = session->GetId();
  {
    thread::MutexLock lock(&state->mu);
    // Re-checked under the lock: StopAccepting may have run while the session
    // was being built, and admitting after it would make a drain never finish.
    if (!state->accepting) {
      return absl::FailedPreconditionError(
          "The service is no longer accepting connections");
    }
    state->sessions.emplace(session_id,
                            Service::State::ActiveSession{
                                .session = session,
                                .sessions_guard = state->sessions_wg.Enter(),
                                .done_guard = state->done_wg.Enter(),
                            });
    state->stream_to_session.emplace(stream->GetId(), session_id);
  }

  // The hook runs before AddStream, so it can still swap the registry or bind a
  // bridge without racing the first inbound message.
  if (on_connection) {
    a11::Task prepared = on_connection(session, stream);
    absl::Status status = prepared.valid()
                              ? prepared.Await().status()
                              : absl::FailedPreconditionError(
                                    "The connection hook returned an invalid "
                                    "Task");
    if (!status.ok()) {
      state->Unregister(session_id);
      (void)stream->Abort(status);
      return status;
    }
  }

  absl::StatusOr<a11::Task> attached = session->AddStream(stream, mode);
  if (!attached.ok()) {
    state->Unregister(session_id);
    return attached.status();
  }
  if (absl::Status status = attached->Await().status(); !status.ok()) {
    state->Unregister(session_id);
    return status;
  }
  return session;
}

}  // namespace

absl::Status ServiceOptions::Validate() const {
  if (drain_timeout < absl::ZeroDuration()) {
    return absl::InvalidArgumentError(
        "ServiceOptions.drain_timeout must not be negative");
  }
  return session_options.Validate();
}

Service::Service(std::shared_ptr<actions::ActionRegistry> action_registry,
                 OnServiceConnection on_connection, ServiceOptions options)
    : init_params_(InitParams{
          .action_registry = std::move(action_registry),
          .on_connection = std::move(on_connection),
          .options = std::move(options),
      }) {}

absl::Status Service::Initialize() {
  InitParams params;
  if (init_params_.has_value()) {
    params = std::move(*init_params_);
    init_params_.reset();
  }
  ABSL_RETURN_IF_ERROR(params.options.Validate());
  auto state = std::make_shared<State>();
  {
    // Nothing else can see `state` yet, but the guarded members are declared
    // guarded unconditionally and the analyser is right to insist.
    thread::MutexLock lock(&state->mu);
    state->registry = params.action_registry != nullptr
                          ? std::move(params.action_registry)
                          : std::make_shared<actions::ActionRegistry>();
    state->on_connection = std::move(params.on_connection);
  }
  state->options = std::move(params.options);
  state_ = std::move(state);
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<Service>> Service::CreateShared(
    std::shared_ptr<actions::ActionRegistry> action_registry,
    OnServiceConnection on_connection, ServiceOptions options) {
  return a11::Factory<Service>::CreateShared(
      std::move(action_registry), std::move(on_connection), std::move(options));
}

Service::~Service() {
  if (state_ == nullptr) {
    return;
  }
  // Start serving without blocking the caller.
  (void)StopAccepting();
  (void)Abort(absl::CancelledError("The service was destroyed"));
}

std::shared_ptr<actions::ActionRegistry> Service::GetActionRegistry() const {
  thread::MutexLock lock(&state_->mu);
  return state_->registry;
}

absl::Status Service::SetActionRegistry(
    const std::shared_ptr<actions::ActionRegistry>& action_registry) {
  if (action_registry == nullptr) {
    return absl::InvalidArgumentError("The action registry must not be null");
  }
  std::vector<std::shared_ptr<Session>> live;
  {
    thread::MutexLock lock(&state_->mu);
    state_->registry = action_registry;
    if (!state_->options.copy_registry_per_connection) {
      live.reserve(state_->sessions.size());
      for (const auto& [id, entry] : state_->sessions) {
        live.push_back(entry.session);
      }
    }
  }
  // Outside the lock: a session's own mutex is not ours to take under ours.
  for (const std::shared_ptr<Session>& session : live) {
    ABSL_RETURN_IF_ERROR(session->SetActionRegistry(action_registry));
  }
  return absl::OkStatus();
}

absl::Status Service::SetOnConnection(OnServiceConnection on_connection) {
  thread::MutexLock lock(&state_->mu);
  state_->on_connection = std::move(on_connection);
  return absl::OkStatus();
}

absl::StatusOr<std::string> Service::Describe(std::string_view name,
                                              std::string_view query) const {
  std::shared_ptr<actions::ActionRegistry> registry = GetActionRegistry();
  if (registry == nullptr) {
    return absl::FailedPreconditionError(
        "This service has no action registry to describe");
  }
  ABSL_ASSIGN_OR_RETURN(const actions::SchemaQuery request,
                        actions::ParseSchemaQueryString(query));
  if (name.empty()) {
    return actions::RegistryToJsonText(*registry, request);
  }
  // A named action is looked up rather than filtered, so an unknown one is a
  // NotFound -- and so a 404 -- rather than an empty list that reads as "this
  // service serves nothing".
  ABSL_ASSIGN_OR_RETURN(const actions::ActionSchema schema,
                        registry->GetSchema(name));
  const bool runnable = registry->GetHandler(name).ok();
  // The item route describes every port, including the ones a caller cannot
  // write: somebody asking about one action by name is inspecting it.
  return actions::SchemaToJsonText(schema, runnable, actions::PortView::kAll);
}

net::DescribeActionsHandler Service::DescribeHandler() {
  std::weak_ptr<Service> weak = shared_from_this();
  return [weak](std::string_view name,
                std::string_view query) -> absl::StatusOr<std::string> {
    std::shared_ptr<Service> service = weak.lock();
    if (service == nullptr) {
      return absl::UnavailableError("This service is no longer running");
    }
    return service->Describe(name, query);
  };
}

a11::Task Service::Serve(std::shared_ptr<net::WireStream> stream,
                         StreamMode mode) {
  std::shared_ptr<State> state = state_;
  return a11::SubmitTask([state = std::move(state), stream = std::move(stream),
                          mode]() -> absl::Status {
    ABSL_ASSIGN_OR_RETURN(std::shared_ptr<Session> session,
                          Admit(state, stream, mode));
    const std::string session_id = session->GetId();
    const absl::Status status = session->Done().Await().status();
    state->Unregister(session_id);
    if (!status.ok()) {
      LOG(INFO) << "session " << session_id << " finished: " << status;
    }
    return status;
  });
}

absl::StatusOr<std::shared_ptr<Session>> Service::StartStreamHandler(
    const std::shared_ptr<net::WireStream>& stream, StreamMode mode) {
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<Session> session,
                        Admit(state_, stream, mode));
  // The service owns completion from here; the caller just wanted the handle.
  std::shared_ptr<State> state = state_;
  const std::string session_id = session->GetId();
  session->Done().OnReady([state = std::move(state), session,
                           session_id](const absl::StatusOr<a11::Unit>&) {
    state->Unregister(session_id);
  });
  return session;
}

absl::Status Service::AddStreamToSession(
    std::string_view session_id, const std::shared_ptr<net::WireStream>& stream,
    StreamMode mode) {
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<Session> session,
                        GetSession(session_id));
  ABSL_ASSIGN_OR_RETURN(a11::Task attached, session->AddStream(stream, mode));
  {
    thread::MutexLock lock(&state_->mu);
    state_->stream_to_session.emplace(stream->GetId(), std::string(session_id));
  }
  return attached.Await().status();
}

std::vector<std::string> Service::SessionIds() const {
  thread::MutexLock lock(&state_->mu);
  std::vector<std::string> ids;
  ids.reserve(state_->sessions.size());
  for (const auto& [id, entry] : state_->sessions) {
    (void)entry;
    ids.push_back(id);
  }
  return ids;
}

absl::StatusOr<std::shared_ptr<Session>> Service::GetSession(
    std::string_view session_id) const {
  thread::MutexLock lock(&state_->mu);
  const auto it = state_->sessions.find(session_id);
  if (it == state_->sessions.end()) {
    return absl::NotFoundError(
        absl::StrCat("No session ", session_id, " on this service"));
  }
  return it->second.session;
}

absl::StatusOr<std::shared_ptr<Session>> Service::GetSessionForStream(
    std::string_view stream_id) const {
  thread::MutexLock lock(&state_->mu);
  const auto mapped = state_->stream_to_session.find(stream_id);
  if (mapped == state_->stream_to_session.end()) {
    return absl::NotFoundError(
        absl::StrCat("No session for stream ", stream_id));
  }
  const auto it = state_->sessions.find(mapped->second);
  if (it == state_->sessions.end()) {
    return absl::NotFoundError(
        absl::StrCat("No session for stream ", stream_id));
  }
  return it->second.session;
}

size_t Service::SessionCount() const {
  thread::MutexLock lock(&state_->mu);
  return state_->sessions.size();
}

bool Service::accepting() const {
  thread::MutexLock lock(&state_->mu);
  return state_->accepting;
}

absl::Status Service::StopAccepting() {
  a11::WaitGroup::Guard accepting_guard;
  {
    thread::MutexLock lock(&state_->mu);
    state_->accepting = false;
    accepting_guard = std::move(state_->accepting_guard);
  }
  accepting_guard.Release();
  return absl::OkStatus();
}

a11::Task Service::Drain(absl::Duration timeout) {
  std::shared_ptr<State> state = state_;
  a11::Task drained = state->sessions_wg.WaitAsync();
  if (drained.IsReady() || timeout == absl::InfiniteDuration()) {
    return drained;
  }
  return a11::Then(
      a11::WithTimeout(std::move(drained), timeout,
                       /*cancel_on_timeout=*/false),
      [state = std::move(state)](const absl::StatusOr<a11::Unit>& result)
          -> absl::StatusOr<a11::Unit> {
        if (!result.ok() && absl::IsDeadlineExceeded(result.status())) {
          const size_t remaining = state->sessions_wg.Count();
          if (remaining == 0) {
            return a11::Unit{};
          }
          return absl::DeadlineExceededError(
              absl::StrCat("The service still has ", remaining,
                           " session(s) after draining"));
        }
        return result;
      });
}

absl::Status Service::Abort(const absl::Status& status) {
  std::vector<std::shared_ptr<Session>> live;
  a11::WaitGroup::Guard accepting_guard;
  {
    thread::MutexLock lock(&state_->mu);
    state_->accepting = false;
    accepting_guard = std::move(state_->accepting_guard);
    live.reserve(state_->sessions.size());
    for (const auto& [id, entry] : state_->sessions) {
      live.push_back(entry.session);
    }
  }
  accepting_guard.Release();
  for (const std::shared_ptr<Session>& session : live) {
    (void)session->Abort(status);
  }
  return absl::OkStatus();
}

a11::Task Service::Done() const {
  return state_->done_wg.WaitAsync();
}

}  // namespace a11::service
