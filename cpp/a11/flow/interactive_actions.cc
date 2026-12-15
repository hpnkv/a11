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

#include <absl/cleanup/cleanup.h>

#include "a11/flow/interactive.h"
#include "a11/flow/internal/runtime_monitor.h"

namespace a11::flow {
namespace {

absl::Status Event(const std::shared_ptr<nodes::AsyncNode>& output,
                   uint64_t sequence, std::string_view kind,
                   std::string_view name, std::string text,
                   const absl::Status& status = {}) {
  static const auto codecs =
      std::make_shared<data::SerializationRegistry>(true);
  nlohmann::json value{{"sequence", sequence},
                       {"kind", kind},
                       {"name", name},
                       {"text", std::move(text)},
                       {"code", static_cast<int>(status.code())},
                       {"message", std::string(status.message())}};
  return output
      ->PutChunk(data::MakeChunkObject(
          std::move(value), "object", std::string(data::kJsonMimetype), codecs))
      .Await()
      .status();
}

}  // namespace

actions::ActionSchema InteractiveActionSchema() {
  actions::ActionSchema schema;
  schema.name = "flow-interactive";
  schema.description =
      "Execute Flow submissions in a persistent lexical closure. Each source "
      "chunk executes once; assignments and running actions remain available "
      "to later submissions. Rebinding changes future references. Close the "
      "source stream or cancel this action to release the closure. Start a new "
      "action to reset it.";
  actions::ActionPortSchema source;
  source.name = "source";
  source.type = "string";
  source.unary = false;
  source.required = true;
  source.description =
      "One Flow submission per string chunk: statements, a bare expression, "
      "or flow/struct declarations. Submissions are admitted in stream order; "
      "pending actions and explicit waits do not block later submissions. "
      "Syntax errors leave the closure unchanged.";
  schema.inputs.emplace(source.name, std::move(source));
  actions::ActionPortSchema events;
  events.name = "events";
  events.type = "object";
  events.unary = false;
  events.description =
      "Accepted cells, bound values, diagnostics and completion. sequence is "
      "the 1-based source chunk index. Events for pending cells can "
      "interleave; "
      "kind is accepted, binding, value, error or done. code uses canonical "
      "Abseil status codes. name identifies a binding, and text is its display "
      "representation. A cell error does not close this action.";
  events.json_schema =
      R"({"type":"object","title":"InteractiveEvent","properties":{"sequence":{"type":"integer","minimum":1},"kind":{"type":"string","enum":["accepted","binding","value","error","done"]},"name":{"type":"string"},"text":{"type":"string"},"code":{"type":"integer","minimum":0,"maximum":16},"message":{"type":"string"}},"required":["sequence","kind","name","text","code","message"]})";
  schema.outputs.emplace(events.name, std::move(events));
  return schema;
}

actions::ActionHandler MakeInteractiveActionHandler(RunOptions options,
                                                    InteractiveLimits limits,
                                                    ModuleEnvironment modules) {
  return actions::MakeAsyncActionHandler(
      [options = std::move(options), limits,
       modules = std::move(modules)](const auto& action) -> absl::Status {
        ABSL_ASSIGN_OR_RETURN(auto input, action->GetInput("source"));
        ABSL_ASSIGN_OR_RETURN(auto output, action->GetOutput("events"));
        ABSL_ASSIGN_OR_RETURN(auto made, InteractiveSession::Create(
                                             action, options, limits, modules));
        const auto console =
            std::shared_ptr<InteractiveSession>(std::move(made));
        ABSL_RETURN_IF_ERROR(action->SetOnCancelled([input](const auto&) {
          input->CancelReader();
          return absl::OkStatus();
        }));
        internal::Monitor monitor;
        internal::Group completions(monitor);
        const absl::Cleanup reset = [&] {
          console->Reset();
        };
        uint64_t sequence = 0;
        while (!action->Cancelled()) {
          ABSL_ASSIGN_OR_RETURN(auto chunk, input->NextChunk().Await());
          if (!chunk.has_value() || chunk->IsNull()) {
            break;
          }
          ++sequence;
          const auto source = NativeHostBridge()->FromChunk(*chunk);
          if (!source.ok() || source->kind() != Value::Kind::kString) {
            const auto status =
                source.ok() ? absl::InvalidArgumentError(
                                  "A console submission must be a string.")
                            : source.status();
            ABSL_RETURN_IF_ERROR(
                Event(output, sequence, "error", "", "", status));
            continue;
          }
          auto submission = console->Submit(
              source->text(), absl::StrCat("<console:", sequence, ">"));
          if (!submission.ok()) {
            ABSL_RETURN_IF_ERROR(
                Event(output, sequence, "error", "", "", submission.status()));
            continue;
          }
          ABSL_RETURN_IF_ERROR(Event(output, sequence, "accepted", "", ""));
          for (const auto& binding : submission->bindings) {
            if (binding.name != "__console_result") {
              ABSL_RETURN_IF_ERROR(
                  Event(output, sequence, "binding", binding.name,
                        binding.kind == SymbolKind::kCall    ? "action started"
                        : binding.kind == SymbolKind::kValue ? "value"
                                                             : "stream"));
            }
          }
          completions.Spawn([console, output, input, sequence,
                             cell = submission->sequence]() -> absl::Status {
            const auto result = console->Await(cell);
            if (result.ok()) {
              for (const auto& value : *result) {
                const auto emitted =
                    Event(output, sequence, "value",
                          value.name == "__console_result" ? "" : value.name,
                          AsText(value.value));
                if (!emitted.ok()) {
                  input->CancelReader();
                  return emitted;
                }
              }
            }
            const auto emitted =
                Event(output, sequence, result.ok() ? "done" : "error", "", "",
                      result.status());
            if (!emitted.ok()) {
              input->CancelReader();
            }
            return emitted;
          });
        }
        console->Reset();
        ABSL_RETURN_IF_ERROR(completions.Join());
        return output->Finalize().Await().status();
      });
}

absl::Status RegisterInteractiveAction(
    actions::ActionRegistry* absl_nonnull registry, RunOptions options,
    InteractiveLimits limits, ModuleEnvironment modules) {
  auto schema = InteractiveActionSchema();
  return registry->Register(
      schema.name, schema,
      MakeInteractiveActionHandler(std::move(options), limits,
                                   std::move(modules)));
}

}  // namespace a11::flow
