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

#ifndef A11_FLOW_RUNTIME_H_
#define A11_FLOW_RUNTIME_H_

#include <atomic>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/actions/action.h"
#include "a11/actions/schema.h"
#include "a11/factory.h"
#include "a11/flow/graph.h"
#include "a11/flow/module.h"
#include "a11/flow/parser.h"
#include "a11/flow/plan.h"
#include "a11/flow/resolve.h"
#include "a11/flow/schema.h"
#include "a11/flow/single_item.h"
#include "a11/flow/values.h"

namespace a11::net {
class WireStream;
}  // namespace a11::net

namespace a11::flow {

/// Maximum values a pipe may hold ahead of its reader.
inline constexpr size_t kQueueDepth = 8;

struct RuntimeLayouts;
struct RuntimeAccess;

// One flow file, compiled: the plans, the graphs, and the tree they borrow. A
// graph points into the parse tree it was resolved from, so the two have one
// owner and one lifetime.
/// One flow file, compiled: the plans, the graphs, and the tree they borrow.
///
/// A graph points into the parse tree it was resolved from, so the two have one
/// owner and one lifetime. Held by `shared_ptr` because a registered flow's
/// handler outlives whatever compiled it -- register the flows and drop the
/// program, and the handlers still work.
class CompiledProgram final : public a11::Factory<CompiledProgram> {
  friend class a11::Factory<CompiledProgram>;

 public:
  enum class Mode { kSource, kBound, kCell };

  /// Compile source, or fail with the first error the way `flow.loads` does.
  ///
  /// The strict door: the parser and the resolver both recover and report
  /// everything, and this turns the first `Severity::kError` into a status with
  /// the line and column on it. Everything less than an error is kept for a
  /// caller that wants to see it.
  static absl::StatusOr<std::shared_ptr<CompiledProgram>> Compile(
      std::string source, std::string source_name = {},
      const ModuleSources& modules = {}, ModuleResolver resolver = {},
      CompilationLimits limits = {}, bool single_item_slots = true,
      const ModuleImports& imports = {});

  [[nodiscard]] const Program& program() const { return resolved_.program; }

  [[nodiscard]] const std::string& source() const { return source_; }

  [[nodiscard]] const std::string& source_name() const { return source_name_; }

  [[nodiscard]] const std::vector<Diagnostic>& diagnostics() const {
    return resolved_.diagnostics;
  }

  /// The flows in the order they were declared.
  [[nodiscard]] const std::vector<ResolvedFlow>& flows() const {
    return resolved_.flows;
  }

  /// Verified transport evidence for an enabled compilation, or nullptr.
  const SingleItemAnalysis* absl_nullable SingleItems(
      std::string_view flow) const;
  /// Explain this compilation's transport choices using the native envelope.
  nlohmann::json Optimizations() const;

  /// Runtime identities of external actions called by this composition.
  std::vector<std::string> ExternalActions() const;

  /// The flow of this name, or `nullptr`. Never the entry flow.
  [[nodiscard]] const ResolvedFlow* absl_nullable Flow(
      std::string_view name) const;

  /// The file's entry point -- `flow { ... }` -- or `nullptr`.
  [[nodiscard]] const ResolvedFlow* absl_nullable Entry() const;

  const PreparedExpressions& prepared() const { return prepared_; }

 private:
  friend struct RuntimeAccess;

  struct PendingCompile {
    const ModuleSources* absl_nullable modules = nullptr;
    ModuleResolver resolver;
    CompilationLimits limits;
    absl::Span<const Symbol> bindings;
    const Program* absl_nullable context = nullptr;
    const ModuleImports* absl_nullable imports = nullptr;
    const ModuleEnvironment* absl_nullable environment = nullptr;
  };

  CompiledProgram(a11::InitTag<Mode::kSource>, std::string source,
                  std::string source_name = {},
                  const ModuleSources& modules = {},
                  ModuleResolver resolver = {}, CompilationLimits limits = {},
                  bool single_item_slots = true,
                  const ModuleImports& imports = {});
  CompiledProgram(a11::InitTag<Mode::kBound>, std::string source,
                  std::string source_name, const ModuleSources& modules,
                  ModuleResolver resolver, CompilationLimits limits,
                  bool single_item_slots, absl::Span<const Symbol> bindings,
                  bool retain_bindings,
                  const Program* absl_nullable context = nullptr,
                  const ModuleImports& imports = {},
                  const ModuleEnvironment* absl_nullable environment = nullptr);
  CompiledProgram(a11::InitTag<Mode::kCell>, std::string source,
                  std::string source_name, absl::Span<const Symbol> bindings,
                  const ModuleEnvironment& modules = {},
                  CompilationLimits limits = {},
                  const Program* absl_nullable context = nullptr);
  absl::Status Initialize();

  static absl::StatusOr<std::shared_ptr<CompiledProgram>> CompileBound(
      std::string source, std::string source_name, const ModuleSources& modules,
      ModuleResolver resolver, CompilationLimits limits, bool single_item_slots,
      absl::Span<const Symbol> bindings, bool retain_bindings,
      const Program* absl_nullable context = nullptr,
      const ModuleImports& imports = {},
      const ModuleEnvironment* absl_nullable environment = nullptr);

  std::optional<PendingCompile> pending_;
  std::shared_ptr<const RuntimeLayouts> layouts_;

  std::string source_;
  std::string linked_source_;
  std::string source_name_;
  ParseResult parsed_;
  std::vector<ModuleMember> members_;
  ResolveResult resolved_;
  PreparedExpressions prepared_;
  bool single_item_slots_ = false;
  bool retain_bindings_ = false;
  absl::flat_hash_map<std::string, SingleItemAnalysis> single_items_;
};

/// The [actions::ActionSchema] a flow presents.
///
/// A flow is an action: it has ports, headers and a name, so anything that can
/// dispatch an action can dispatch a composition without being told it is one.
absl::StatusOr<actions::ActionSchema> FlowSchema(
    const FlowPlan& plan, const Program* absl_nullable shapes = nullptr);

/// What a run needs besides the program.
struct ExecutionSnapshot;

/// Optional per-run counters; transport pumps count actual fiber entry.
struct TransportStats {
  std::atomic<size_t> bus_pumps{0};
  std::atomic<size_t> slot_pumps{0};
  std::atomic<size_t> buffer_pumps{0};
  std::atomic<size_t> inline_producers{0};
  std::atomic<size_t> queue_readers{0};
  std::atomic<size_t> slots{0};
  std::atomic<size_t> transfer_tasks{0};
  std::atomic<size_t> virtual_groups{0};
  std::atomic<size_t> literal_transfers{0};
  std::atomic<size_t> active_writer_groups{0};
  std::atomic<size_t> peak_writer_groups{0};
};

/// Requested frame capacity, including block headers and unused optional slots.
/// Excludes payloads, fiber stacks, allocator overhead and ordinary containers.
/// Gauges aggregate concurrent invocations when the collector is shared.
struct FrameStats {
  std::atomic<size_t> allocations{0};
  std::atomic<size_t> reuses{0};
  std::atomic<size_t> activations{0};
  std::atomic<size_t> reserved_bytes{0};
  std::atomic<size_t> peak_reserved_bytes{0};
  std::atomic<size_t> live_bytes{0};
  std::atomic<size_t> peak_live_bytes{0};
  std::atomic<size_t> cached_bytes{0};
  std::atomic<size_t> peak_cached_bytes{0};
  std::atomic<size_t> active_frames{0};
  std::atomic<size_t> peak_active_frames{0};
};

/// Execution-frame storage policy, independent of Flow semantics.
struct FrameOptions {
  /// Maximum cached frame capacity per runner; zero disables caching.
  size_t cache_limit_bytes = 256 * 1024;
  /// Maximum frame capacity across an invocation and its program's local calls.
  /// Includes cached blocks and block headers; excludes other runtime memory.
  size_t max_reserved_bytes = (std::numeric_limits<size_t>::max)();
  std::shared_ptr<FrameStats> stats;
};

struct RunOptions {
  std::shared_ptr<TransportStats> transport_stats;

  /// Execution-local pinned registry bindings, shared by transitive flows.
  std::shared_ptr<ExecutionSnapshot> snapshot;
  /// Who answers the questions only the host can: coercion into a registered
  /// type, and reading and writing a chunk. The native registry's answers are
  /// used when this is null.
  std::shared_ptr<HostBridge> bridge;

  /// For a flow a **client** runs over a session it already holds: the `call`
  /// steps that belong to the peer are bound to this stream, and the flow's own
  /// action is not.
  ///
  /// Binding the flow itself would end the stream when the flow finished, and
  /// the session could then dispatch nothing -- so a client that passed its
  /// stream as the action's would find its second flow unable to reach the peer
  /// at all.
  std::shared_ptr<net::WireStream> dispatch_stream;

  FrameOptions frames;
};

/// The action handler that runs one flow of `program`.
///
/// Registering this makes the composition an action like any other: a peer can
/// dispatch it, another flow can call it, and a model can be offered it as a
/// tool, without any of them knowing it is a composition.
absl::StatusOr<actions::ActionHandler> MakeHandler(
    std::shared_ptr<const CompiledProgram> program, std::string_view flow,
    RunOptions options = {});

/**
 * @brief The action handler that runs the program's entry flow.
 *
 * A separate function rather than `MakeHandler(program, "")`, because the entry
 * flow is reached by being the entry flow and not by having an empty name --
 * the same reason Program::Entry() exists. What an interpreter calls.
 */
absl::StatusOr<actions::ActionHandler> MakeEntryHandler(
    std::shared_ptr<const CompiledProgram> program, RunOptions options = {});

}  // namespace a11::flow

#endif  // A11_FLOW_RUNTIME_H_
