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
#include "a11/flow/regex_literal.h"
#include "a11/internal/regex.h"

namespace a11::flow {

using graph::kNone;
using graph::RefKind;
using graph::StepKind;
using internal::BuildRuntimeLayouts;
using internal::Fail;
using internal::MakeRuntimeHandler;

CompiledProgram::CompiledProgram(a11::InitTag<Mode::kSource>,
                                 std::string source, std::string source_name,
                                 const ModuleSources& modules,
                                 ModuleResolver resolver,
                                 CompilationLimits limits,
                                 bool single_item_slots,
                                 const ModuleImports& imports)
    : pending_(PendingCompile{.modules = &modules,
                              .resolver = std::move(resolver),
                              .limits = limits,
                              .imports = &imports}),
      source_(std::move(source)),
      source_name_(std::move(source_name)),
      single_item_slots_(single_item_slots) {}

CompiledProgram::CompiledProgram(
    a11::InitTag<Mode::kBound>, std::string source, std::string source_name,
    const ModuleSources& modules, ModuleResolver resolver,
    CompilationLimits limits, bool single_item_slots,
    absl::Span<const Symbol> bindings, bool retain_bindings,
    const Program* absl_nullable context, const ModuleImports& imports,
    const ModuleEnvironment* absl_nullable environment)
    : pending_(PendingCompile{.modules = &modules,
                              .resolver = std::move(resolver),
                              .limits = limits,
                              .bindings = bindings,
                              .context = context,
                              .imports = &imports,
                              .environment = environment}),
      source_(std::move(source)),
      source_name_(std::move(source_name)),
      single_item_slots_(single_item_slots),
      retain_bindings_(retain_bindings) {}

CompiledProgram::CompiledProgram(a11::InitTag<Mode::kCell>, std::string source,
                                 std::string source_name,
                                 absl::Span<const Symbol> bindings,
                                 const ModuleEnvironment& modules,
                                 CompilationLimits limits,
                                 const Program* absl_nullable context)
    : pending_(PendingCompile{.modules = &modules.sources,
                              .resolver = modules.resolver,
                              .limits = limits,
                              .bindings = bindings,
                              .context = context,
                              .imports = &modules.imports,
                              .environment = &modules}),
      source_(std::move(source)),
      source_name_(std::move(source_name)),
      single_item_slots_(false),
      retain_bindings_(true) {}

absl::StatusOr<std::shared_ptr<CompiledProgram>> CompiledProgram::Compile(
    std::string source, std::string source_name, const ModuleSources& modules,
    ModuleResolver resolver, CompilationLimits limits, bool single_item_slots,
    const ModuleImports& imports) {
  return CreateShared<Mode::kSource>(std::move(source), std::move(source_name),
                                     modules, std::move(resolver), limits,
                                     single_item_slots, imports);
}

absl::StatusOr<std::shared_ptr<CompiledProgram>> CompiledProgram::CompileBound(
    std::string source, std::string source_name, const ModuleSources& modules,
    ModuleResolver resolver, CompilationLimits limits, bool single_item_slots,
    absl::Span<const Symbol> bindings, bool retain_bindings,
    const Program* absl_nullable context, const ModuleImports& imports,
    const ModuleEnvironment* absl_nullable environment) {
  return CreateShared<Mode::kBound>(
      std::move(source), std::move(source_name), modules, std::move(resolver),
      limits, single_item_slots, bindings, retain_bindings, context, imports,
      environment);
}

absl::Status CompiledProgram::Initialize() {
  PendingCompile params = std::move(*pending_);
  pending_.reset();
  static const ModuleSources kEmptySources;
  static const ModuleImports kEmptyImports;
  const ModuleSources& modules =
      params.modules != nullptr ? *params.modules : kEmptySources;
  const ModuleImports& imports =
      params.imports != nullptr ? *params.imports : kEmptyImports;
  CompilationBudget budget(params.limits);
  LinkedModule linked = params.environment != nullptr
                            ? params.environment->Link(source_, source_name_,
                                                       params.limits, &budget)
                            : LinkModules(source_, source_name_, modules,
                                          std::move(params.resolver),
                                          params.limits, &budget, imports);
  linked_source_ = linked.source;
  members_ = linked.members;
  parsed_ = std::move(linked.parsed);
  resolved_ = Resolve(linked_source_, parsed_,
                      /*build_graph=*/true, params.context, params.limits,
                      &budget, params.bindings);
  linked.Locate(resolved_.diagnostics);
  resolved_.program.source_name = source_name_;
  if (const Diagnostic* first = resolved_.FirstError(); first != nullptr) {
    const auto message =
        absl::StrCat(!first->source.empty() ? first->source
                     : source_name_.empty() ? "<flow>"
                                            : source_name_,
                     ":", first->range.start.line, ":",
                     first->range.start.column, ": ", first->message);
    return a11::MakeStatus(
        absl::StatusCode::kInvalidArgument, message,
        nlohmann::json::array(
            {{{"type", "flow.diagnostic/v1"},
              {"diagnostic", DiagnosticToJsonValue(*first)}}}));
  }
  size_t preparation_bytes = 0;
  const auto prepare_text = [&](std::string_view kind, std::string_view text) {
    if (text.size() > 4096 || preparation_bytes + text.size() > 65536 ||
        !budget.TryOptional(text.size() + 1)) {
      return;
    }
    if (kind == "regex" || kind == "matches") {
      if (prepared_.regexes.find(text) != prepared_.regexes.end()) {
        return;
      }
      const auto expression = RegexExpression(text);
      if (!expression.ok()) {
        return;
      }
      auto regex = a11::internal::CompileRegex(*expression);
      const size_t cost = text.size() * 4 + 256;
      if (regex.ok() && cost <= 65536 - preparation_bytes) {
        prepared_.regexes.emplace(
            std::string(text),
            std::make_shared<const a11::internal::Regex>(std::move(*regex)));
        preparation_bytes += cost;
      }
    } else if (kind == "match" &&
               prepared_.patterns.find(text) == prepared_.patterns.end()) {
      auto pattern = pattern::Compile(text);
      if (pattern.ok()) {
        const auto cost =
            text.size() * 4 +
            pattern.pattern.pieces.capacity() *
                sizeof(pattern::Pattern::Piece) +
            pattern.pattern.holes.capacity() * sizeof(pattern::Hole);
        if (cost <= 65536 - preparation_bytes) {
          prepared_.patterns.emplace(std::string(text),
                                     std::move(pattern.pattern));
          preparation_bytes += cost;
        }
      }
    } else if (kind == "strformat" &&
               prepared_.formats.find(text) == prepared_.formats.end()) {
      auto format = CompileStrformat(text);
      const auto cost =
          text.size() * 4 + format.capacity() * sizeof(FormatPart);
      if (cost <= 65536 - preparation_bytes) {
        prepared_.formats.emplace(std::string(text), std::move(format));
        preparation_bytes += cost;
      }
    }
  };
  for (const auto& declaration : parsed_.flows) {
    syntax::VisitSubtree(*declaration, [&](const syntax::Node& node) {
      if (!budget.TryOptional()) {
        return;
      }
      if (const auto* builtin = syntax::As<syntax::Builtin>(&node);
          builtin != nullptr && !builtin->args.empty()) {
        if (const auto* literal =
                syntax::As<syntax::Literal>(builtin->args[0].get());
            literal != nullptr &&
            (literal->value.kind == syntax::Constant::Kind::kString ||
             literal->value.kind == syntax::Constant::Kind::kRegex)) {
          prepare_text(literal->value.kind == syntax::Constant::Kind::kRegex
                           ? "regex"
                           : builtin->name,
                       literal->value.text);
        }
      }
      if (const auto* literal = syntax::As<syntax::Literal>(&node);
          literal != nullptr &&
          literal->value.kind == syntax::Constant::Kind::kRegex) {
        prepare_text("regex", literal->value.text);
      }
      if ((node.kind == syntax::NodeKind::kUnary ||
           node.kind == syntax::NodeKind::kBinary) &&
          node.extent.end - node.extent.start <= 4096 &&
          prepared_.folded.size() < 256 &&
          syntax::IsPureLiteralExpression(node)) {
        auto value = flow::Evaluate(node, {});
        if (value.ok() && value->kind() == Value::Kind::kBool) {
          prepared_.folded.emplace(&node, *std::move(value));
        }
      }
    });
  }
  for (const auto& flow : flows()) {
    for (const auto& ref : flow.graph.refs) {
      if (ref.kind == graph::RefKind::kDerived) {
        prepare_text(ref.stage.match_regex ? "regex" : ref.stage.name,
                     ref.stage.text);
        if (ref.stage.log.has_format) {
          prepare_text("strformat", ref.stage.log.format);
        }
      }
    }
    for (const auto& step : flow.graph.steps) {
      if (step.log.has_format) {
        prepare_text("strformat", step.log.format);
      }
    }
  }
  if (single_item_slots_) {
    for (const auto& flow : flows()) {
      if (flow.plan.interface_only) {
        continue;
      }
      single_items_.emplace(flow.graph.name,
                            AnalyseSingleItems(flow.graph, &budget));
    }
  }
  ABSL_ASSIGN_OR_RETURN(layouts_, BuildRuntimeLayouts(*this));
  return absl::OkStatus();
}

const SingleItemAnalysis* CompiledProgram::SingleItems(
    std::string_view flow) const {
  const auto found = single_items_.find(flow);
  return found == single_items_.end() ? nullptr : &found->second;
}

nlohmann::json CompiledProgram::Optimizations() const {
  nlohmann::json flows = nlohmann::json::array();
  for (const auto& flow : this->flows()) {
    if (flow.plan.interface_only) {
      continue;
    }
    const auto* analysis = SingleItems(flow.graph.name);
    flows.push_back(SingleItemsToJson(
        flow.graph,
        analysis == nullptr ? AnalyseSingleItems(flow.graph) : *analysis,
        single_item_slots_));
  }
  return {{"format", "flow.optimizations/v1"},
          {"single_item_slots", single_item_slots_},
          {"flows", flows}};
}

std::vector<std::string> CompiledProgram::ExternalActions() const {
  std::vector<std::string> actions;
  absl::flat_hash_set<std::string> seen;
  for (const auto& flow : resolved_.flows) {
    if (flow.plan.interface_only) {
      continue;
    }
    for (const auto& step : flow.graph.steps) {
      if (step.kind != graph::StepKind::kCall) {
        continue;
      }
      const auto* implementation = Flow(step.action);
      if (implementation != nullptr && !implementation->plan.interface_only) {
        continue;
      }
      auto name = syntax::RuntimeActionName(step.action);
      if (seen.insert(name).second) {
        actions.push_back(std::move(name));
      }
    }
  }
  return actions;
}

const ResolvedFlow* absl_nullable CompiledProgram::Flow(
    std::string_view name) const {
  // As Program::Flow does: an empty name reaches nothing, so the entry flow is
  // not addressable by a `run` or a `call`.
  if (name.empty()) {
    return nullptr;
  }
  std::string target(name);
  for (const auto& member : members_) {
    if (!member.selection && !member.scoped && !member.type &&
        member.name == name) {
      target = member.target;
      break;
    }
  }
  for (const ResolvedFlow& flow : resolved_.flows) {
    if (!flow.plan.entry && flow.plan.name == target) {
      return &flow;
    }
  }
  return nullptr;
}

const ResolvedFlow* absl_nullable CompiledProgram::Entry() const {
  for (const ResolvedFlow& flow : resolved_.flows) {
    if (flow.plan.entry) {
      return &flow;
    }
  }
  return nullptr;
}

absl::StatusOr<actions::ActionHandler> MakeHandler(
    std::shared_ptr<const CompiledProgram> program, std::string_view flow,
    RunOptions options) {
  if (program == nullptr) {
    return Fail("There is no program to run.");
  }
  const ResolvedFlow* found = program->Flow(flow);
  if (found == nullptr) {
    std::vector<std::string> known;
    for (const ResolvedFlow& one : program->flows()) {
      known.push_back(one.plan.name);
    }
    std::sort(known.begin(), known.end());
    return Fail(
        absl::StrCat("No flow named '", flow, "' in ",
                     program->source_name().empty() ? "this program"
                                                    : program->source_name(),
                     " (declared: ",
                     known.empty() ? "none" : absl::StrJoin(known, ", "), ")."),
        absl::StatusCode::kNotFound);
  }
  return MakeRuntimeHandler(std::move(program), *found, std::move(options));
}

absl::StatusOr<actions::ActionHandler> MakeEntryHandler(
    std::shared_ptr<const CompiledProgram> program, RunOptions options) {
  if (program == nullptr) {
    return Fail("There is no program to run.");
  }
  if (program->Entry() == nullptr) {
    return Fail(
        absl::StrCat(
            program->source_name().empty() ? "This program"
                                           : program->source_name(),
            " declares no entry flow. A file that is meant to be run declares "
            "one as `flow { ... }` -- with no name, because an entry point is "
            "not something anything else calls."),
        absl::StatusCode::kNotFound);
  }
  const auto* entry = program->Entry();
  return MakeRuntimeHandler(std::move(program), *entry, std::move(options));
}

}  // namespace a11::flow
