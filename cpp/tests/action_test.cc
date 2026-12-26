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

#include "a11/actions/action.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>

#include <absl/base/nullability.h>
#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/actions/authorization.h"
#include "a11/actions/reference_mirror.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/semaphore.h"
#include "a11/data/types.h"
#include "a11/net/in_process_wire_stream.h"
#include "a11/net/wire_stream.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/service/session.h"
#include "thread/fiber.h"

namespace a11::actions {
namespace {

ActionSchema EchoSchema() {
  ActionSchema schema{
      .name = "echo",
      .inputs = {{"input",
                  ActionPortSchema{.name = "input",
                                   .type = "application/octet-stream"}}},
      .outputs = {{"output",
                   ActionPortSchema{.name = "output",
                                    .type = "application/octet-stream"}}},
  };
  return schema;
}

ActionHandler EchoHandler() {
  return [](std::shared_ptr<Action> action) {
    return a11::SubmitTask([action = std::move(action)]() -> absl::Status {
      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> input =
          action->GetInput("input");
      if (!input.ok()) {
        return input.status();
      }
      absl::StatusOr<std::optional<data::Chunk>> chunk =
          (*input)->NextChunk().Await();
      if (!chunk.ok()) {
        return chunk.status();
      }
      if (!chunk->has_value()) {
        return absl::FailedPreconditionError("echo input ended early");
      }
      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> output =
          action->GetOutput("output");
      if (!output.ok()) {
        return output.status();
      }
      return (*output)
          ->PutChunk(std::move(**chunk), std::nullopt, true)
          .Await()
          .status();
    });
  };
}

ActionSchema EmptySchema(std::string name) {
  return ActionSchema{.name = std::move(name)};
}

std::shared_ptr<service::Session> SessionWithOneActionSlot() {
  service::SessionOptions options;
  options.max_concurrent_root_actions = 1;
  options.no_stream_timeout = absl::InfiniteDuration();
  return *service::Session::CreateShared("limited", {}, {}, {}, options);
}

TEST(ActionLimiterTest, TryAcquireReportsImmediateCapacity) {
  auto limiter = *ActionLimiter::Create(1);
  EXPECT_TRUE(limiter->TryAcquire());
  EXPECT_FALSE(limiter->TryAcquire());
  limiter->Release();
  EXPECT_TRUE(limiter->TryAcquire());
  limiter->Release();
  // Releasing when no legacy slot is held remains a safe no-op.
  limiter->Release();
}

TEST(ActionLimiterTest, RejectsZeroCapacityAndSupportsPermitsAndCancellation) {
  EXPECT_TRUE(absl::IsInvalidArgument(ActionLimiter::Create(0).status()));

  auto limiter = *ActionLimiter::Create(1);
  ASSERT_NE(limiter->semaphore(), nullptr);
  EXPECT_EQ(limiter->semaphore()->Capacity(), 1u);

  std::optional<a11::Semaphore::Permit> held = limiter->TryAcquirePermit();
  ASSERT_TRUE(held.has_value());
  EXPECT_FALSE(limiter->TryAcquire());
  EXPECT_FALSE(limiter->TryAcquirePermit().has_value());

  // AcquirePermit honors CancellationToken with its exact status reason.
  a11::CancellationSource cancel_source;
  a11::Task token_wait =
      a11::SubmitTask([limiter, token = cancel_source.Token()] {
        return limiter->AcquirePermit(absl::InfiniteFuture(), token).status();
      });
  thread::SleepFor(absl::Milliseconds(10));
  ASSERT_FALSE(token_wait.IsReady());
  cancel_source.RequestCancel(absl::AbortedError("caller cancelled"));
  const absl::Status token_status =
      token_wait.Await(absl::Now() + absl::Seconds(2)).status();
  EXPECT_EQ(token_status.code(), absl::StatusCode::kAborted);
  EXPECT_EQ(token_status.message(), "caller cancelled");

  // Legacy Acquire honors fiber cancellation.
  a11::Task fiber_wait =
      a11::SubmitTask([limiter] { return limiter->Acquire(); });
  thread::SleepFor(absl::Milliseconds(10));
  ASSERT_FALSE(fiber_wait.IsReady());
  ASSERT_TRUE(fiber_wait.Cancel().ok());
  EXPECT_TRUE(absl::IsCancelled(
      fiber_wait.Await(absl::Now() + absl::Seconds(2)).status()));

  // Releasing the RAII permit unblocks a parked legacy Acquire().
  a11::Task acquired = a11::SubmitTask([limiter]() -> absl::Status {
    ABSL_RETURN_IF_ERROR(limiter->Acquire());
    limiter->Release();
    return absl::OkStatus();
  });
  thread::SleepFor(absl::Milliseconds(10));
  ASSERT_FALSE(acquired.IsReady());
  held->Release();
  EXPECT_TRUE(acquired.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_EQ(limiter->semaphore()->Available(), 1u);
}

TEST(ActionTest, NestedActionsDoNotForwardAuthorizationReferences) {
  auto parent = *Action::Create(EmptySchema("parent"));
  ASSERT_TRUE(parent->SetHeader("x-a11-auth", "proof").ok());
  ASSERT_TRUE(parent->SetHeader("x-a11-auth-ref", "connection-local").ok());
  ASSERT_TRUE(parent->SetHeader("x-a11-trace", "trace").ok());

  auto child = *parent->MakeNested(EmptySchema("child"));
  EXPECT_EQ(*child->GetHeader("x-a11-auth"),
            std::optional<data::Bytes>("proof"));
  EXPECT_EQ(*child->GetHeader("x-a11-trace"),
            std::optional<data::Bytes>("trace"));
  EXPECT_EQ(*child->GetHeader("x-a11-auth-ref"), std::nullopt);
}

TEST(ActionTest, StandaloneNestedActionsShareTheRootLimiter) {
  auto parent = *Action::Create(EmptySchema("parent"), "parent", {}, nullptr,
                                nullptr, nullptr, nullptr, 1);
  auto gate = std::make_shared<a11::Promise<a11::Unit>>();
  std::atomic<int> second_starts{0};
  auto first = *parent->MakeNested(EmptySchema("first"));
  auto second = *parent->MakeNested(EmptySchema("second"));
  ASSERT_TRUE(first
                  ->BindHandler([gate](std::shared_ptr<Action>) {
                    return gate->future();
                  })
                  .ok());
  ASSERT_TRUE(second
                  ->BindHandler([&second_starts](std::shared_ptr<Action>) {
                    ++second_starts;
                    return a11::ReadyTask();
                  })
                  .ok());

  ASSERT_TRUE(first->Run().ok());
  ASSERT_TRUE(second->Run().ok());
  EXPECT_EQ(second_starts.load(), 0);
  ASSERT_TRUE(gate->SetValue(a11::Unit{}).ok());
  EXPECT_TRUE(first->Wait(absl::Seconds(5)).Await().ok());
  EXPECT_TRUE(second->Wait(absl::Seconds(5)).Await().ok());
  EXPECT_EQ(second_starts.load(), 1);
}

TEST(ActionTest, PortIdsUseDefaultsUntilExplicitlyRemapped) {
  auto action = *Action::Create(EchoSchema(), "original");
  EXPECT_TRUE(action->GetActionMessage().inputs.empty());
  ASSERT_TRUE(action->GetInput("input", false).ok());
  data::ActionMessage message = action->GetActionMessage();
  ASSERT_EQ(message.inputs.size(), 1);
  ASSERT_EQ(message.outputs.size(), 1);
  EXPECT_EQ(message.inputs.front().id, "original#input");
  EXPECT_EQ(message.outputs.front().id, "original#output");
  EXPECT_EQ(
      *(*action->GetOutput(std::string(kActionLogOutput), false))->GetId(),
      "original#__log__");

  message.inputs.front().id = "remote-input";
  message.outputs.front().id = "remote-output";
  ASSERT_TRUE(action->MapPortsFromMessage(message).ok());
  EXPECT_EQ(action->GetActionMessage().inputs.front().id, "remote-input");
  EXPECT_EQ(*(*action->GetInput("input", false))->GetId(), "remote-input");
  EXPECT_EQ(*(*action->GetOutput("output", false))->GetId(), "remote-output");

  ASSERT_TRUE(action->SetId("renamed").ok());
  EXPECT_EQ(action->GetActionMessage().inputs.front().id, "renamed#input");
  EXPECT_EQ(action->GetActionMessage().outputs.front().id, "renamed#output");
}

TEST(ActionTest, FailedCallCanRetry) {
  auto action = *Action::Create(EmptySchema("caller"));
  EXPECT_EQ(action->Call({}).Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
  EXPECT_FALSE(action->GetDispatchStatus().has_value());
  EXPECT_EQ(action->Call({}).Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
}

TEST(ActionTest, UncontendedSessionHandlerStartsWithoutAFiber) {
  (void)thread::Fiber::Current();
  auto session = SessionWithOneActionSlot();
  auto completion = std::make_shared<a11::Promise<a11::Unit>>();
  std::atomic<int> starts{0};
  auto action = *Action::Create(
      EmptySchema("hold"), "uncontended",
      [completion, &starts](std::shared_ptr<Action>) {
        ++starts;
        return completion->future();
      },
      nullptr, nullptr, session);

  const size_t created = thread::internal::CreatedFiberCountForTesting();
  ASSERT_TRUE(action->Run().ok());
  EXPECT_EQ(starts, 1);
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created);

  ASSERT_TRUE(completion->SetValue(a11::Unit{}).ok());
  EXPECT_TRUE(action->Wait(absl::Seconds(5)).Await().ok());
}

TEST(ActionTest, SaturatedSessionLimiterRetainsTheFiberPath) {
  (void)thread::Fiber::Current();
  auto session = SessionWithOneActionSlot();
  auto first_completion = std::make_shared<a11::Promise<a11::Unit>>();
  auto second_completion = std::make_shared<a11::Promise<a11::Unit>>();
  std::atomic<int> starts{0};
  auto first = *Action::Create(
      EmptySchema("hold"), "first",
      [first_completion, &starts](std::shared_ptr<Action>) {
        ++starts;
        return first_completion->future();
      },
      nullptr, nullptr, session);
  auto second = *Action::Create(
      EmptySchema("hold"), "second",
      [second_completion, &starts](std::shared_ptr<Action>) {
        ++starts;
        return second_completion->future();
      },
      nullptr, nullptr, session);

  ASSERT_TRUE(first->Run().ok());
  const size_t created = thread::internal::CreatedFiberCountForTesting();
  ASSERT_TRUE(second->Run().ok());
  EXPECT_EQ(starts, 1);
  EXPECT_GT(thread::internal::CreatedFiberCountForTesting(), created);

  ASSERT_TRUE(first_completion->SetValue(a11::Unit{}).ok());
  for (int attempt = 0; attempt < 100 && starts != 2; ++attempt) {
    absl::SleepFor(absl::Milliseconds(1));
  }
  ASSERT_EQ(starts, 2);
  ASSERT_TRUE(second_completion->SetValue(a11::Unit{}).ok());
  EXPECT_TRUE(first->Wait(absl::Seconds(5)).Await().ok());
  EXPECT_TRUE(second->Wait(absl::Seconds(5)).Await().ok());
}

TEST(ActionTest, CancellationReleasesFastPathLimiterCapacity) {
  auto session = SessionWithOneActionSlot();
  auto first_completion = std::make_shared<a11::Promise<a11::Unit>>();
  auto second_completion = std::make_shared<a11::Promise<a11::Unit>>();
  ASSERT_TRUE(first_completion->SetCancellationCallback([] {}).ok());
  std::atomic<int> starts{0};
  auto first = *Action::Create(
      EmptySchema("hold"), "cancelled",
      [first_completion, &starts](std::shared_ptr<Action>) {
        ++starts;
        return first_completion->future();
      },
      nullptr, nullptr, session);
  auto second = *Action::Create(
      EmptySchema("hold"), "after-cancel",
      [second_completion, &starts](std::shared_ptr<Action>) {
        ++starts;
        return second_completion->future();
      },
      nullptr, nullptr, session);

  ASSERT_TRUE(first->Run().ok());
  ASSERT_TRUE(first->Cancel().ok());
  ASSERT_TRUE(second->Run().ok());
  EXPECT_EQ(starts, 2);

  ASSERT_TRUE(first_completion->SetValue(a11::Unit{}).ok());
  ASSERT_TRUE(second_completion->SetValue(a11::Unit{}).ok());
  EXPECT_EQ(first->Wait(absl::Seconds(5)).Await().status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_TRUE(second->Wait(absl::Seconds(5)).Await().ok());
}

TEST(ActionTest, InputAutofillRetainsTheFiberPath) {
  (void)thread::Fiber::Current();
  auto completion = std::make_shared<a11::Promise<a11::Unit>>();
  ActionSchema schema = EmptySchema("autofill");
  schema.inputs.emplace("input",
                        ActionPortSchema{.name = "input",
                                         .type = "application/octet-stream",
                                         .autofills = {std::nullopt}});
  auto action = *Action::Create(
      std::move(schema), "autofill",
      [completion](std::shared_ptr<Action>) { return completion->future(); });

  const size_t created = thread::internal::CreatedFiberCountForTesting();
  ASSERT_TRUE(action->Run().ok());
  EXPECT_GT(thread::internal::CreatedFiberCountForTesting(), created);
  ASSERT_TRUE(completion->SetValue(a11::Unit{}).ok());
  EXPECT_TRUE(action->Wait(absl::Seconds(5)).Await().ok());
}

TEST(ActionTest, LocalRunStreamsDataAndPublishesStatus) {
  auto action = *Action::Create(EchoSchema(), "local", EchoHandler());
  auto input = *action->GetInput("input", false);
  ASSERT_EQ(*input->PutChunk(data::Chunk{.data = "hello"}, std::nullopt, true)
                 .Await(),
            0);
  ASSERT_TRUE(action->Run().ok());
  ASSERT_TRUE(action->Wait(absl::Seconds(5)).Await().ok());

  auto output = *action->GetOutput("output", false);
  auto value = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(value.ok()) << value.status();
  ASSERT_TRUE(value->has_value());
  EXPECT_EQ(value->value().data, "hello");
  EXPECT_TRUE(action->GetStatus().ok());

  auto status_node =
      *action->GetOutput(std::string(kActionStatusOutput), false);
  auto status_chunk =
      status_node->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(status_chunk.ok()) << status_chunk.status();
  ASSERT_TRUE(status_chunk->has_value());
  auto decoded = StatusFromChunk(**status_chunk);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_TRUE(decoded->ok());
}

TEST(ActionTest, RejectsAPortNameUsedInBothDirections) {
  // A port's node id is derived from the action id and the port name alone, so
  // an input and an output sharing a name are the *same node*: feeding the
  // input would establish an end the output then cannot write past.
  actions::ActionSchema schema;
  schema.name = "both-ways";
  schema.inputs.emplace(
      "body", actions::ActionPortSchema{.name = "body", .type = "text/plain"});
  schema.outputs.emplace(
      "body", actions::ActionPortSchema{.name = "body", .type = "text/plain"});
  const absl::Status status = schema.Validate();
  EXPECT_TRUE(absl::IsInvalidArgument(status)) << status;
  EXPECT_NE(status.message().find("both an input and an output"),
            std::string_view::npos)
      << status.message();

  // Either direction alone is fine.
  schema.outputs.erase("body");
  schema.outputs.emplace(
      "text", actions::ActionPortSchema{.name = "text", .type = "text/plain"});
  EXPECT_TRUE(schema.Validate().ok());
}

TEST(ActionTest, HandlerFailureAbortsUnfinishedOutput) {
  ActionHandler failing = [](std::shared_ptr<Action> action) {
    return a11::SubmitTask([action = std::move(action)]() -> absl::Status {
      auto output = action->GetOutput("output", false);
      if (!output.ok()) {
        return output.status();
      }
      return absl::DataLossError("handler failed");
    });
  };
  auto action = *Action::Create(EchoSchema(), "failure", failing);
  ASSERT_TRUE(action->Run().ok());
  EXPECT_EQ(action->Wait(absl::Seconds(5)).Await().status().code(),
            absl::StatusCode::kDataLoss);
  EXPECT_EQ(action->GetStatus().code(), absl::StatusCode::kDataLoss);
  auto output = *action->GetOutput("output", false);
  EXPECT_EQ(output->NextChunk().Await().status().code(),
            absl::StatusCode::kDataLoss);
}

TEST(ActionTest, AuthorizationEnvelopeAndActionHelpersAreNative) {
  const AuthorizationEnvelope envelope{.version = kAuthorizationVersion,
                                       .chain = {"header.payload.signature"}};
  const auto encoded = EncodeAuthorization(envelope);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  const auto decoded = DecodeAuthorization(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, envelope);

  const auto text = AuthorizationToText(envelope);
  ASSERT_TRUE(text.ok()) << text.status();
  EXPECT_EQ(*AuthorizationFromText(*text), envelope);

  auto action = *Action::Create(EchoSchema());
  ASSERT_TRUE(SetAuthorization(action, envelope).ok());
  const auto attached = GetAuthorization(*action);
  ASSERT_TRUE(attached.ok() && attached->has_value());
  EXPECT_EQ(**attached, envelope);

  const std::string reference(16, 'r');
  ASSERT_TRUE(SetAuthorizationReference(action, reference).ok());
  EXPECT_FALSE((*GetAuthorization(*action)).has_value());
  EXPECT_EQ(**GetAuthorizationReference(*action), reference);
  EXPECT_FALSE(action->GetHeader(kAuthorizationHeader)->has_value());

  auto session = *service::Session::CreateShared();
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(action->BindSession(session).ok());
  ASSERT_TRUE(action->BindStream(pair.first).ok());
  auto verified = std::make_shared<VerifiedAuthorization>();
  verified->envelope = envelope;
  verified->subject = "user-1";
  verified->subject_kind = "user";
  verified->actors = {"user-1"};
  verified->audience = "agent";
  verified->expires_at = absl::Now() + absl::Minutes(1);
  AuthorizationContextStore contexts;
  const auto installed = contexts.Install(action, verified);
  ASSERT_TRUE(installed.ok()) << installed.status();
  EXPECT_TRUE(installed->is_default);

  auto next =
      *Action::Create(EchoSchema(), "next", {}, nullptr, pair.first, session);
  const auto resolved = contexts.Resolve(next);
  ASSERT_TRUE(resolved.ok()) << resolved.status();
  EXPECT_EQ((*resolved)->subject, "user-1");
  auto child = *next->MakeNested(EchoSchema());
  EXPECT_EQ(child->GetVerifiedAuthorization()->subject, "user-1");

  auto registry = std::make_shared<ActionRegistry>();
  const auto installed_authorizer = InstallAuthorizer(
      registry,
      [verified](
          std::string_view raw) -> absl::StatusOr<VerifiedAuthorization> {
        ABSL_RETURN_IF_ERROR(DecodeAuthorization(raw).status());
        return *verified;
      });
  ASSERT_TRUE(installed_authorizer.ok()) << installed_authorizer.status();
  auto authorizing =
      *registry->MakeAction(kAuthorizeAction, "authorize",
                            session->GetNodeMap(), pair.first, session);
  ASSERT_TRUE(SetAuthorization(authorizing, envelope).ok());
  ASSERT_TRUE(authorizing->Run().ok());
  ASSERT_TRUE(authorizing->Wait(absl::Seconds(5)).Await().ok());
  auto result = *authorizing->GetOutput("output", false);
  auto response = result->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(response.ok() && response->has_value());
  EXPECT_NE(response->value().data.find("context_id"), std::string::npos);

  auto protected_action =
      *Action::Create(EchoSchema(), "protected", {}, session->GetNodeMap(),
                      pair.first, session);
  const auto protected_authorization =
      (*installed_authorizer)->Resolve(protected_action);
  ASSERT_TRUE(protected_authorization.ok()) << protected_authorization.status();
  EXPECT_EQ((*protected_authorization)->subject, "user-1");
}

TEST(ActionTest, CancellingAnUnacknowledgedCallCompletesDispatchWaiters) {
  auto pair = *net::InProcessWireStream::CreatePair();
  auto call = *Action::Create(EmptySchema("unacknowledged"), "cancel-dispatch",
                              {}, nullptr, pair.first);
  ASSERT_TRUE(call->Call().Await().ok());
  auto pending = call->WaitForDispatch();
  EXPECT_FALSE(pending.IsReady());
  ASSERT_TRUE(call->Cancel().ok());
  auto cancelled = pending.Await(absl::Now() + absl::Seconds(1));
  EXPECT_EQ(cancelled.status().code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(call->Wait(absl::ZeroDuration()).Await().status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_TRUE(pair.first->Abort(absl::CancelledError("Test finished")).ok());
  EXPECT_TRUE(pair.second->Abort(absl::CancelledError("Test finished")).ok());
}

TEST(ActionTest, CancellingAnAcceptedCallPreservesItsDispatchResult) {
  auto registry = std::make_shared<ActionRegistry>();
  auto release = std::make_shared<Promise<Unit>>();
  const auto schema = EmptySchema("hold-accepted");
  ASSERT_TRUE(registry
                  ->Register(schema.name, schema,
                             [release](std::shared_ptr<Action>) {
                               return release->future();
                             })
                  .ok());
  auto client = *service::Session::CreateShared();
  auto server =
      *service::Session::CreateShared({}, {}, {}, {}, {}, nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  const absl::Cleanup cleanup = [&] {
    release->SetValue(Unit{}).IgnoreError();
    client->Abort(absl::CancelledError("Test finished")).IgnoreError();
    server->Abort(absl::CancelledError("Test finished")).IgnoreError();
  };
  ASSERT_TRUE(
      client->AddStream(pair.first, service::StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(server->AddStream(pair.second, service::StreamMode::kAccept)
                  ->Await()
                  .ok());
  auto call = *Action::Create(schema, "accepted-cancel", {},
                              client->GetNodeMap(), pair.first, client);
  ASSERT_TRUE(call->Call().Await().ok());
  const auto accepted = call->WaitForDispatch(absl::Seconds(5)).Await();
  ASSERT_TRUE(accepted.ok()) << accepted.status();
  ASSERT_TRUE(accepted->ok());
  ASSERT_TRUE(call->Cancel().ok());
  const auto unchanged = call->WaitForDispatch(absl::ZeroDuration()).Await();
  ASSERT_TRUE(unchanged.ok()) << unchanged.status();
  EXPECT_TRUE(unchanged->ok());
  EXPECT_EQ(call->Wait(absl::ZeroDuration()).Await().status().code(),
            absl::StatusCode::kCancelled);
}

TEST(ActionTest, RemoteCallHasSymmetricInputOutputAndStatus) {
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(registry->Register("echo", EchoSchema(), EchoHandler()).ok());
  service::SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  auto client = *service::Session::CreateShared("client", {}, {}, {}, options);
  auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(
      client->AddStream(pair.first, service::StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(server->AddStream(pair.second, service::StreamMode::kAccept)
                  ->Await()
                  .ok());

  auto caller_registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(caller_registry->Register("echo", EchoSchema()).ok());
  auto call = *caller_registry->MakeAction("echo", "remote", nullptr,
                                           pair.first, client);
  ASSERT_TRUE(call->Call().Await().ok());
  auto input = *call->GetInput("input");
  ASSERT_TRUE(
      input->PutChunk(data::Chunk{.data = "over-wire"}, std::nullopt, true)
          .Await()
          .ok());
  ASSERT_TRUE(call->WaitForDispatch(absl::Seconds(5)).Await().ok());
  auto completion = call->Wait(absl::Seconds(5)).Await();
  ASSERT_TRUE(completion.ok()) << completion.status();
  auto output = *call->GetOutput("output", false);
  auto received = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(received->value().data, "over-wire");
}

TEST(ActionTest, RemoteReferenceReplaysEarlierAndLaterFragments) {
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(
      registry
          ->Register(
              "echo", EchoSchema(),
              [](std::shared_ptr<Action> action) {
                return a11::SubmitTask([action]() -> absl::Status {
                  ABSL_ASSIGN_OR_RETURN(
                      auto target_id,
                      Action::MakeNodeId(action->GetId(), "target"));
                  ABSL_ASSIGN_OR_RETURN(auto target,
                                        action->GetNode(target_id));
                  ABSL_ASSIGN_OR_RETURN(auto output,
                                        action->GetOutput("output"));
                  ABSL_RETURN_IF_ERROR(
                      target->PutChunk(data::Chunk{.data = "before"})
                          .Await()
                          .status());
                  ABSL_ASSIGN_OR_RETURN(auto reference, target->Ref());
                  ABSL_RETURN_IF_ERROR(
                      output->PutReference(reference).Await().status());
                  ABSL_RETURN_IF_ERROR(
                      output->WaitForBufferToDrain().Await().status());
                  ABSL_RETURN_IF_ERROR(
                      target->PutChunk(data::Chunk{.data = "after"})
                          .Await()
                          .status());
                  return target->Finalize({.wait = true}).Await().status();
                });
              })
          .ok());
  service::SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  auto client = *service::Session::CreateShared("client", {}, {}, {}, options);
  auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(
      client->AddStream(pair.first, service::StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(server->AddStream(pair.second, service::StreamMode::kAccept)
                  ->Await()
                  .ok());
  auto call =
      *Action::Create(EchoSchema(), "remote", {}, nullptr, pair.first, client);
  auto output = *call->GetOutput("output", false);
  ASSERT_TRUE(call->Call().Await().ok());
  auto input = *call->GetInput("input");
  ASSERT_TRUE(
      input->Finalize(data::Chunk{.data = "go"}, {.wait = true}).Await().ok());
  ASSERT_TRUE(call->Wait(absl::Seconds(5)).Await().ok());
  auto before = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(before.ok()) << before.status();
  ASSERT_TRUE(before->has_value());
  EXPECT_EQ((**before).data, "before");
  auto after = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(after.ok()) << after.status();
  ASSERT_TRUE(after->has_value());
  EXPECT_EQ((**after).data, "after");
  EXPECT_FALSE(output->NextChunk().Await()->has_value());
}

TEST(ActionTest, MirrorReuseChecksEachReferenceWithTheHostResolver) {
  auto backend =
      *nodes::NodeMap::CreateShared({}, data::StorageIdentity{.id = "secured"});
  auto target = *backend->Get("target");
  ASSERT_TRUE(target->Finalize(data::Chunk{.data = "value"}).Await().ok());
  auto host = *nodes::NodeMap::CreateShared();
  ASSERT_TRUE(host->SetStorageResolver(
                      [backend](data::StorageIdentity identity)
                          -> absl::StatusOr<std::shared_ptr<nodes::NodeMap>> {
                        if (!identity.credentials.has_value()) {
                          return absl::PermissionDeniedError("Access denied");
                        }
                        const auto token =
                            identity.credentials->fields.find("token");
                        if (token == identity.credentials->fields.end() ||
                            token->second != "ok") {
                          return absl::PermissionDeniedError("Access denied");
                        }
                        return backend;
                      })
                  .ok());
  auto pair = *net::InProcessWireStream::CreatePair();
  ReferenceMirrorRegistry mirrors(pair.first, {});
  data::NodeRef allowed{
      .id = "target",
      .storage = data::StorageIdentity{
          .id = "secured",
          .credentials = data::StorageCredentials{
              .scheme = "bearer", .fields = {{"token", "ok"}}}}};
  auto first = mirrors.Rewrite(allowed, host);
  ASSERT_TRUE(first.ok()) << first.status();
  allowed.storage->credentials->fields["token"] = "denied";
  auto second = mirrors.Rewrite(allowed, host);
  EXPECT_TRUE(absl::IsPermissionDenied(second.status()));
}

TEST(ActionTest, RemoteReferenceWindowsReuseOneMirror) {
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(
      registry
          ->Register("echo", EchoSchema(),
                     [](std::shared_ptr<Action> action) {
                       return a11::SubmitTask([action]() -> absl::Status {
                         ABSL_ASSIGN_OR_RETURN(
                             auto target_id,
                             Action::MakeNodeId(action->GetId(), "target"));
                         ABSL_ASSIGN_OR_RETURN(auto target,
                                               action->GetNode(target_id));
                         ABSL_ASSIGN_OR_RETURN(auto output,
                                               action->GetOutput("output"));
                         ABSL_RETURN_IF_ERROR(
                             target->PutChunk(data::Chunk{.data = "a"})
                                 .Await()
                                 .status());
                         ABSL_RETURN_IF_ERROR(
                             target->Finalize(data::Chunk{.data = "b"})
                                 .Await()
                                 .status());
                         ABSL_ASSIGN_OR_RETURN(auto first, target->Ref(0, 1));
                         ABSL_ASSIGN_OR_RETURN(auto second, target->Ref(1, 1));
                         ABSL_RETURN_IF_ERROR(
                             output->PutReference(first).Await().status());
                         return output->Finalize(second).Await().status();
                       });
                     })
          .ok());
  service::SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  auto client = *service::Session::CreateShared("client", {}, {}, {}, options);
  auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(
      client->AddStream(pair.first, service::StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(server->AddStream(pair.second, service::StreamMode::kAccept)
                  ->Await()
                  .ok());
  auto call =
      *Action::Create(EchoSchema(), "remote", {}, nullptr, pair.first, client);
  auto output = *call->GetOutput("output", false);
  ASSERT_TRUE(call->Call().Await().ok());
  auto input = *call->GetInput("input");
  ASSERT_TRUE(input->Finalize(data::Chunk{.data = "go"}).Await().ok());
  ASSERT_TRUE(call->Wait(absl::Seconds(5)).Await().ok());
  auto first = output->NextFragment().Await();
  auto second = output->NextFragment().Await();
  ASSERT_TRUE(first.ok() && second.ok());
  ASSERT_TRUE(first->has_value() && second->has_value());
  const auto* first_ref = std::get_if<data::NodeRef>(&(**first).data);
  const auto* second_ref = std::get_if<data::NodeRef>(&(**second).data);
  ASSERT_NE(first_ref, nullptr);
  ASSERT_NE(second_ref, nullptr);
  EXPECT_EQ(first_ref->id, second_ref->id);
  EXPECT_TRUE(first_ref->id.starts_with("a11_mirror_"));
  auto a = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  auto b = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(a.ok() && b.ok());
  ASSERT_TRUE(a->has_value() && b->has_value());
  EXPECT_EQ((**a).data, "a");
  EXPECT_EQ((**b).data, "b");
}

TEST(ActionTest, RemoteNestedReferencesStartDescendantMirrors) {
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(
      registry
          ->Register("echo", EchoSchema(),
                     [](std::shared_ptr<Action> action) {
                       return a11::SubmitTask([action]() -> absl::Status {
                         ABSL_ASSIGN_OR_RETURN(
                             auto leaf_id,
                             Action::MakeNodeId(action->GetId(), "leaf"));
                         ABSL_ASSIGN_OR_RETURN(
                             auto middle_id,
                             Action::MakeNodeId(action->GetId(), "middle"));
                         ABSL_ASSIGN_OR_RETURN(auto leaf,
                                               action->GetNode(leaf_id));
                         ABSL_ASSIGN_OR_RETURN(auto middle,
                                               action->GetNode(middle_id));
                         ABSL_ASSIGN_OR_RETURN(auto output,
                                               action->GetOutput("output"));
                         ABSL_RETURN_IF_ERROR(
                             leaf->Finalize(data::Chunk{.data = "inside"})
                                 .Await()
                                 .status());
                         ABSL_ASSIGN_OR_RETURN(auto leaf_ref, leaf->Ref());
                         ABSL_RETURN_IF_ERROR(
                             middle->Finalize(leaf_ref).Await().status());
                         ABSL_ASSIGN_OR_RETURN(auto middle_ref, middle->Ref());
                         return output->Finalize(middle_ref).Await().status();
                       });
                     })
          .ok());
  service::SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  auto client = *service::Session::CreateShared("client", {}, {}, {}, options);
  auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(
      client->AddStream(pair.first, service::StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(server->AddStream(pair.second, service::StreamMode::kAccept)
                  ->Await()
                  .ok());
  auto call =
      *Action::Create(EchoSchema(), "remote", {}, nullptr, pair.first, client);
  auto output = *call->GetOutput("output", false);
  ASSERT_TRUE(call->Call().Await().ok());
  auto input = *call->GetInput("input");
  ASSERT_TRUE(input->Finalize(data::Chunk{.data = "go"}).Await().ok());
  ASSERT_TRUE(call->Wait(absl::Seconds(5)).Await().ok());
  auto value = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(value.ok()) << value.status();
  ASSERT_TRUE(value->has_value());
  EXPECT_EQ((**value).data, "inside");
}

TEST(Action, CancellingAnUnstartedChildReleasesItsParentRegistration) {
  auto parent = Action::Create(EchoSchema());
  ASSERT_TRUE(parent.ok()) << parent.status();
  std::weak_ptr<Action> weak;
  {
    auto child = (*parent)->MakeNested(EchoSchema());
    ASSERT_TRUE(child.ok()) << child.status();
    weak = *child;
    ASSERT_TRUE((*child)->Cancel().ok());
    EXPECT_EQ((*child)->GetStatus().code(), absl::StatusCode::kCancelled);
  }
  EXPECT_TRUE(weak.expired());
}

TEST(ActionStreamsTest, ReferencesCrossUnawareActionsAndPrivateNodeMaps) {
  auto parent = *Action::Create(EmptySchema("parent"));
  auto references = *parent->GetStreamSourcesNode();
  ASSERT_TRUE(
      parent
          ->BindHandler([](std::shared_ptr<Action> action) {
            return a11::SubmitTask([action]() -> absl::Status {
              ABSL_ASSIGN_OR_RETURN(
                  auto middle,
                  action->MakeNested(EmptySchema("middle"), false));
              ABSL_RETURN_IF_ERROR(
                  middle->BindHandler([](std::shared_ptr<Action> middle) {
                    return a11::SubmitTask([middle]() -> absl::Status {
                      ABSL_ASSIGN_OR_RETURN(
                          auto child, middle->MakeNested(EmptySchema("child")));
                      ABSL_RETURN_IF_ERROR(
                          child->BindHandler([](std::shared_ptr<Action> child) {
                            return a11::SubmitTask([child]() -> absl::Status {
                              ABSL_ASSIGN_OR_RETURN(
                                  auto reference,
                                  child->RegisterStream(
                                      "progress",
                                      data::Chunk{
                                          .metadata =
                                              data::ChunkMetadata{
                                                  .mimetype =
                                                      "application/json"},
                                          .data = R"({"type":"test"})"},
                                      "producer"));
                              ABSL_ASSIGN_OR_RETURN(
                                  auto node, child->GetNode(reference.node.id));
                              return node
                                  ->PutChunk(data::Chunk{.data = "progress"})
                                  .Await()
                                  .status();
                            });
                          }));
                      return child->Run().status();
                    });
                  }));
              return middle->Run().status();
            });
          })
          .ok());
  ASSERT_TRUE(parent->Run().ok());
  ASSERT_TRUE(parent->Wait(absl::Seconds(5)).Await().ok());
  auto encoded = references->NextChunk().Await();
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  ASSERT_TRUE(encoded->has_value());
  auto reference = StreamReferenceFromChunk(**encoded);
  ASSERT_TRUE(reference.ok()) << reference.status();
  EXPECT_EQ(reference->producer_id, "producer");
  auto node = *parent->GetNode(reference->node.id);
  auto value = node->NextChunk().Await();
  ASSERT_TRUE(value.ok()) << value.status();
  ASSERT_TRUE(value->has_value());
  EXPECT_EQ((**value).data, "progress");
  EXPECT_FALSE(node->NextChunk().Await()->has_value());
  EXPECT_FALSE(references->NextChunk().Await()->has_value());
}

TEST(ActionStreamsTest, RemoteReferencesExposeReadableProducerNodes) {
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(
      registry
          ->Register(
              "producer", EmptySchema("producer"),
              [](std::shared_ptr<Action> action) {
                return a11::SubmitTask([action]() -> absl::Status {
                  ABSL_ASSIGN_OR_RETURN(
                      auto reference,
                      action->RegisterStream(
                          "usage",
                          data::Chunk{.metadata =
                                          data::ChunkMetadata{
                                              .mimetype = "application/json"},
                                      .data = R"({"type":"external_tool"})"},
                          "remote-producer"));
                  ABSL_ASSIGN_OR_RETURN(auto node,
                                        action->GetNode(reference.node.id));
                  return node->PutChunk(data::Chunk{.data = "usage"})
                      .Await()
                      .status();
                });
              })
          .ok());
  service::SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  auto client = *service::Session::CreateShared("client", {}, {}, {}, options);
  auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(
      client->AddStream(pair.first, service::StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(server->AddStream(pair.second, service::StreamMode::kAccept)
                  ->Await()
                  .ok());
  auto call = *Action::Create(EmptySchema("producer"), "remote", {}, nullptr,
                              pair.first, client);
  auto references = *call->GetStreamSourcesNode();
  ASSERT_TRUE(call->Call().Await().ok());
  auto finished = call->Wait(absl::Seconds(5)).Await();
  ASSERT_TRUE(finished.ok()) << finished.status();
  auto encoded = references->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  ASSERT_TRUE(encoded->has_value());
  auto reference = StreamReferenceFromChunk(**encoded);
  ASSERT_TRUE(reference.ok()) << reference.status();
  auto node = *call->GetNode(reference->node.id);
  auto value = node->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(value.ok()) << value.status();
  ASSERT_TRUE(value->has_value());
  EXPECT_EQ((**value).data, "usage");
  EXPECT_FALSE(node->NextChunk().Await()->has_value());
  EXPECT_FALSE(references->NextChunk().Await()->has_value());
}

TEST(ActionStreamsTest, ReferencesAndPayloadCrossTwoSessionHops) {
  for (const bool direct : {false, true}) {
    auto storage = *nodes::NodeMap::CreateShared(
        {}, data::StorageIdentity{.id = "shared", .services = {}});
    auto client_nodes = *nodes::NodeMap::CreateShared();
    if (direct) {
      ASSERT_TRUE(client_nodes->RegisterStorage("shared", storage).ok());
    }
    auto leaf_registry = std::make_shared<ActionRegistry>();
    const auto leaf_schema = EmptySchema("producer");
    ASSERT_TRUE(
        leaf_registry
            ->Register("producer", leaf_schema,
                       [](std::shared_ptr<Action> action) {
                         return a11::SubmitTask([action]() -> absl::Status {
                           for (int index = 0; index < 16; ++index) {
                             data::Chunk source{
                                 .metadata =
                                     data::ChunkMetadata{
                                         .mimetype = "application/json"},
                                 .data = R"({"type":"test"})"};
                             ABSL_ASSIGN_OR_RETURN(
                                 auto reference,
                                 action->RegisterStream("progress",
                                                        std::move(source)));
                             ABSL_ASSIGN_OR_RETURN(
                                 auto node, action->GetNode(reference.node.id));
                             ABSL_RETURN_IF_ERROR(
                                 node->PutChunk(data::Chunk{.data = "progress"})
                                     .Await()
                                     .status());
                           }
                           return absl::OkStatus();
                         });
                       })
            .ok());
    auto downstream = *net::InProcessWireStream::CreatePair();
    auto middle_registry = std::make_shared<ActionRegistry>();
    ASSERT_TRUE(
        middle_registry
            ->Register("bridge", EmptySchema("bridge"),
                       [leaf_schema, endpoint = downstream.first](
                           std::shared_ptr<Action> action) {
                         return a11::SubmitTask([action, leaf_schema,
                                                 endpoint]() -> absl::Status {
                           ABSL_ASSIGN_OR_RETURN(
                               auto child, action->MakeNested(leaf_schema));
                           ABSL_RETURN_IF_ERROR(child->BindStream(endpoint));
                           return child->Call().Await().status();
                         });
                       })
            .ok());
    service::SessionOptions options;
    options.no_stream_timeout = absl::InfiniteDuration();
    auto client = *service::Session::CreateShared("client", {}, {}, {}, options,
                                                  client_nodes);
    auto middle = *service::Session::CreateShared("middle", {}, {}, {}, options,
                                                  nullptr, middle_registry);
    auto leaf = *service::Session::CreateShared("leaf", {}, {}, {}, options,
                                                storage, leaf_registry);
    auto upstream = *net::InProcessWireStream::CreatePair();
    ASSERT_TRUE(client->AddStream(upstream.first, service::StreamMode::kStart)
                    ->Await()
                    .ok());
    ASSERT_TRUE(middle->AddStream(upstream.second, service::StreamMode::kAccept)
                    ->Await()
                    .ok());
    ASSERT_TRUE(middle->AddStream(downstream.first, service::StreamMode::kStart)
                    ->Await()
                    .ok());
    ASSERT_TRUE(leaf->AddStream(downstream.second, service::StreamMode::kAccept)
                    ->Await()
                    .ok());
    auto call = *Action::Create(EmptySchema("bridge"), "bridge-call", {},
                                nullptr, upstream.first, client);
    auto references = *call->GetStreamSourcesNode();
    ASSERT_TRUE(call->Call().Await().ok());
    auto finished = call->Wait(absl::Seconds(5)).Await();
    ASSERT_TRUE(finished.ok()) << finished.status();
    int count = 0;
    while (true) {
      auto encoded =
          references->NextChunk().Await(absl::Now() + absl::Seconds(5));
      ASSERT_TRUE(encoded.ok()) << encoded.status();
      if (!encoded->has_value()) {
        break;
      }
      auto reference = StreamReferenceFromChunk(**encoded);
      ASSERT_TRUE(reference.ok()) << reference.status();
      auto node = *call->GetNodeMap()->Resolve(reference->node);
      auto value = node->NextChunk().Await(absl::Now() + absl::Seconds(5));
      ASSERT_TRUE(value.ok()) << value.status();
      ASSERT_TRUE(value->has_value());
      EXPECT_EQ((**value).data, "progress");
      EXPECT_FALSE(node->NextChunk().Await()->has_value());
      EXPECT_EQ(reference->node.storage.has_value(), direct);
      EXPECT_EQ(reference->node.id.starts_with("a11_mirror_"), !direct);
      ++count;
    }
    EXPECT_EQ(count, 16);
  }
}

TEST(ActionStreamsTest, ReferenceCodecValidatesUntrustedFields) {
  data::Chunk chunk{
      .metadata = data::ChunkMetadata{.mimetype = "application/json"},
      .data =
          R"({"producer_id":7,"node_id":"node","purpose":"usage","source":{}})"};
  EXPECT_EQ(StreamReferenceFromChunk(chunk).status().code(),
            absl::StatusCode::kInvalidArgument);
  chunk.data.assign(16385, 'x');
  EXPECT_EQ(StreamReferenceFromChunk(chunk).status().code(),
            absl::StatusCode::kResourceExhausted);
}

TEST(ActionTest, RegistrySharesImmutableSchemaAcrossMakeActionAndMakeNested) {
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(
      registry
          ->Register("echo", EchoSchema(),
                     [](std::shared_ptr<Action>) { return a11::ReadyTask(); })
          .ok());

  auto shared_schema = *registry->GetSharedSchema("echo");
  auto first = *registry->MakeAction("echo", "first");
  auto second = *registry->MakeAction("echo", "second");
  auto nested = *first->MakeNested("echo");

  EXPECT_EQ(first->GetSharedSchema().get(), shared_schema.get());
  EXPECT_EQ(second->GetSharedSchema().get(), shared_schema.get());
  EXPECT_EQ(nested->GetSharedSchema().get(), shared_schema.get());

  // SetId rejects ids whose derived reserved port exceeds 255 characters
  // without corrupting the existing id or port overrides.
  const std::string too_long(240, 'a');
  EXPECT_EQ(first->SetId(too_long).code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(first->GetId(), "first");
}

TEST(ActionTest, LocalReadyActionFinishesInlineWithoutSpawningAFiber) {
  (void)thread::Fiber::Current();
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(
      registry
          ->Register("noop", EmptySchema("noop"),
                     [](std::shared_ptr<Action>) { return a11::ReadyTask(); })
          .ok());
  auto nodes = *nodes::NodeMap::CreateShared();
  auto action = *registry->MakeAction("noop", "inline-noop", nodes);

  const size_t created_before = thread::internal::CreatedFiberCountForTesting();
  ASSERT_TRUE(action->Run().ok());
  ASSERT_TRUE(action->Wait().Await().ok());
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created_before);
  EXPECT_TRUE(action->IsDone());
  EXPECT_TRUE(action->GetStatus().ok());

  auto status_node =
      *action->GetOutput(std::string(kActionStatusOutput), false);
  auto status_chunk = status_node->NextChunk().Await();
  ASSERT_TRUE(status_chunk.ok()) << status_chunk.status();
  ASSERT_TRUE(status_chunk->has_value());
  auto decoded = StatusFromChunk(**status_chunk);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_TRUE(decoded->ok());
}

TEST(ActionTest, MakeNestedSharedReusesSchemaAndHandlerWithoutCopying) {
  auto nodes = *nodes::NodeMap::CreateShared();
  auto parent = *Action::Create(
      EmptySchema("parent"), "parent-id",
      [](std::shared_ptr<Action>) { return a11::ReadyTask(); }, nodes);
  auto shared_schema = std::make_shared<const ActionSchema>(EchoSchema());
  bool ran = false;
  auto shared_handler = std::make_shared<const ActionHandler>(
      [&ran](std::shared_ptr<Action> action) -> a11::Task {
        ran = true;
        auto out = action->GetOutput("output");
        if (!out.ok()) {
          return a11::FailedTask(out.status());
        }
        return (*out)->Finalize(data::Chunk{.data = "nested-ok"},
                                {.wait = true, .close = true});
      });

  auto child =
      *parent->MakeNestedShared(shared_schema, shared_handler, true, true);
  EXPECT_EQ(child->GetSharedSchema().get(), shared_schema.get());
  EXPECT_TRUE(child->HasHandler());
  EXPECT_EQ(child->GetParent().get(), parent.get());

  ASSERT_TRUE(child->Run().ok());
  ASSERT_TRUE(child->Wait().Await().ok());
  EXPECT_TRUE(ran);

  auto out = *child->GetOutput("output");
  auto chunk = out->NextChunk().Await();
  ASSERT_TRUE(chunk.ok()) << chunk.status();
  ASSERT_TRUE(chunk->has_value());
  EXPECT_EQ((*chunk)->data, "nested-ok");
}

TEST(ActionTest, GetHandlerPreservesCallableTargetType) {
  struct TaggedHandler {
    int tag = 42;

    a11::Task operator()(std::shared_ptr<Action>) const {
      return a11::ReadyTask();
    }
  };

  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(
      registry->Register("tagged", EmptySchema("tagged"), TaggedHandler{99})
          .ok());
  auto handler = registry->GetHandler("tagged");
  ASSERT_TRUE(handler.ok()) << handler.status();
  const auto* target = handler->target<TaggedHandler>();
  ASSERT_NE(target, nullptr);
  EXPECT_EQ(target->tag, 99);
}

class CountingWireStream final : public net::WireStream {
 public:
  explicit CountingWireStream(std::shared_ptr<net::WireStream> inner)
      : inner_(std::move(inner)) {}

  bool PreservesObjects() const override { return inner_->PreservesObjects(); }

  absl::Status Send(data::WireMessage message) override {
    send_count_.fetch_add(1, std::memory_order_relaxed);
    return inner_->Send(std::move(message));
  }

  a11::Task Start(net::OnMessage on_message, net::OnDone on_done) override {
    return inner_->Start(std::move(on_message), std::move(on_done));
  }

  a11::Task Accept(net::OnMessage on_message, net::OnDone on_done) override {
    return inner_->Accept(std::move(on_message), std::move(on_done));
  }

  absl::Status HalfClose(data::ByteMap trailers) override {
    return inner_->HalfClose(std::move(trailers));
  }

  a11::Task DrainOutgoingMessages() override {
    return inner_->DrainOutgoingMessages();
  }

  absl::Status Abort(absl::Status status) override {
    return inner_->Abort(std::move(status));
  }

  absl::Status SetDeadline(absl::Time deadline) override {
    return inner_->SetDeadline(deadline);
  }

  absl::Time deadline() const override { return inner_->deadline(); }

  absl::Status GetStatus() const override { return inner_->GetStatus(); }

  std::optional<data::ByteMap> GetTrailers() const override {
    return inner_->GetTrailers();
  }

  std::string GetId() const override { return inner_->GetId(); }

  void* absl_nullable GetImpl() const override { return inner_->GetImpl(); }

  [[nodiscard]] size_t send_count() const {
    return send_count_.load(std::memory_order_relaxed);
  }

 private:
  std::shared_ptr<net::WireStream> inner_;
  std::atomic<size_t> send_count_{0};
};

ActionHandler SyncEchoHandler() {
  return [](std::shared_ptr<Action> action) -> a11::Task {
    absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> input =
        action->GetInput("input");
    if (!input.ok()) {
      return a11::FailedTask(input.status());
    }
    a11::Future<std::optional<data::Chunk>> chunk_future =
        (*input)->NextChunk();
    if (!chunk_future.IsReady()) {
      return a11::SubmitTask(
          [action = std::move(action),
           chunk_future = std::move(chunk_future)]() mutable -> absl::Status {
            ABSL_ASSIGN_OR_RETURN(std::optional<data::Chunk> chunk,
                                  chunk_future.Await());
            if (!chunk.has_value()) {
              return absl::FailedPreconditionError("echo input ended early");
            }
            ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> output,
                                  action->GetOutput("output"));
            return output->Finalize(std::move(*chunk), {.wait = true})
                .Await()
                .status();
          });
    }
    absl::StatusOr<std::optional<data::Chunk>> chunk = chunk_future.Await();
    if (!chunk.ok()) {
      return a11::FailedTask(chunk.status());
    }
    if (!chunk->has_value()) {
      return a11::FailedTask(
          absl::FailedPreconditionError("echo input ended early"));
    }
    absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> output =
        action->GetOutput("output");
    if (!output.ok()) {
      return a11::FailedTask(output.status());
    }
    return (*output)->Finalize(std::move(**chunk), {.wait = true});
  };
}

TEST(ActionTest, CoalescedUnaryCallExchangesTwoWireMessages) {
  for (const bool clear_client_nodes : {false, true}) {
    SCOPED_TRACE(clear_client_nodes);
    auto registry = std::make_shared<ActionRegistry>();
    ASSERT_TRUE(
        registry->Register("echo", EchoSchema(), SyncEchoHandler()).ok());

    service::SessionOptions options;
    options.no_stream_timeout = absl::InfiniteDuration();
    auto client =
        *service::Session::CreateShared("client", {}, {}, {}, options);
    auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                  nullptr, registry);
    auto pair = *net::InProcessWireStream::CreatePair();
    auto client_stream = std::make_shared<CountingWireStream>(pair.first);
    auto server_stream = std::make_shared<CountingWireStream>(pair.second);
    const absl::Cleanup cleanup = [&] {
      client->Abort(absl::CancelledError("Test finished")).IgnoreError();
      server->Abort(absl::CancelledError("Test finished")).IgnoreError();
    };
    ASSERT_TRUE(client->AddStream(client_stream, service::StreamMode::kStart)
                    ->Await()
                    .ok());
    ASSERT_TRUE(server->AddStream(server_stream, service::StreamMode::kAccept)
                    ->Await()
                    .ok());

    auto call = *Action::Create(EchoSchema(), "coalesced-unary", {},
                                client->GetNodeMap(), client_stream, client);
    if (clear_client_nodes) {
      ASSERT_TRUE(call->ClearInputsAfterRun(true).ok());
      ASSERT_TRUE(call->ClearOutputsAfterRun(true).ok());
    }
    auto output = *call->GetOutput("output", false);
    auto input = *call->GetInput("input");
    ASSERT_TRUE(
        input->Finalize(data::Chunk{.data = "hello-coalesced"}, {.wait = true})
            .Await()
            .ok());
    // Pre-finalized input must not have sent any message before Call().
    EXPECT_EQ(client_stream->send_count(), 0u);

    ASSERT_TRUE(call->Call().Await().ok());
    const auto dispatch = call->WaitForDispatch(absl::Seconds(5)).Await();
    ASSERT_TRUE(dispatch.ok()) << dispatch.status();
    EXPECT_TRUE(dispatch->ok());
    ASSERT_TRUE(call->GetDispatchStatus().has_value());
    EXPECT_TRUE(call->GetDispatchStatus()->ok());

    const auto completed = call->Wait(absl::Seconds(5)).Await();
    ASSERT_TRUE(completed.ok()) << completed.status();

    const auto received =
        output->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(received.ok()) << received.status();
    ASSERT_TRUE(received->has_value());
    EXPECT_EQ((**received).data, "hello-coalesced");
    const auto eof = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(eof.ok()) << eof.status();
    EXPECT_FALSE(eof->has_value());

    // 1 client->server WireMessage + 1 server->client WireMessage = 2 total.
    EXPECT_EQ(client_stream->send_count(), 1u);
    EXPECT_EQ(server_stream->send_count(), 1u);

    // Gracefully drain both sessions so server CompleteFinishRun and client
    // terminal close-marker retirement settle deterministically.
    ASSERT_TRUE(client->HalfClose().ok());
    ASSERT_TRUE(server->HalfClose().ok());
    ASSERT_TRUE(client->Done().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(server->Done().Await(absl::Now() + absl::Seconds(5)).ok());

    EXPECT_TRUE(server->Actions().empty());
    EXPECT_EQ(server->GetNodeMap()->Size(), 0u);
    if (clear_client_nodes) {
      EXPECT_EQ(client->GetNodeMap()->Size(), 0u);
    }
  }
}

TEST(ActionTest, CoalescedUnaryRespectsMaxSingleMessageSize) {
  auto registry = std::make_shared<ActionRegistry>();
  ASSERT_TRUE(registry->Register("echo", EchoSchema(), SyncEchoHandler()).ok());

  service::SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  options.max_single_message_size = 512;
  auto client = *service::Session::CreateShared("client", {}, {}, {}, options);
  auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  auto client_stream = std::make_shared<CountingWireStream>(pair.first);
  auto server_stream = std::make_shared<CountingWireStream>(pair.second);
  const absl::Cleanup cleanup = [&] {
    client->Abort(absl::CancelledError("Test finished")).IgnoreError();
    server->Abort(absl::CancelledError("Test finished")).IgnoreError();
  };
  ASSERT_TRUE(client->AddStream(client_stream, service::StreamMode::kStart)
                  ->Await()
                  .ok());
  ASSERT_TRUE(server->AddStream(server_stream, service::StreamMode::kAccept)
                  ->Await()
                  .ok());

  auto call = *Action::Create(EchoSchema(), "bounded-unary", {},
                              client->GetNodeMap(), client_stream, client);
  auto output = *call->GetOutput("output", false);
  auto input = *call->GetInput("input");
  const std::string payload(420, 'p');
  ASSERT_TRUE(input->Finalize(data::Chunk{.data = payload}, {.wait = true})
                  .Await()
                  .ok());

  ASSERT_TRUE(call->Call().Await().ok());
  const auto completed = call->Wait(absl::Seconds(5)).Await();
  ASSERT_TRUE(completed.ok()) << completed.status();

  const auto received =
      output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ((**received).data, payload);
  // ActionMessage + 420-byte chunk + close marker exceeds 512 bytes, so
  // client must spill without exceeding max_single_message_size.
  EXPECT_GE(client_stream->send_count(), 2u);
}

TEST(ActionTest, AsyncStreamingHandlerEmitsDispatchStatusPromptly) {
  auto gate = std::make_shared<a11::Promise<a11::Unit>>();
  auto registry = std::make_shared<ActionRegistry>();
  ActionSchema schema = EchoSchema();
  schema.name = "stream-out";
  ASSERT_TRUE(
      registry
          ->Register("stream-out", schema,
                     [gate](std::shared_ptr<Action> action) {
                       return a11::SubmitTask([action = std::move(action),
                                               gate]() -> absl::Status {
                         ABSL_RETURN_IF_ERROR(gate->future().Await().status());
                         ABSL_ASSIGN_OR_RETURN(auto output,
                                               action->GetOutput("output"));
                         ABSL_RETURN_IF_ERROR(
                             output->PutChunk(data::Chunk{.data = "part-1"})
                                 .Await()
                                 .status());
                         return output
                             ->Finalize(data::Chunk{.data = "part-2"},
                                        {.wait = true})
                             .Await()
                             .status();
                       });
                     })
          .ok());

  service::SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  auto client = *service::Session::CreateShared("client", {}, {}, {}, options);
  auto server = *service::Session::CreateShared("server", {}, {}, {}, options,
                                                nullptr, registry);
  auto pair = *net::InProcessWireStream::CreatePair();
  const absl::Cleanup cleanup = [&] {
    gate->SetValue(a11::Unit{}).IgnoreError();
    client->Abort(absl::CancelledError("Test finished")).IgnoreError();
    server->Abort(absl::CancelledError("Test finished")).IgnoreError();
  };
  ASSERT_TRUE(
      client->AddStream(pair.first, service::StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(server->AddStream(pair.second, service::StreamMode::kAccept)
                  ->Await()
                  .ok());

  auto call = *Action::Create(schema, "streaming", {}, client->GetNodeMap(),
                              pair.first, client);
  auto output = *call->GetOutput("output", false);
  ASSERT_TRUE(call->Call().Await().ok());

  // __dispatch_status__ must arrive promptly while the handler is still gated.
  const auto dispatched = call->WaitForDispatch(absl::Seconds(5)).Await();
  ASSERT_TRUE(dispatched.ok()) << dispatched.status();
  EXPECT_TRUE(dispatched->ok());
  EXPECT_FALSE(call->IsDone());

  ASSERT_TRUE(gate->SetValue(a11::Unit{}).ok());
  ASSERT_TRUE(call->Wait(absl::Seconds(5)).Await().ok());

  const auto first = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(first.ok() && first->has_value());
  EXPECT_EQ((**first).data, "part-1");
  const auto second = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(second.ok() && second->has_value());
  EXPECT_EQ((**second).data, "part-2");
  const auto eof = output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(eof.ok());
  EXPECT_FALSE(eof->has_value());
}

TEST(ActionTest, ActionFootprintStaysCompact) {
  EXPECT_LE(sizeof(Action), 360u) << "sizeof(Action) = " << sizeof(Action);
}

TEST(ActionTest, LazyStatusNodeAvoidsEagerAllocationAndMaterializesOnDemand) {
  // 1. Local OK run skips creating __status__ until requested.
  {
    auto nodes = *nodes::NodeMap::CreateShared();
    auto action = *Action::Create(
        EmptySchema("lazy-ok"), "lazy-ok",
        [](std::shared_ptr<Action>) { return a11::ReadyTask(); }, nodes);
    ASSERT_TRUE(action->Run().ok());
    ASSERT_TRUE(action->Wait(absl::Seconds(5)).Await().ok());
    EXPECT_EQ(nodes->Size(), 0u);
    EXPECT_FALSE(nodes->Contains("lazy-ok#__status__"));

    auto status_node =
        *action->GetOutput(std::string(kActionStatusOutput), false);
    auto chunk = status_node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    ASSERT_TRUE(chunk->has_value());
    auto decoded = StatusFromChunk(**chunk);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_TRUE(decoded->ok());
    auto eof = status_node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(eof.ok());
    EXPECT_FALSE(eof->has_value());
  }

  // 2. Local failed run also skips creating __status__ until requested, then
  //    materializes the error status chunk on demand.
  {
    auto nodes = *nodes::NodeMap::CreateShared();
    auto action = *Action::Create(
        EmptySchema("lazy-fail"), "lazy-fail",
        [](std::shared_ptr<Action>) {
          return a11::FailedTask(absl::DataLossError("lazy failure"));
        },
        nodes);
    ASSERT_TRUE(action->Run().ok());
    EXPECT_EQ(action->Wait(absl::Seconds(5)).Await().status().code(),
              absl::StatusCode::kDataLoss);
    EXPECT_EQ(nodes->Size(), 0u);

    auto status_node =
        *action->GetOutput(std::string(kActionStatusOutput), false);
    auto chunk = status_node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    ASSERT_TRUE(chunk->has_value());
    auto decoded = StatusFromChunk(**chunk);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(decoded->code(), absl::StatusCode::kDataLoss);
    EXPECT_EQ(decoded->message(), "lazy failure");
    auto eof = status_node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(eof.ok());
    EXPECT_FALSE(eof->has_value());
  }

  // 3. Eagerly requested __status__ before Run() still receives the status.
  {
    auto nodes = *nodes::NodeMap::CreateShared();
    auto action = *Action::Create(
        EmptySchema("eager-fail"), "eager-fail",
        [](std::shared_ptr<Action>) {
          return a11::FailedTask(absl::PermissionDeniedError("denied"));
        },
        nodes);
    auto status_node =
        *action->GetOutput(std::string(kActionStatusOutput), false);
    ASSERT_TRUE(action->Run().ok());
    EXPECT_EQ(action->Wait(absl::Seconds(5)).Await().status().code(),
              absl::StatusCode::kPermissionDenied);

    auto chunk = status_node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    ASSERT_TRUE(chunk->has_value());
    auto decoded = StatusFromChunk(**chunk);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(decoded->code(), absl::StatusCode::kPermissionDenied);
  }

  // 4. Cancelled unacknowledged Call materializes __dispatch_status__ on
  //    demand.
  {
    auto pair = *net::InProcessWireStream::CreatePair();
    auto nodes = *nodes::NodeMap::CreateShared();
    auto call = *Action::Create(EmptySchema("lazy-dispatch"), "lazy-dispatch",
                                {}, nodes, pair.first);
    ASSERT_TRUE(call->Call().Await().ok());
    ASSERT_TRUE(call->Cancel().ok());
    auto dispatch_node =
        *call->GetOutput(std::string(kActionDispatchStatusOutput), false);
    auto chunk =
        dispatch_node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    ASSERT_TRUE(chunk->has_value());
    auto decoded = StatusFromChunk(**chunk);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(decoded->code(), absl::StatusCode::kCancelled);
    pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
    pair.second->Abort(absl::CancelledError("Test finished")).IgnoreError();
  }
}

TEST(ActionTest, UnifiedDonePromiseSupportsTimeoutAndPerWaiterCancellation) {
  auto gate = std::make_shared<a11::Promise<a11::Unit>>();
  auto action = *Action::Create(
      EmptySchema("wait-test"), "wait-test",
      [gate](std::shared_ptr<Action>) { return gate->future(); });
  ASSERT_TRUE(action->Run().ok());

  // Short timeout expires without affecting the running action.
  const auto timed_out = action->Wait(absl::Milliseconds(10)).Await();
  EXPECT_EQ(timed_out.status().code(), absl::StatusCode::kDeadlineExceeded);
  EXPECT_FALSE(action->IsDone());

  // Cancelling one waiter does not cancel the action or other waiters.
  auto waiter_one = action->Wait();
  auto waiter_two = action->Wait();
  auto cleanup_waiter = action->WaitForCleanup();
  ASSERT_TRUE(waiter_one.Cancel().ok());
  EXPECT_EQ(waiter_one.Await().status().code(), absl::StatusCode::kCancelled);
  EXPECT_FALSE(action->IsDone());
  EXPECT_FALSE(waiter_two.IsReady());

  ASSERT_TRUE(gate->SetStatus(absl::InvalidArgumentError("bad input")).ok());
  const auto waited = waiter_two.Await(absl::Now() + absl::Seconds(5));
  EXPECT_EQ(waited.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(cleanup_waiter.Await(absl::Now() + absl::Seconds(5)).ok());
  // Fast path after completion returns the same error status.
  EXPECT_EQ(action->Wait(absl::ZeroDuration()).Await().status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(action->WaitForCleanup(absl::ZeroDuration()).Await().ok());
}

TEST(ActionTest, ColdStateAccessorsWorkWhenUnallocatedAndAfterPopulation) {
  auto action = *Action::Create(EmptySchema("cold-state"), "cold-state");
  // Accessors must be safe before any ColdState allocation.
  EXPECT_TRUE(action->Headers().empty());
  EXPECT_FALSE(action->HasHeader("x-a11-custom"));
  EXPECT_EQ(*action->GetHeader("x-a11-custom"), std::nullopt);
  EXPECT_TRUE(action->RemoveHeader("x-a11-custom").ok());
  EXPECT_EQ(action->GetParent(), nullptr);
  EXPECT_EQ(action->GetVerifiedAuthorization(), nullptr);
  EXPECT_TRUE(action->TraceId().empty());
  EXPECT_TRUE(action->SpanId().empty());
  action->SetSpanAttribute("k", "v");
  action->SetSpanAttribute("i", std::int64_t{1});
  action->SetSpanAttribute("b", true);
  action->SetSpanAttribute("d", 1.5);
  action->SetSpanName("renamed");

  // Populate headers, cancel callbacks, and parent-child linkage.
  ASSERT_TRUE(action->SetHeader("X-A11-Test", "val").ok());
  EXPECT_TRUE(action->HasHeader("x-a11-test"));
  EXPECT_EQ(*action->GetHeader("x-a11-test"),
            std::optional<data::Bytes>("val"));

  std::atomic<int> parent_cancelled{0};
  std::atomic<int> child_cancelled{0};
  ASSERT_TRUE(
      action
          ->SetOnCancelled([&parent_cancelled](std::shared_ptr<Action>) {
            ++parent_cancelled;
            return absl::OkStatus();
          })
          .ok());
  auto child = *action->MakeNested(EmptySchema("cold-child"));
  EXPECT_EQ(child->GetParent().get(), action.get());
  EXPECT_EQ(*child->GetHeader("x-a11-test"), std::optional<data::Bytes>("val"));
  ASSERT_TRUE(child
                  ->SetOnCancelled([&child_cancelled](std::shared_ptr<Action>) {
                    ++child_cancelled;
                    return absl::OkStatus();
                  })
                  .ok());

  ASSERT_TRUE(action->Cancel().ok());
  EXPECT_EQ(parent_cancelled.load(), 1);
  EXPECT_EQ(child_cancelled.load(), 1);
  EXPECT_TRUE(action->Cancelled());
  EXPECT_TRUE(child->Cancelled());
}

TEST(ActionTest, SuppliedInputsBitmaskAndOverflowPreserveExactSemantics) {
  // 1. <= 64 inputs use the compact bitmask.
  ActionSchema small{.name = "small-inputs"};
  small.inputs.emplace(
      "req",
      ActionPortSchema{.name = "req", .type = "text/plain", .required = true});
  small.inputs.emplace(
      "opt1", ActionPortSchema{
                  .name = "opt1", .type = "text/plain", .required = false});
  small.inputs.emplace(
      "opt2", ActionPortSchema{
                  .name = "opt2", .type = "text/plain", .required = false});
  auto action = *Action::Create(small, "bitmask");
  EXPECT_TRUE(*action->InputWasSupplied("req"));
  EXPECT_FALSE(*action->InputWasSupplied("opt1"));
  EXPECT_FALSE(*action->InputWasSupplied("opt2"));

  ASSERT_TRUE(action->GetInput("opt2", false).ok());
  EXPECT_TRUE(*action->InputWasSupplied("opt2"));
  EXPECT_FALSE(*action->InputWasSupplied("opt1"));
  const data::ActionMessage msg = action->GetActionMessage();
  ASSERT_EQ(msg.inputs.size(), 2u);

  // Remapping via MapPortsFromMessage replaces the supplied set.
  data::ActionMessage incoming{
      .id = "bitmask",
      .name = "small-inputs",
      .inputs = {data::Port{.name = "opt1", .id = "bitmask#opt1"}},
  };
  ASSERT_TRUE(action->MapPortsFromMessage(incoming).ok());
  EXPECT_FALSE(*action->InputWasSupplied("req"));
  EXPECT_TRUE(*action->InputWasSupplied("opt1"));
  EXPECT_FALSE(*action->InputWasSupplied("opt2"));

  // 2. > 64 inputs spill cleanly to ColdState overflow.
  ActionSchema large{.name = "many-inputs"};
  for (int index = 0; index < 70; ++index) {
    const std::string port_name = absl::StrCat("in_", index);
    large.inputs.emplace(port_name, ActionPortSchema{.name = port_name,
                                                     .type = "text/plain",
                                                     .required = false});
  }
  auto large_action = *Action::Create(large, "overflow");
  ASSERT_TRUE(large_action->GetInput("in_0", false).ok());
  ASSERT_TRUE(large_action->GetInput("in_63", false).ok());
  ASSERT_TRUE(large_action->GetInput("in_64", false).ok());
  ASSERT_TRUE(large_action->GetInput("in_69", false).ok());
  EXPECT_TRUE(*large_action->InputWasSupplied("in_0"));
  EXPECT_FALSE(*large_action->InputWasSupplied("in_1"));
  EXPECT_TRUE(*large_action->InputWasSupplied("in_63"));
  EXPECT_TRUE(*large_action->InputWasSupplied("in_64"));
  EXPECT_TRUE(*large_action->InputWasSupplied("in_69"));
  EXPECT_EQ(large_action->GetActionMessage().inputs.size(), 4u);
}

}  // namespace
}  // namespace a11::actions
