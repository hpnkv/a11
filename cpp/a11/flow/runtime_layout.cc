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

#include "a11/flow/internal/runtime_layout.h"

namespace a11::flow::internal {

absl::StatusOr<std::shared_ptr<const RuntimeLayouts>> BuildRuntimeLayouts(
    const CompiledProgram& program) {
  auto layouts = std::make_shared<RuntimeLayouts>();
  for (const auto& resolved : program.flows()) {
    if (resolved.plan.interface_only) {
      continue;
    }
    const auto& graph = resolved.graph;
    std::vector<RefId> retained;
    if (resolved.plan.entry && RuntimeAccess::RetainsBindings(program)) {
      for (const auto& symbol : resolved.symbols) {
        if (symbol.ref != kNone && symbol.external.empty() &&
            !symbol.implicit && graph.refs[symbol.ref].owner == graph.root &&
            symbol.readable) {
          retained.push_back(symbol.ref);
        }
      }
      std::sort(retained.begin(), retained.end());
      retained.erase(std::unique(retained.begin(), retained.end()),
                     retained.end());
    }
    auto& flow = layouts->flows[graph.name];
    flow.call_ports.resize(graph.steps.size());
    flow.step_slots.resize(graph.steps.size(), kNone);
    flow.step_outcomes.resize(graph.steps.size(), kNone);
    flow.step_winners.resize(graph.steps.size(), kNone);
    flow.step_captures.resize(graph.steps.size(), kNone);
    flow.joined_captures.resize(graph.refs.size(), kNone);
    flow.condition_captures.resize(graph.refs.size(), kNone);
    flow.fold_slots.resize(graph.refs.size(), kNone);
    absl::flat_hash_map<std::string, size_t> captures;
    const auto capture_id = [&](std::string name) {
      const auto [found, inserted] =
          captures.try_emplace(std::move(name), captures.size());
      return found->second;
    };
    absl::flat_hash_set<RefId> cursors;
    for (const auto& expression : graph.exprs) {
      cursors.insert(expression.refs.begin(), expression.refs.end());
    }
    for (const auto& ref : graph.refs) {
      if (ref.kind == RefKind::kBound && ref.source != kNone) {
        cursors.insert(ref.source);
      }
    }
    const auto* singles = program.SingleItems(graph.name);
    absl::flat_hash_set<StepId> winner_steps;
    for (const auto& ref : graph.refs) {
      if (ref.kind == RefKind::kWinner && ref.subject_step != kNone) {
        winner_steps.insert(ref.subject_step);
      }
    }
    for (const auto& body : graph.bodies) {
      const size_t id = flow.bodies.size();
      auto layout = std::make_unique<RuntimeLayouts::Body>();
      layout->analysis = graph::Analyse(graph, id, retained);
      size_t outcomes = 0;
      size_t winners = 0;
      for (size_t local = 0; local < body.steps.size(); ++local) {
        const auto step = body.steps[local];
        flow.step_slots[step] = local;
        const auto& one = graph.steps[step];
        if (graph::RecordsOutcome(one.kind)) {
          flow.step_outcomes[step] = outcomes++;
        }
        if (winner_steps.contains(step)) {
          flow.step_winners[step] = winners++;
        }
        if (one.kind == StepKind::kCall) {
          layout->calls.Add(step);
        }
        if (one.kind == StepKind::kCapture) {
          const auto capture = capture_id(one.slot);
          flow.step_captures[step] = capture;
          layout->capture_slots.try_emplace(capture,
                                            layout->capture_slots.size());
        }
        for (const auto& update : one.variable_updates) {
          const auto capture =
              capture_id(absl::StrCat("merge:", update.result));
          flow.joined_captures[update.result] = capture;
          layout->capture_slots.try_emplace(capture,
                                            layout->capture_slots.size());
        }
      }
      for (const auto ref : layout->analysis.refs) {
        const auto& one = graph.refs[ref];
        const auto readers = layout->analysis.readers.find(ref);
        if (readers == layout->analysis.readers.end() || readers->second <= 0) {
          continue;
        }
        if (one.kind == RefKind::kBound && one.role == "fold") {
          continue;
        }
        if (one.kind == RefKind::kBound || one.kind == RefKind::kStatus ||
            one.kind == RefKind::kWinner) {
          layout->lazies.Add(ref);
        } else if (singles != nullptr && singles->refs[ref].eligible) {
          const auto& fact = singles->refs[ref];
          const bool direct = fact.direct_transfer && readers->second == 1 &&
                              layout->analysis.materialise.find(ref) ==
                                  layout->analysis.materialise.end();
          if (!direct) {
            layout->single_slots.Add(ref);
          }
        } else {
          layout->buses.Add(ref);
          if (layout->analysis.materialise.find(ref) !=
              layout->analysis.materialise.end()) {
            layout->buffers.Add(ref);
          }
        }
      }
      for (const auto ref : layout->analysis.destinations) {
        const auto& port = graph.refs[ref];
        if (port.kind == RefKind::kCallPort && port.call != kNone &&
            graph.steps[port.call].body == id) {
          flow.call_ports[port.call].written_inputs.insert(port.name);
        }
        if (port.kind == RefKind::kSink) {
          layout->writers.Add(ref);
        } else {
          layout->destinations.Add(ref);
        }
      }
      for (const auto ref : layout->analysis.refs) {
        const auto& port = graph.refs[ref];
        if (port.kind == RefKind::kDerived &&
            (port.stage.name == "read_with" || port.stage.name == "ref")) {
          const auto& direct = graph.refs[port.source];
          if (direct.kind == RefKind::kCallPort && direct.call != kNone &&
              graph.steps[direct.call].body == id &&
              direct.direction == syntax::PortDirection::kOutput) {
            flow.call_ports[direct.call].read_outputs.insert(direct.name);
          }
        }
        if (port.kind == RefKind::kCallPort && port.call != kNone &&
            graph.steps[port.call].body == id &&
            port.direction == syntax::PortDirection::kOutput) {
          const auto readers = layout->analysis.readers.find(ref);
          if (readers != layout->analysis.readers.end() &&
              readers->second > 0) {
            flow.call_ports[port.call].read_outputs.insert(port.name);
          }
        }
      }
      for (const auto ref : cursors) {
        if (graph.refs[ref].owner == id) {
          layout->cursors.Add(ref);
        }
      }
      size_t folds = 0;
      for (const auto ref : layout->analysis.refs) {
        if (graph.refs[ref].kind == RefKind::kBound &&
            graph.refs[ref].role == "fold") {
          flow.fold_slots[ref] = folds++;
        }
      }
      ABSL_ASSIGN_OR_RETURN(
          layout->steps,
          layout->storage.Add<RuntimeLayouts::StepState>(body.steps.size()));
      ABSL_ASSIGN_OR_RETURN(
          layout->outcomes,
          layout->storage.Add<std::optional<absl::Status>>(outcomes));
      ABSL_ASSIGN_OR_RETURN(
          layout->winners,
          layout->storage.Add<std::optional<int64_t>>(winners));
      ABSL_ASSIGN_OR_RETURN(layout->captures,
                            layout->storage.Add<std::optional<Value>>(
                                layout->capture_slots.size()));
      ABSL_ASSIGN_OR_RETURN(layout->folds,
                            layout->storage.Add<std::optional<Value>>(folds));
      ABSL_ASSIGN_OR_RETURN(
          layout->value_consumers,
          layout->storage.Add<int>(layout->cursors.index.size()));
      ABSL_ASSIGN_OR_RETURN(
          layout->opening_cursors,
          layout->storage.Add<bool>(layout->cursors.index.size()));
      ABSL_RETURN_IF_ERROR(layout->calls.Finalize(layout->storage));
      ABSL_RETURN_IF_ERROR(layout->lazies.Finalize(layout->storage));
      ABSL_RETURN_IF_ERROR(layout->single_slots.Finalize(layout->storage));
      ABSL_RETURN_IF_ERROR(layout->buses.Finalize(layout->storage));
      ABSL_RETURN_IF_ERROR(layout->buffers.Finalize(layout->storage));
      ABSL_RETURN_IF_ERROR(layout->destinations.Finalize(layout->storage));
      ABSL_RETURN_IF_ERROR(layout->writers.Finalize(layout->storage));
      ABSL_RETURN_IF_ERROR(layout->cursors.Finalize(layout->storage));
      layout->storage.Seal();
      flow.bodies.push_back(std::move(layout));
    }
    if (const auto found = captures.find("carry"); found != captures.end()) {
      flow.carry_capture = found->second;
    }
    if (const auto found = captures.find("$result"); found != captures.end()) {
      flow.result_capture = found->second;
    }
    for (size_t id = 0; id < graph.refs.size(); ++id) {
      if (const auto found = captures.find(absl::StrCat("merge:", id));
          found != captures.end()) {
        flow.joined_captures[id] = found->second;
      }
      if (const auto found = captures.find(absl::StrCat("condition:", id));
          found != captures.end()) {
        flow.condition_captures[id] = found->second;
      }
    }
  }
  return layouts;
}

}  // namespace a11::flow::internal
