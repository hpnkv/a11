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

#include "a11/flow/interactive.h"

#include <algorithm>
#include <utility>

#include <absl/strings/str_replace.h>

#include "a11/flow/internal/execution.h"

namespace a11::flow {
namespace {
using graph::kNone;
using internal::ExternalBinding;
using internal::PersistentEnvironment;

struct Cell {
  std::shared_ptr<CompiledProgram> program;
  std::shared_ptr<actions::Action> action;
  std::unique_ptr<internal::Runner> runner;
  std::unique_ptr<internal::Scope> scope;
  std::unique_ptr<internal::Group> group;
  std::vector<Symbol> symbols;
  InteractiveSubmission submission;

  void Cancel() const {
    if (runner != nullptr) {
      runner->monitor().Stop(absl::CancelledError("Interactive cell reset"));
    }
    if (action != nullptr) {
      action->Cancel().IgnoreError();
    }
  }

  ~Cell() {
    Cancel();
    group.reset();
    scope.reset();
    runner.reset();
  }
};

bool Exported(const Symbol& symbol, const graph::FlowGraph& graph) {
  if (!symbol.external.empty() || symbol.implicit ||
      symbol.visibility.end > symbol.visibility.start) {
    return false;
  }
  if (symbol.ref != kNone) {
    return graph.refs[symbol.ref].owner == graph.root;
  }
  if (symbol.step != kNone) {
    return graph.steps[symbol.step].body == graph.root;
  }
  return symbol.kind == SymbolKind::kNodeMap;
}

}  // namespace

struct InteractiveSession::Impl {
  std::shared_ptr<actions::Action> owner;
  RunOptions options;
  InteractiveLimits limits;
  ModuleEnvironment modules;
  absl::flat_hash_set<std::string> module_actions;
  std::shared_ptr<actions::ActionRegistry> registry;
  std::shared_ptr<internal::FrameBudget> frames;
  thread::Mutex mu;
  std::vector<std::shared_ptr<Cell>> cells ABSL_GUARDED_BY(mu);
  std::vector<Symbol> symbols ABSL_GUARDED_BY(mu);
  PersistentEnvironment environment ABSL_GUARDED_BY(mu);
  Program definitions ABSL_GUARDED_BY(mu);
  std::vector<std::string> registered ABSL_GUARDED_BY(mu);
  uint64_t next ABSL_GUARDED_BY(mu) = 0;
  size_t source_bytes ABSL_GUARDED_BY(mu) = 0;

  Program Context() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    Program context;
    for (const auto& name : registry->ListRegisteredActions()) {
      if (module_actions.find(name) != module_actions.end()) {
        continue;
      }
      const auto schema = registry->GetSchema(name);
      if (!schema.ok()) {
        continue;
      }
      auto declaration = DeclareAction(*schema);
      if (!declaration.diagnostics.empty()) {
        // Contracts without a lossless Flow spelling remain opaque here.
        // The Action retains and enforces its complete original port contracts.
        auto opaque = *schema;
        for (auto* ports : {&opaque.inputs, &opaque.outputs}) {
          for (auto& [port_name, port] : *ports) {
            port.json_schema.clear();
          }
        }
        declaration = DeclareAction(opaque);
      }
      context.flows.push_back(std::move(declaration.interface));
      for (auto& type : declaration.types) {
        if (context.Dto(type.name) == nullptr) {
          context.dtos.push_back(std::move(type));
        }
      }
    }
    for (const auto& flow : definitions.flows) {
      std::erase_if(context.flows,
                    [&](const auto& one) { return one.name == flow.name; });
      context.flows.push_back(flow);
    }
    for (const auto& dto : definitions.dtos) {
      std::erase_if(context.dtos,
                    [&](const auto& one) { return one.name == dto.name; });
      context.dtos.push_back(dto);
    }
    return context;
  }
};

InteractiveSession::InteractiveSession(std::shared_ptr<actions::Action> owner,
                                       RunOptions options,
                                       InteractiveLimits limits,
                                       ModuleEnvironment modules)
    : impl_(std::make_unique<Impl>()) {
  impl_->owner = std::move(owner);
  impl_->options = std::move(options);
  impl_->limits = limits;
  impl_->modules = std::move(modules);
}

InteractiveSession::~InteractiveSession() {
  Reset();
}

absl::Status InteractiveSession::Initialize() {
  if (impl_->owner == nullptr || impl_->owner->GetRegistry() == nullptr) {
    return absl::InvalidArgumentError(
        "An interactive session requires an owner with an action registry.");
  }
  if (impl_->limits.max_submissions == 0 || impl_->limits.max_bindings == 0 ||
      impl_->limits.max_source_bytes == 0) {
    return absl::InvalidArgumentError("Interactive limits must be positive.");
  }
  if (impl_->options.dispatch_stream == nullptr) {
    impl_->options.dispatch_stream = impl_->owner->GetStream();
  }
  if (impl_->options.bridge == nullptr) {
    impl_->options.bridge = NativeHostBridge();
  }
  // The ordinary compiler below reports host diagnostics with source details.
  impl_->modules.Prepare().IgnoreError();
  ABSL_ASSIGN_OR_RETURN(
      auto initial,
      CompiledProgram::Compile("flow {}", "<host>", impl_->modules.sources,
                               impl_->modules.resolver, {}, true,
                               impl_->modules.imports));
  for (const auto& flow : initial->flows()) {
    if (flow.plan.interface_only) {
      impl_->module_actions.insert(flow.plan.binding_name);
    }
  }
  impl_->registry = impl_->owner->GetRegistry()->Copy(false);
  impl_->frames =
      std::make_shared<internal::FrameBudget>(impl_->options.frames);
  return absl::OkStatus();
}

absl::StatusOr<InteractiveSubmission> InteractiveSession::Submit(
    std::string source, std::string source_name) {
  thread::MutexLock lock(&impl_->mu);
  if (impl_->owner->Cancelled()) {
    return absl::CancelledError("Interactive owner is cancelled.");
  }
  if (impl_->cells.size() >= impl_->limits.max_submissions ||
      source.size() > impl_->limits.max_source_bytes - impl_->source_bytes) {
    return absl::ResourceExhaustedError(
        "Interactive history limit reached; reset the console.");
  }
  const auto context = impl_->Context();
  const auto parsed = Parse(source);
  const bool declaration =
      !parsed.HasErrors() && (!parsed.flows.empty() || !parsed.dtos.empty());
  const bool entry = std::any_of(parsed.flows.begin(), parsed.flows.end(),
                                 [](const auto& one) { return one->entry; });
  const size_t submitted_bytes = source.size();
  constexpr std::string_view kCellPrefix = "flow {\n";
  std::string text = std::move(source);
  if (declaration) {
    if (!entry) {
      text += "\nflow {}\n";
    }
  } else {
    text.insert(0, kCellPrefix);
    text += "\n}\n";
  }
  auto program = RuntimeAccess::CompileCell(text, source_name, impl_->symbols,
                                            impl_->modules, {}, &context);
  bool expression = false;
  bool bare_expression = !program.ok();
  if (program.ok() && (*program)->Entry() != nullptr) {
    const auto* entry_declaration = (*program)->Entry()->declaration;
    if (entry_declaration != nullptr && entry_declaration->body.size() == 1) {
      const auto* pipe =
          syntax::As<syntax::Pipe>(entry_declaration->body.front().get());
      bare_expression = pipe != nullptr && pipe->targets.empty();
    }
  }
  if (!declaration && bare_expression) {
    auto value_program = RuntimeAccess::CompileCell(
        absl::StrCat(
            "flow {\n__console_result = take (",
            std::string_view(text).substr(kCellPrefix.size(), submitted_bytes),
            ")\n}\n"),
        std::move(source_name), impl_->symbols, impl_->modules, {}, &context);
    const bool scalar =
        value_program.ok() &&
        std::any_of((*value_program)->Entry()->symbols.begin(),
                    (*value_program)->Entry()->symbols.end(),
                    [](const auto& symbol) {
                      return symbol.name == "__console_result" &&
                             symbol.kind == SymbolKind::kValue;
                    });
    if (scalar || (!program.ok() && value_program.ok())) {
      program = std::move(value_program);
      expression = true;
    }
  }
  ABSL_RETURN_IF_ERROR(program.status());
  const auto* flow = (*program)->Entry();
  if (flow == nullptr) {
    return absl::InvalidArgumentError("Interactive source has no entry point.");
  }
  auto cell = std::make_shared<Cell>();
  cell->program = *std::move(program);
  cell->submission.sequence = impl_->next + 1;
  cell->submission.expression = expression;
  for (const auto& symbol : flow->symbols) {
    if (Exported(symbol, flow->graph)) {
      if (symbol.kind == SymbolKind::kSink) {
        return absl::UnimplementedError(
            "Retaining continuation sinks requires a named node or call "
            "input.");
      }
      cell->symbols.push_back(symbol);
      cell->submission.bindings.push_back({symbol.name, symbol.kind});
    }
  }
  size_t binding_count = impl_->symbols.size();
  for (const auto& symbol : cell->symbols) {
    binding_count += std::none_of(
        impl_->symbols.begin(), impl_->symbols.end(),
        [&](const auto& previous) { return previous.name == symbol.name; });
  }
  if (binding_count > impl_->limits.max_bindings) {
    return absl::ResourceExhaustedError("Interactive binding limit reached.");
  }
  auto plan = flow->plan;
  plan.name = "interactive-cell";
  plan.binding_name = plan.name;
  ABSL_ASSIGN_OR_RETURN(auto schema,
                        FlowSchema(plan, &cell->program->program()));
  ABSL_ASSIGN_OR_RETURN(cell->action, impl_->owner->MakeNested(schema));
  ABSL_RETURN_IF_ERROR(cell->action->BindRegistry(impl_->registry));
  ABSL_RETURN_IF_ERROR(cell->action->BindStream(nullptr));
  for (const auto& [name, port] : schema.inputs) {
    ABSL_ASSIGN_OR_RETURN(auto node, cell->action->GetInput(name));
    if (name == "argc") {
      ABSL_ASSIGN_OR_RETURN(
          auto chunk, impl_->options.bridge->ToChunk(Value::Integer(0), {}));
      ABSL_RETURN_IF_ERROR(node->PutChunk(std::move(chunk)).Await().status());
    }
    ABSL_RETURN_IF_ERROR(node->Finalize().Await().status());
  }
  auto environment =
      std::make_shared<PersistentEnvironment>(impl_->environment);
  environment->identity = absl::StrCat("cell-", cell->submission.sequence);
  cell->runner = std::make_unique<internal::Runner>(
      cell->program, *flow, cell->action, impl_->options.bridge,
      impl_->options.dispatch_stream, nullptr, impl_->options.frames,
      impl_->frames, environment);
  const auto monitor = cell->runner->shared_monitor();
  ABSL_RETURN_IF_ERROR(cell->action->SetOnCancelled([monitor](const auto&) {
    monitor->Stop(absl::CancelledError("Interactive cell cancelled"));
    return absl::OkStatus();
  }));
  ABSL_RETURN_IF_ERROR(cell->runner->Preflight());
  cell->scope = std::make_unique<internal::Scope>(
      *cell->runner, flow->graph.root, nullptr,
      absl::flat_hash_map<graph::RefId, std::vector<internal::ItemPtr>>{});
  cell->group = std::make_unique<internal::Group>(cell->runner->monitor());
  ABSL_RETURN_IF_ERROR(cell->scope->Start(cell->group.get()));
  cell->group->Spawn([current = cell.get()] {
    const auto failure = current->group->WaitForFailure();
    current->runner->monitor().Stop(failure);
    current->action->Cancel().IgnoreError();
    return absl::OkStatus();
  });
  for (auto symbol : cell->symbols) {
    if (expression && symbol.name == "__console_result") {
      continue;
    }
    auto binding = std::make_shared<ExternalBinding>();
    const auto ref = symbol.ref;
    const auto step = symbol.step;
    if (symbol.kind == SymbolKind::kValue) {
      binding->value = [cell, ref] {
        return cell->scope->ExportValue(ref);
      };
    } else if (symbol.kind == SymbolKind::kCall) {
      binding->action = [cell, step] {
        return cell->scope->ExportAction(step);
      };
      binding->port = [cell, step](std::string_view name,
                                   syntax::PortDirection direction) {
        return cell->scope->ExportPort(step, name, direction);
      };
    } else if (symbol.kind == SymbolKind::kBarrier) {
      binding->outcome = [cell, step] {
        return cell->scope->ExportOutcome(step);
      };
    } else if (symbol.kind == SymbolKind::kNodeMap) {
      binding->node_map = [cell, name = symbol.name] {
        return cell->runner->NodeMapNamed(name);
      };
      impl_->environment.maps.insert_or_assign(symbol.name, binding);
    } else {
      binding->source = [cell, ref] {
        return cell->scope->ExportSource(ref);
      };
      binding->node = [cell, ref] {
        return cell->scope->ExportNode(ref);
      };
    }
    const auto identity =
        absl::StrCat(cell->submission.sequence, ":", symbol.name);
    symbol.external = identity;
    impl_->environment.names.emplace(identity, std::move(binding));
    auto previous =
        std::find_if(impl_->symbols.begin(), impl_->symbols.end(),
                     [&](const auto& one) { return one.name == symbol.name; });
    if (previous == impl_->symbols.end()) {
      impl_->symbols.push_back(std::move(symbol));
    } else {
      *previous = std::move(symbol);
    }
  }
  for (const auto& definition : cell->program->flows()) {
    if (definition.plan.entry || (definition.declaration != nullptr &&
                                  definition.declaration->imported)) {
      continue;
    }
    auto interface = definition.plan;
    if (!interface.interface_only) {
      const auto name =
          absl::StrCat("interactive-", cell->submission.sequence, "-",
                       absl::StrReplaceAll(interface.name, {{"::", "#"}}));
      ABSL_ASSIGN_OR_RETURN(auto registered_schema,
                            FlowSchema(interface, &cell->program->program()));
      registered_schema.name = name;
      ABSL_ASSIGN_OR_RETURN(
          auto handler,
          MakeHandler(cell->program, interface.name, impl_->options));
      ABSL_RETURN_IF_ERROR(impl_->registry->Register(
          name, std::move(registered_schema), std::move(handler)));
      impl_->registered.push_back(name);
      interface.binding_name = name;
    }
    std::erase_if(impl_->definitions.flows,
                  [&](const auto& one) { return one.name == interface.name; });
    impl_->definitions.flows.push_back(std::move(interface));
  }
  for (const auto& shape : cell->program->program().dtos) {
    std::erase_if(impl_->definitions.dtos,
                  [&](const auto& one) { return one.name == shape.name; });
    impl_->definitions.dtos.push_back(shape);
  }
  impl_->source_bytes += submitted_bytes;
  ++impl_->next;
  impl_->cells.push_back(cell);
  return cell->submission;
}

absl::StatusOr<std::vector<InteractiveValue>> InteractiveSession::Await(
    uint64_t sequence) {
  std::shared_ptr<Cell> cell;
  {
    thread::MutexLock lock(&impl_->mu);
    const auto found = std::find_if(
        impl_->cells.begin(), impl_->cells.end(), [sequence](const auto& one) {
          return one->submission.sequence == sequence;
        });
    if (found == impl_->cells.end()) {
      return absl::NotFoundError("Interactive cell is missing or was reset.");
    }
    cell = *found;
  }
  ABSL_RETURN_IF_ERROR(cell->scope->AwaitSubmission());
  std::vector<InteractiveValue> values;
  for (const auto& symbol : cell->symbols) {
    if (symbol.kind == SymbolKind::kValue) {
      ABSL_ASSIGN_OR_RETURN(auto value, cell->scope->ExportValue(symbol.ref));
      values.push_back({symbol.name, std::move(value)});
    }
  }
  return values;
}

void InteractiveSession::Reset() {
  if (impl_ == nullptr) {
    return;
  }
  std::vector<std::shared_ptr<Cell>> cells;
  {
    thread::MutexLock lock(&impl_->mu);
    cells.swap(impl_->cells);
    impl_->symbols.clear();
    impl_->environment = {};
    impl_->definitions = {};
    impl_->source_bytes = 0;
    if (impl_->registry != nullptr) {
      for (const auto& name : impl_->registered) {
        impl_->registry->Unregister(name).IgnoreError();
      }
    }
    impl_->registered.clear();
  }
  for (const auto& cell : cells) {
    cell->Cancel();
  }
  while (!cells.empty()) {
    cells.pop_back();
  }
}

}  // namespace a11::flow
