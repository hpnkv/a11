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

#include "a11/flow/internal/execution.h"

namespace a11::flow::internal {

absl::StatusOr<std::shared_ptr<const ExternalBinding>> Runner::External(
    std::string_view identity) const {
  if (environment_ != nullptr) {
    const auto found = environment_->names.find(identity);
    if (found != environment_->names.end()) {
      return found->second;
    }
  }
  return absl::NotFoundError("Interactive binding is unavailable.");
}

absl::StatusOr<Value> Scope::ExportValue(RefId ref) {
  const auto& one = graph().refs[ref];
  if (one.kind == RefKind::kBound && one.bound_by != kNone) {
    thread::MutexLock lock(&monitor().mu());
    const auto slot = runner_layout().step_captures[one.bound_by];
    if (slot != kNone) {
      const auto* value = Captured(slot);
      if (value != nullptr) {
        return *value;
      }
    }
  }
  ABSL_ASSIGN_OR_RETURN(auto item, BoundItem(ref));
  return item->Read(&bridge());
}

absl::StatusOr<NodePtr> Scope::ExportNode(RefId ref) {
  return ReadableNode(ref);
}

absl::StatusOr<ReaderPtr> Scope::ExportSource(RefId ref) {
  std::shared_ptr<a11::Promise<std::shared_ptr<Buffer>>> ready;
  bool first = false;
  {
    thread::MutexLock lock(&monitor().mu());
    const auto [found, created] = exports_.try_emplace(ref);
    first = created;
    if (created) {
      found->second = std::make_shared<a11::Promise<std::shared_ptr<Buffer>>>();
    }
    ready = found->second;
  }
  if (first) {
    auto reader = Subscribe(ref);
    if (!reader.ok()) {
      ready->SetStatus(reader.status()).IgnoreError();
      return reader.status();
    }
    auto buffer = std::make_shared<Buffer>(monitor(), *std::move(reader));
    work_->Spawn([buffer] { return buffer->Fill(); });
    ready->SetValue(std::move(buffer)).IgnoreError();
  }
  ABSL_ASSIGN_OR_RETURN(auto buffer, ready->future().Await());
  return buffer->Replay();
}

absl::StatusOr<std::shared_ptr<actions::Action>> Scope::ExportAction(
    StepId step) {
  ABSL_ASSIGN_OR_RETURN(auto* call, Call(step));
  if (auto action = call->action_now(); action != nullptr) {
    return action;
  }
  return call->Action();
}

absl::Status Scope::ExportOutcome(StepId step) {
  ABSL_RETURN_IF_ERROR(StepDone(step));
  thread::MutexLock lock(&monitor().mu());
  const auto* outcome = Outcome(step);
  return outcome == nullptr ? absl::OkStatus() : *outcome;
}

absl::StatusOr<NodePtr> Scope::ExportPort(StepId step, std::string_view name,
                                          syntax::PortDirection direction) {
  ABSL_ASSIGN_OR_RETURN(auto* call, Call(step));
  return call->Node(name, direction);
}

absl::Status Scope::AwaitSubmission() {
  for (const auto step : graph().bodies[body_].steps) {
    const auto& one = graph().steps[step];
    if (!one.external.empty() || one.deferred) {
      continue;
    }
    if (one.kind == StepKind::kCall) {
      ABSL_ASSIGN_OR_RETURN(auto action, ExportAction(step));
    } else {
      ABSL_RETURN_IF_ERROR(StepDone(step));
    }
  }
  return absl::OkStatus();
}

}  // namespace a11::flow::internal
