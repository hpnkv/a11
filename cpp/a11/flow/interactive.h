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

#ifndef A11_FLOW_INTERACTIVE_H_
#define A11_FLOW_INTERACTIVE_H_

#include "a11/factory.h"
#include "a11/flow/complete.h"
#include "a11/flow/runtime.h"

namespace a11::flow {

struct InteractiveLimits {
  size_t max_submissions = 128;
  size_t max_bindings = 512;
  size_t max_source_bytes = 8 * 1024 * 1024;
};

struct InteractiveBinding {
  std::string name;
  SymbolKind kind = SymbolKind::kValue;
};

struct InteractiveSubmission {
  uint64_t sequence = 0;
  std::vector<InteractiveBinding> bindings;
  bool expression = false;
};

struct InteractiveValue {
  std::string name;
  Value value;
};

/// A persistent lexical closure backed by the native Flow resolver and runtime.
/// Each submission executes once. Rebinding affects subsequent submissions;
/// actions and streams already started retain their original bindings.
/// Construct via Create/CreateUnique/CreateShared(owner, options, limits,
/// modules). The owner supplies the registry, Session, node map and
/// cancellation tree; retain it until this closure is closed.
class InteractiveSession final : public a11::Factory<InteractiveSession> {
  friend class a11::Factory<InteractiveSession>;

 public:
  ~InteractiveSession();
  InteractiveSession(const InteractiveSession&) = delete;
  InteractiveSession& operator=(const InteractiveSession&) = delete;

  /// Accept statements, a bare expression, or flow/struct declarations.
  /// Returns after activation; actions may remain running for future input.
  /// A syntax or resolution failure does not change the closure.
  absl::StatusOr<InteractiveSubmission> Submit(
      std::string source, std::string source_name = "<console>");

  /// Wait for a cell's statements and bound values, without waiting for actions
  /// merely assigned by that cell. May run concurrently with further Submit.
  absl::StatusOr<std::vector<InteractiveValue>> Await(uint64_t sequence);

  /// Drop bindings and cancel/join all retained resources. The closure is reusable.
  void Reset();

 private:
  struct Impl;
  explicit InteractiveSession(std::shared_ptr<actions::Action> owner,
                              RunOptions options = {},
                              InteractiveLimits limits = {},
                              ModuleEnvironment modules = {});
  absl::Status Initialize();
  std::unique_ptr<Impl> impl_;
};

/// A persistent closure exposed through standard A11 streaming ports. Each
/// string chunk on `source` is one submission. `events` reports accepted cells,
/// values, diagnostics and completion. Closing/cancelling the action releases
/// its closure and running actions. Start a new action to reset it.
actions::ActionSchema InteractiveActionSchema();
actions::ActionHandler MakeInteractiveActionHandler(
    RunOptions options = {}, InteractiveLimits limits = {},
    ModuleEnvironment modules = {});
absl::Status RegisterInteractiveAction(
    actions::ActionRegistry* absl_nonnull registry, RunOptions options = {},
    InteractiveLimits limits = {}, ModuleEnvironment modules = {});

}  // namespace a11::flow
#endif  // A11_FLOW_INTERACTIVE_H_
