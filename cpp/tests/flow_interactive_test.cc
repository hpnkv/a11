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

#include <atomic>
#include <memory>

#include <absl/cleanup/cleanup.h>
#include <gtest/gtest.h>

#include "a11/actions/registry.h"
#include "a11/flow/interactive.h"
#include "a11/nodes/async_node.h"

namespace a11::flow {
namespace {

struct Fixture {
  std::shared_ptr<actions::ActionRegistry> registry =
      std::make_shared<actions::ActionRegistry>();
  std::atomic<int> started = 0, finished = 0;
  std::shared_ptr<actions::Action> owner;

  absl::Status Initialize() {
    actions::ActionSchema echo;
    echo.name = "echo";
    echo.inputs.emplace(
        "request", actions::ActionPortSchema{
                       .name = "request", .type = "string", .unary = false});
    echo.outputs.emplace(
        "response", actions::ActionPortSchema{
                        .name = "response", .type = "string", .unary = false});
    ABSL_RETURN_IF_ERROR(registry->Register(
        echo.name, echo,
        actions::MakeAsyncActionHandler(
            [this](const auto& action) -> absl::Status {
              ++started;
              const absl::Cleanup done = [this] {
                ++finished;
              };
              ABSL_ASSIGN_OR_RETURN(auto input, action->GetInput("request"));
              ABSL_ASSIGN_OR_RETURN(auto output, action->GetOutput("response"));
              while (true) {
                ABSL_ASSIGN_OR_RETURN(auto chunk, input->NextChunk().Await());
                if (!chunk.has_value() || chunk->IsNull()) {
                  break;
                }
                ABSL_RETURN_IF_ERROR(
                    output->PutChunk(*std::move(chunk)).Await().status());
              }
              return output->Finalize().Await().status();
            })));
    actions::ActionSchema schema;
    schema.name = "interactive-test";
    ABSL_ASSIGN_OR_RETURN(
        owner, actions::Action::Create(schema, {}, {}, nullptr, nullptr,
                                       nullptr, registry));
    return absl::OkStatus();
  }

  static absl::StatusOr<std::vector<InteractiveValue>> Execute(
      InteractiveSession* console, std::string source) {
    ABSL_ASSIGN_OR_RETURN(auto submission, console->Submit(std::move(source)));
    return console->Await(submission.sequence);
  }
};

ModuleEnvironment HostEnvironment() {
  ModuleEnvironment modules;
  modules.sources.emplace("host", R"(
    declare flow echo {
      in request: string stream
      out response: string stream
    }
    mod tools exported { export echo as reflect }
  )");
  modules.imports.emplace("host", "host");
  return modules;
}

TEST(FlowInteractive, HostModulesStreamDirectlyAcrossSubmissionsAndReset) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  auto console = InteractiveSession::Create(
      fixture.owner, RunOptions{}, InteractiveLimits{}, HostEnvironment());
  ASSERT_TRUE(console.ok()) << console.status();
  for (int round = 0; round < 2; ++round) {
    ASSERT_TRUE(
        Fixture::Execute(&*console, "job = run host::tools::reflect()").ok());
    ASSERT_TRUE(Fixture::Execute(&*console, "\"hello\" -> job.request").ok());
    ASSERT_TRUE(Fixture::Execute(&*console, "close job.request").ok());
    auto result = Fixture::Execute(&*console, "job.response | collect");
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(AsText(result->front().value), "[\"hello\"]");
    const auto private_call = console->Submit("job = run echo()");
    EXPECT_TRUE(absl::IsInvalidArgument(private_call.status()));
    EXPECT_NE(private_call.status().message().find("exported callable"),
              std::string_view::npos);
    console->Reset();
  }
  ASSERT_TRUE(
      Fixture::Execute(&*console, "idle = run host::tools::reflect()").ok());
  ASSERT_TRUE(Fixture::Execute(&*console, "\"waiting\" -> idle.request").ok());
  console->Reset();
  EXPECT_EQ(fixture.started, 3);
  EXPECT_EQ(fixture.finished, 3);
}

TEST(FlowInteractive, LocalDefinitionsDoNotCaptureHostAliases) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  auto console = InteractiveSession::Create(
      fixture.owner, RunOptions{}, InteractiveLimits{}, HostEnvironment());
  ASSERT_TRUE(console.ok()) << console.status();
  auto defined = Fixture::Execute(
      &*console, "flow reflect {\nout value: integer\n7 -> value\n}");
  ASSERT_TRUE(defined.ok()) << defined.status();
  ASSERT_TRUE(Fixture::Execute(&*console, "job = run reflect()").ok());
  auto result = Fixture::Execute(&*console, "take job.value");
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(AsText(result->front().value), "7");
  EXPECT_EQ(fixture.started, 0);
  ASSERT_TRUE(
      Fixture::Execute(&*console, "host_job = run host::tools::reflect()")
          .ok());
  ASSERT_TRUE(Fixture::Execute(&*console, "\"host\" -> host_job.request").ok());
  ASSERT_TRUE(Fixture::Execute(&*console, "close host_job.request").ok());
  auto echoed = Fixture::Execute(&*console, "host_job.response | collect");
  ASSERT_TRUE(echoed.ok()) << echoed.status();
  EXPECT_EQ(AsText(echoed->front().value), "[\"host\"]");
  EXPECT_EQ(fixture.started, 1);
}

TEST(FlowInteractive, HostModulesSurviveRecreationAndValidateConfiguration) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  for (int round = 0; round < 2; ++round) {
    auto console = InteractiveSession::Create(
        fixture.owner, RunOptions{}, InteractiveLimits{}, HostEnvironment());
    ASSERT_TRUE(console.ok()) << console.status();
    ASSERT_TRUE(
        Fixture::Execute(&*console, "job = run host::tools::reflect()").ok());
    ASSERT_TRUE(Fixture::Execute(&*console, "close job.request").ok());
    ASSERT_TRUE(Fixture::Execute(&*console, "job.response | collect").ok());
  }
  auto missing = HostEnvironment();
  missing.sources.clear();
  EXPECT_FALSE(InteractiveSession::Create(fixture.owner, RunOptions{},
                                          InteractiveLimits{}, missing)
                   .ok());
  auto invalid = HostEnvironment();
  invalid.imports.emplace("bad alias", "host");
  EXPECT_FALSE(InteractiveSession::Create(fixture.owner, RunOptions{},
                                          InteractiveLimits{}, invalid)
                   .ok());
}

TEST(FlowInteractive, ValuesRebindAndSyntaxErrorsDoNotReplayPreviousCells) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  auto console = InteractiveSession::Create(fixture.owner);
  ASSERT_TRUE(console.ok()) << console.status();
  auto first = Fixture::Execute(&*console, "answer = 21");
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_EQ(first->size(), 1);
  EXPECT_EQ(AsText(first->front().value), "21");
  auto next = Fixture::Execute(&*console, "answer = answer * 2");
  ASSERT_TRUE(next.ok()) << next.status();
  EXPECT_EQ(AsText(next->front().value), "42");
  EXPECT_FALSE(console->Submit("broken = run").ok());
  auto expression = Fixture::Execute(&*console, "answer + 1");
  ASSERT_TRUE(expression.ok()) << expression.status();
  ASSERT_EQ(expression->size(), 1);
  EXPECT_EQ(AsText(expression->front().value), "43");
  console->Reset();
  EXPECT_FALSE(console->Submit("answer + 1").ok());
  EXPECT_TRUE(Fixture::Execute(&*console, "answer = 1").ok());
}

TEST(FlowInteractive, RebindingAtTheNameLimitDoesNotAllocateAnotherBinding) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  auto console = InteractiveSession::Create(
      fixture.owner, RunOptions{}, InteractiveLimits{.max_bindings = 1});
  ASSERT_TRUE(console.ok()) << console.status();
  auto first = console->Submit("answer = 21");
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_EQ(first->bindings.size(), 1);
  EXPECT_EQ(first->bindings.front().name, "answer");
  auto rebound = Fixture::Execute(&*console, "answer = answer * 2");
  ASSERT_TRUE(rebound.ok()) << rebound.status();
  EXPECT_EQ(AsText(rebound->front().value), "42");
  const auto rejected = console->Submit("another = 7");
  EXPECT_TRUE(absl::IsResourceExhausted(rejected.status()));
  auto existing = Fixture::Execute(&*console, "answer = answer + 1");
  ASSERT_TRUE(existing.ok()) << existing.status();
  EXPECT_EQ(AsText(existing->front().value), "43");
}

TEST(FlowInteractive, RunningActionsAcceptLaterStatementsAndKeepOldBindings) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  auto console = InteractiveSession::Create(fixture.owner);
  ASSERT_TRUE(console.ok()) << console.status();
  auto launch = Fixture::Execute(&*console, "job = run echo()");
  ASSERT_TRUE(launch.ok()) << launch.status();
  ASSERT_TRUE(Fixture::Execute(&*console, "\"one\" -> job.request").ok());
  ASSERT_TRUE(Fixture::Execute(&*console, "old_output = job.response").ok());
  ASSERT_TRUE(Fixture::Execute(&*console, "\"two\" -> job.request").ok());
  auto closed = Fixture::Execute(&*console, "close job.request");
  ASSERT_TRUE(closed.ok()) << closed.status();
  auto new_job = Fixture::Execute(&*console, "job = run echo()");
  ASSERT_TRUE(new_job.ok()) << new_job.status();
  ASSERT_TRUE(Fixture::Execute(&*console, "\"new\" -> job.request").ok());
  ASSERT_TRUE(Fixture::Execute(&*console, "close job.request").ok());
  auto old = Fixture::Execute(&*console, "old_output | collect");
  ASSERT_TRUE(old.ok()) << old.status();
  ASSERT_EQ(old->size(), 1);
  EXPECT_EQ(AsText(old->front().value), "[\"one\", \"two\"]");
  auto current = Fixture::Execute(&*console, "job.response | collect");
  ASSERT_TRUE(current.ok()) << current.status();
  EXPECT_EQ(AsText(current->front().value), "[\"new\"]");
  EXPECT_EQ(fixture.started, 2);
  console->Reset();
  EXPECT_EQ(fixture.finished, 2);
}

TEST(FlowInteractive, DefinitionsPersistAndResetCancelsIdleActions) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  auto console = InteractiveSession::Create(fixture.owner);
  ASSERT_TRUE(console.ok()) << console.status();
  auto definition = Fixture::Execute(
      &*console,
      "flow double { in x: integer required\n out y: integer\n x * 2 -> y }");
  ASSERT_TRUE(definition.ok()) << definition.status();
  auto first = Fixture::Execute(&*console, "result = run double(x: 7)");
  ASSERT_TRUE(first.ok()) << first.status();
  auto value = Fixture::Execute(&*console, "take result.y");
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_EQ(AsText(value->front().value), "14");
  ASSERT_TRUE(Fixture::Execute(&*console, "job = run echo()").ok());
  ASSERT_TRUE(Fixture::Execute(&*console, "\"pending\" -> job.request").ok());
  EXPECT_EQ(fixture.started, 1);
  EXPECT_EQ(fixture.finished, 0);
  console->Reset();
  EXPECT_EQ(fixture.finished, 1);
  EXPECT_TRUE(Fixture::Execute(&*console, "result = 3").ok());
  EXPECT_FALSE(console->Submit("job = run double(x: 1)").ok());
}

TEST(FlowInteractive, OpaqueSchemaPortsSurviveForLaterSubmissions) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  actions::ActionSchema schema;
  schema.name = "opaque";
  schema.outputs.emplace(
      "result",
      actions::ActionPortSchema{
          .name = "result",
          .type = "object",
          .unary = true,
          .json_schema =
              R"({"type":"object","properties":{"value":{"anyOf":[{"type":"integer"},{"type":"null"}]}}})"});
  ASSERT_FALSE(DeclareAction(schema).diagnostics.empty());
  ASSERT_TRUE(
      fixture.registry
          ->Register(
              schema.name, schema,
              actions::MakeAsyncActionHandler(
                  [](const auto& action) -> absl::Status {
                    ABSL_RETURN_IF_ERROR(action->ClearOutputsAfterRun());
                    ABSL_ASSIGN_OR_RETURN(auto output,
                                          action->GetOutput("result"));
                    ABSL_ASSIGN_OR_RETURN(
                        auto chunk,
                        NativeHostBridge()->ToChunk(
                            Value::Object({{"value", Value::Integer(7)}}), {}));
                    ABSL_RETURN_IF_ERROR(
                        output->PutChunk(std::move(chunk)).Await().status());
                    return output->Finalize().Await().status();
                  }))
          .ok());
  auto console = InteractiveSession::Create(fixture.owner);
  ASSERT_TRUE(console.ok()) << console.status();
  ASSERT_TRUE(Fixture::Execute(&*console, "job = run opaque()").ok());
  auto result = Fixture::Execute(&*console, "take job.result");
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_EQ(result->size(), 1);
  EXPECT_EQ(AsText(result->front().value), "{\"value\": 7}");
}

TEST(FlowInteractive, StreamingActionExposesPersistentCellsAndDiagnostics) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  ASSERT_TRUE(RegisterInteractiveAction(fixture.registry.get()).ok());
  const auto schema = fixture.registry->GetSchema("flow-interactive");
  ASSERT_TRUE(schema.ok());
  EXPECT_TRUE(schema->Validate().ok());
  auto made = fixture.registry->MakeAction("flow-interactive");
  ASSERT_TRUE(made.ok());
  const auto action = *made;
  const absl::Cleanup cancel = [&] {
    action->Cancel().IgnoreError();
  };
  auto input = action->GetInput("source");
  auto output = action->GetOutput("events");
  ASSERT_TRUE(input.ok());
  ASSERT_TRUE(output.ok());
  ASSERT_TRUE(action->Run().ok());
  const auto put = [&](std::string source) {
    auto chunk =
        NativeHostBridge()->ToChunk(Value::String(std::move(source)), {});
    EXPECT_TRUE(chunk.ok());
    return chunk.ok() ? (*input)->PutChunk(*std::move(chunk)).Await().status()
                      : chunk.status();
  };
  const auto read = [&](std::string_view kind,
                        uint64_t sequence) -> absl::StatusOr<nlohmann::json> {
    for (int i = 0; i < 32; ++i) {
      ABSL_ASSIGN_OR_RETURN(auto chunk,
                            (*output)->NextChunk(absl::Seconds(2)).Await());
      if (!chunk.has_value()) {
        return absl::OutOfRangeError(
            "Console ended before the expected event.");
      }
      ABSL_ASSIGN_OR_RETURN(auto event, data::GlobalSerializationRegistry()
                                            .FromChunk<nlohmann::json>(*chunk));
      if (event.at("kind").is_string() &&
          event.at("kind").get_ref<const std::string&>() == kind &&
          event.at("sequence") == sequence) {
        return event;
      }
    }
    return absl::ResourceExhaustedError("Unexpected console event count.");
  };
  ASSERT_TRUE(put("answer = 21").ok());
  auto value = read("value", 1);
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_EQ(value->at("text"), "21");
  ASSERT_TRUE(read("done", 1).ok());
  ASSERT_TRUE(put("not valid Flow !!!").ok());
  EXPECT_TRUE(read("error", 2).ok());
  ASSERT_TRUE(put("answer * 2").ok());
  value = read("value", 3);
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_EQ(value->at("text"), "42");
  EXPECT_TRUE(read("done", 3).ok());
  ASSERT_TRUE((*input)->Finalize().Await().ok());
  EXPECT_TRUE(action->Wait(absl::Seconds(2)).Await().ok());
}

TEST(FlowInteractive, NodeClosureAndErrorsDoNotPoisonOtherCells) {
  Fixture fixture;
  ASSERT_TRUE(fixture.Initialize().ok());
  auto console = InteractiveSession::Create(fixture.owner);
  ASSERT_TRUE(console.ok()) << console.status();
  auto initial = Fixture::Execute(&*console, "n = node()");
  ASSERT_TRUE(initial.ok()) << initial.status();
  auto pending = console->Submit("wait n");
  ASSERT_TRUE(pending.ok()) << pending.status();
  ASSERT_TRUE(Fixture::Execute(&*console, "5 -> n").ok());
  auto closed = Fixture::Execute(&*console, "close n");
  ASSERT_TRUE(closed.ok()) << closed.status();
  EXPECT_TRUE(console->Await(pending->sequence).ok());
  auto failed = Fixture::Execute(&*console, "fail not_found \"expected\"");
  EXPECT_FALSE(failed.ok());
  EXPECT_TRUE(Fixture::Execute(&*console, "answer = 12").ok());
  auto values = Fixture::Execute(&*console, "answer + 1");
  ASSERT_TRUE(values.ok()) << values.status();
  EXPECT_EQ(AsText(values->front().value), "13");
}

}  // namespace
}  // namespace a11::flow
