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

#include "a11/actions/registry.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>

#include "a11/actions/action.h"
#include "a11/actions/authorization.h"
#include "a11/actions/builtins.h"
#include "a11/actions/internal/exception_guarded_handlers.h"
#include "a11/actions/schema.h"
#include "a11/data/types.h"
#include "thread/boost_primitives.h"
#include "thread/internal/striped_rw_lock.h"

namespace a11::actions {
namespace {

bool SchemaHasAutofills(const ActionSchema& schema) {
  for (const auto& [unused, port] : schema.inputs) {
    (void)unused;
    if (!port.autofills.empty()) {
      return true;
    }
  }
  for (const auto& [unused, port] : schema.outputs) {
    (void)unused;
    if (!port.autofills.empty()) {
      return true;
    }
  }
  return false;
}

}  // namespace

struct ActionRegistry::State {
  struct HandlerEntry {
    ActionHandler raw;
    std::shared_ptr<const ActionHandler> guarded;
  };

  mutable thread::internal::StripedRwLock lock;
  absl::flat_hash_map<std::string, std::shared_ptr<const ActionSchema>> schemas;
  absl::flat_hash_map<std::string, HandlerEntry> handlers;
  std::shared_ptr<AuthorizationContextStore> authorization_contexts;
  std::atomic<bool> has_authorization_contexts{false};
};

ActionRegistry::ActionRegistry() : state_(std::make_unique<State>()) {}

ActionRegistry::~ActionRegistry() = default;

absl::Status ActionRegistry::Register(std::string action_name,
                                      ActionSchema schema,
                                      ActionHandler handler) {
  return RegisterInternal(std::move(action_name), std::move(schema),
                          std::move(handler), /*already_guarded=*/false);
}

absl::Status ActionRegistry::RegisterInternal(std::string action_name,
                                              ActionSchema schema,
                                              ActionHandler handler,
                                              bool already_guarded) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_name));
  if (action_name == kCancelActionName) {
    return absl::InvalidArgumentError("The cancel action name is reserved");
  }
  if (IsBuiltinAction(action_name)) {
    // Refused rather than shadowed. These are what a peer is asked with, and an
    // application that could replace one could make itself undiscoverable --
    // which is the situation this whole mechanism exists to end.
    return absl::InvalidArgumentError(absl::StrCat(
        "'", action_name, "' is a builtin action and cannot be re-registered"));
  }
  ABSL_RETURN_IF_ERROR(schema.Validate());
  if (schema.name != action_name) {
    return absl::InvalidArgumentError(
        "Registry action name does not match schema name");
  }
  std::shared_ptr<const ActionSchema> shared_schema =
      std::make_shared<const ActionSchema>(std::move(schema));
  std::optional<State::HandlerEntry> entry;
  if (handler) {
    ActionHandler raw = handler;
    auto guarded = std::make_shared<const ActionHandler>(
        already_guarded ? std::move(handler)
                        : internal::GuardHandler(std::move(handler)));
    entry.emplace(State::HandlerEntry{std::move(raw), std::move(guarded)});
  }
  thread::internal::StripedWriteLockGuard lock(&state_->lock);
  state_->schemas.insert_or_assign(action_name, std::move(shared_schema));
  if (entry.has_value()) {
    state_->handlers.insert_or_assign(std::move(action_name),
                                      std::move(*entry));
  } else {
    state_->handlers.erase(action_name);
  }
  return absl::OkStatus();
}

absl::Status ActionRegistry::RegisterSync(std::string action_name,
                                          ActionSchema schema,
                                          SyncActionHandler handler) {
  if (!handler) {
    return absl::InvalidArgumentError("handler must be callable");
  }
  return RegisterInternal(std::move(action_name), std::move(schema),
                          MakeAsyncActionHandler(std::move(handler)),
                          /*already_guarded=*/true);
}

absl::Status ActionRegistry::Unregister(std::string_view action_name) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_name));
  if (IsBuiltinAction(action_name)) {
    // InvalidArgument, not NotFound: "you cannot" and "it is not there" are
    // different answers, and this one is the first.
    return absl::InvalidArgumentError(absl::StrCat(
        "'", action_name, "' is a builtin action and cannot be unregistered"));
  }
  thread::internal::StripedWriteLockGuard lock(&state_->lock);
  const auto schema = state_->schemas.find(action_name);
  if (schema == state_->schemas.end()) {
    return absl::NotFoundError(
        absl::StrCat("Action '", action_name, "' is not registered"));
  }
  state_->schemas.erase(schema);
  if (const auto handler = state_->handlers.find(action_name);
      handler != state_->handlers.end()) {
    state_->handlers.erase(handler);
  }
  return absl::OkStatus();
}

bool ActionRegistry::IsRegistered(std::string_view action_name) const {
  if (!data::ValidateName(action_name).ok()) {
    return false;
  }
  if (IsBuiltinAction(action_name)) {
    return true;
  }
  thread::internal::StripedReadLockGuard lock(&state_->lock);
  return state_->schemas.find(action_name) != state_->schemas.end();
}

absl::StatusOr<std::shared_ptr<const ActionSchema>>
ActionRegistry::GetSharedSchema(std::string_view action_name) const {
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_name));
  {
    thread::internal::StripedReadLockGuard lock(&state_->lock);
    const auto found = state_->schemas.find(action_name);
    if (found != state_->schemas.end()) {
      return found->second;
    }
  }
  // The builtins are not entries here; they are what every registry answers for
  // even when it holds nothing. See a11/actions/builtins.h.
  if (const BuiltinAction* absl_nullable builtin =
          GetBuiltinAction(action_name);
      builtin != nullptr) {
    return std::shared_ptr<const ActionSchema>(std::shared_ptr<void>{},
                                               &builtin->schema);
  }
  return absl::NotFoundError(
      absl::StrCat("Action '", action_name, "' is not registered"));
}

absl::StatusOr<ActionSchema> ActionRegistry::GetSchema(
    std::string_view action_name) const {
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<const ActionSchema> schema,
                        GetSharedSchema(action_name));
  return *schema;
}

absl::StatusOr<std::shared_ptr<const ActionHandler>>
ActionRegistry::GetSharedHandler(std::string_view action_name) const {
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_name));
  {
    thread::internal::StripedReadLockGuard lock(&state_->lock);
    const auto found = state_->handlers.find(action_name);
    if (found != state_->handlers.end()) {
      return found->second.guarded;
    }
    if (state_->schemas.find(action_name) != state_->schemas.end()) {
      return absl::NotFoundError(absl::StrCat(
          "Action '", action_name, "' is registered without a handler"));
    }
  }
  if (const BuiltinAction* absl_nullable builtin =
          GetBuiltinAction(action_name);
      builtin != nullptr) {
    return std::shared_ptr<const ActionHandler>(std::shared_ptr<void>{},
                                                &builtin->handler);
  }
  return absl::NotFoundError(
      absl::StrCat("Action '", action_name, "' is not registered"));
}

absl::StatusOr<ActionHandler> ActionRegistry::GetHandler(
    std::string_view action_name) const {
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_name));
  {
    thread::internal::StripedReadLockGuard lock(&state_->lock);
    const auto found = state_->handlers.find(action_name);
    if (found != state_->handlers.end()) {
      return found->second.raw;
    }
    if (state_->schemas.find(action_name) != state_->schemas.end()) {
      return absl::NotFoundError(absl::StrCat(
          "Action '", action_name, "' is registered without a handler"));
    }
  }
  if (const BuiltinAction* absl_nullable builtin =
          GetBuiltinAction(action_name);
      builtin != nullptr) {
    return builtin->handler;
  }
  return absl::NotFoundError(
      absl::StrCat("Action '", action_name, "' is not registered"));
}

absl::StatusOr<std::pair<std::shared_ptr<const ActionSchema>,
                         std::shared_ptr<const ActionHandler>>>
ActionRegistry::LookupShared(std::string_view action_name) const {
  ABSL_RETURN_IF_ERROR(data::ValidateName(action_name));
  {
    thread::internal::StripedReadLockGuard lock(&state_->lock);
    const auto found = state_->schemas.find(action_name);
    if (found != state_->schemas.end()) {
      std::shared_ptr<const ActionHandler> handler;
      const auto handler_found = state_->handlers.find(action_name);
      if (handler_found != state_->handlers.end()) {
        handler = handler_found->second.guarded;
      }
      return std::pair(found->second, std::move(handler));
    }
  }
  if (const BuiltinAction* absl_nullable builtin =
          GetBuiltinAction(action_name);
      builtin != nullptr) {
    return std::pair(std::shared_ptr<const ActionSchema>(
                         std::shared_ptr<void>{}, &builtin->schema),
                     std::shared_ptr<const ActionHandler>(
                         std::shared_ptr<void>{}, &builtin->handler));
  }
  return absl::NotFoundError(
      absl::StrCat("Action '", action_name, "' is not registered"));
}

absl::StatusOr<std::shared_ptr<Action>> ActionRegistry::MakeAction(
    std::string_view action_name, std::string action_id,
    std::shared_ptr<nodes::NodeMap> node_map,
    std::shared_ptr<net::WireStream> stream,
    std::shared_ptr<service::Session> session) {
  ABSL_ASSIGN_OR_RETURN(auto entry, LookupShared(action_name));
  return Action::CreateValidated(std::move(entry.first), std::move(action_id),
                                 std::move(entry.second), std::move(node_map),
                                 std::move(stream), std::move(session),
                                 shared_from_this());
}

absl::StatusOr<data::ActionMessage> ActionRegistry::MakeActionMessage(
    std::string_view action_name, std::string action_id) {
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<Action> action,
                        MakeAction(action_name, std::move(action_id)));
  return action->GetActionMessage();
}

std::vector<std::string> ActionRegistry::ListRegisteredActions() const {
  const std::vector<std::string>& builtins = BuiltinActionNames();
  std::vector<std::string> result = builtins;
  thread::internal::StripedReadLockGuard lock(&state_->lock);
  result.reserve(result.size() + state_->schemas.size());
  for (const auto& [name, unused] : state_->schemas) {
    (void)unused;
    // Register() refuses a builtin's name, so nothing here can collide -- but
    // the check is cheap and a duplicate in a listing is the kind of thing that
    // survives a long time before anybody notices.
    if (std::find(builtins.begin(), builtins.end(), name) != builtins.end()) {
      continue;
    }
    result.push_back(name);
  }
  return result;
}

std::shared_ptr<ActionRegistry> ActionRegistry::Copy(
    bool clear_autofills) const {
  auto result = std::make_shared<ActionRegistry>();
  thread::internal::StripedReadLockGuard lock(&state_->lock);
  thread::internal::StripedWriteLockGuard result_lock(&result->state_->lock);
  result->state_->authorization_contexts = state_->authorization_contexts;
  result->state_->has_authorization_contexts.store(
      state_->authorization_contexts != nullptr, std::memory_order_release);
  for (const auto& [name, original] : state_->schemas) {
    std::shared_ptr<const ActionSchema> schema = original;
    if (clear_autofills && SchemaHasAutofills(*original)) {
      ActionSchema cleared = *original;
      for (auto& [unused, port] : cleared.inputs) {
        (void)unused;
        port.autofills.clear();
      }
      for (auto& [unused, port] : cleared.outputs) {
        (void)unused;
        port.autofills.clear();
      }
      schema = std::make_shared<const ActionSchema>(std::move(cleared));
    }
    result->state_->schemas.emplace(name, std::move(schema));
    const auto handler = state_->handlers.find(name);
    if (handler != state_->handlers.end()) {
      result->state_->handlers.emplace(name, handler->second);
    }
  }
  return result;
}

void ActionRegistry::SetAuthorizationContexts(
    std::shared_ptr<AuthorizationContextStore> contexts) {
  thread::internal::StripedWriteLockGuard lock(&state_->lock);
  state_->authorization_contexts = std::move(contexts);
  state_->has_authorization_contexts.store(
      state_->authorization_contexts != nullptr, std::memory_order_release);
}

absl::Status ActionRegistry::ResolveAuthorization(
    const std::shared_ptr<Action>& action) const {
  if (action == nullptr) {
    return absl::InvalidArgumentError("action must not be null");
  }
  if (!state_->has_authorization_contexts.load(std::memory_order_acquire)) {
    return absl::OkStatus();
  }
  if (action->GetSharedSchema()->name == kAuthorizeAction) {
    return absl::OkStatus();
  }
  std::shared_ptr<AuthorizationContextStore> contexts;
  {
    thread::internal::StripedReadLockGuard lock(&state_->lock);
    contexts = state_->authorization_contexts;
  }
  if (contexts == nullptr) {
    return absl::OkStatus();
  }
  return contexts->Resolve(action).status();
}

}  // namespace a11::actions
