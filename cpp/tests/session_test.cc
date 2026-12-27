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

#include "a11/service/session.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "a11/net/in_process_wire_stream.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/status.h"
#include "a11/stores/local_chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

namespace a11::service {
namespace {

// Takes an empty-store observation before delivering a cancellation callback.
// Deferring the first reply also exercises Session's suspended marker path.
class TerminalRaceStore final : public stores::ChunkStore {
 public:
  TerminalRaceStore(std::shared_ptr<stores::ChunkStore> store, bool defer_first,
                    absl::Status close_failure)
      : store_(std::move(store)),
        defer_first_(defer_first),
        close_failure_(std::move(close_failure)) {}

  void BeforeReply(std::function<void()> callback) {
    thread::MutexLock lock(&mu_);
    before_reply_ = std::move(callback);
  }

  bool HoldsObjects() const override { return store_->HoldsObjects(); }

  Future<data::NodeFragment> Get(std::uint32_t seq,
                                 absl::Time deadline) override {
    return store_->Get(seq, deadline);
  }

  Future<data::NodeFragment> GetByArrivalOrder(std::uint64_t order,
                                               absl::Time deadline) override {
    return store_->GetByArrivalOrder(order, deadline);
  }

  Future<std::vector<std::optional<data::NodeFragment>>> Next(
      absl::Time deadline, size_t limit) override {
    return store_->Next(deadline, limit);
  }

  Future<std::uint32_t> Put(data::NodeFragment fragment) override {
    return store_->Put(std::move(fragment));
  }

  Future<std::vector<std::uint32_t>> PutMany(
      std::vector<data::NodeFragment> fragments) override {
    return store_->PutMany(std::move(fragments));
  }

  Future<data::NodeFragment> ClearData(std::uint32_t seq) override {
    return store_->ClearData(seq);
  }

  Future<std::uint32_t> GetSeqForArrivalOrder(std::uint64_t order) override {
    return store_->GetSeqForArrivalOrder(order);
  }

  Future<std::optional<std::uint32_t>> GetFinalSeq() override {
    auto observed = store_->GetFinalSeq();
    std::function<void()> callback;
    {
      thread::MutexLock lock(&mu_);
      if (defer_first_ && observations_++ == 0) {
        return first_reply_.future();
      }
      callback = std::exchange(before_reply_, {});
    }
    if (callback) {
      callback();
    }
    first_reply_.SetValue(std::nullopt).IgnoreError();
    return observed;
  }

  Future<std::optional<absl::Status>> GetWriteStatus() override {
    return store_->GetWriteStatus();
  }

  Future<absl::Status> CloseWritesWithStatus(
      absl::Status status, bool return_status_if_already_closed) override {
    if (status.ok() && !close_failure_.ok()) {
      return FailedFuture<absl::Status>(close_failure_);
    }
    return store_->CloseWritesWithStatus(std::move(status),
                                         return_status_if_already_closed);
  }

  Future<size_t> Size() override { return store_->Size(); }

  absl::StatusOr<std::string> GetId() const override { return store_->GetId(); }

 private:
  const std::shared_ptr<stores::ChunkStore> store_;
  const bool defer_first_;
  const absl::Status close_failure_;
  Promise<std::optional<std::uint32_t>> first_reply_;
  thread::Mutex mu_;
  size_t observations_ ABSL_GUARDED_BY(mu_) = 0;
  std::function<void()> before_reply_ ABSL_GUARDED_BY(mu_);
};

SessionOptions TestOptions() {
  SessionOptions options;
  options.no_stream_timeout = absl::InfiniteDuration();
  return options;
}

TEST(SessionTest, DoneWaitsForActionCompletionAfterHalfClose) {
  auto created = Session::CreateShared("completion", {}, {}, {}, TestOptions());
  ASSERT_TRUE(created.ok()) << created.status();
  auto session = *created;
  auto finish = std::make_shared<a11::Promise<a11::Unit>>();
  actions::ActionSchema schema;
  schema.name = "pending";
  auto made = actions::Action::Create(
      schema, "pending",
      [finish](std::shared_ptr<actions::Action>) { return finish->future(); },
      nullptr, nullptr, session);
  ASSERT_TRUE(made.ok()) << made.status();
  auto action = *made;
  ASSERT_TRUE(action->Run().ok());
  EXPECT_EQ(session->Actions().size(), 1);
  auto done = session->Done();
  EXPECT_TRUE(session->HalfClose().ok());
  EXPECT_FALSE(done.IsReady());
  EXPECT_FALSE(session->IsDone());
  EXPECT_TRUE(finish->SetValue(a11::Unit{}).ok());
  const auto completed = action->Wait(absl::Seconds(3)).Await();
  EXPECT_TRUE(completed.ok()) << completed.status();
  EXPECT_TRUE(done.Await(absl::Now() + absl::Seconds(3)).ok());
  EXPECT_TRUE(session->Actions().empty());
}

TEST(SessionTest, AbortRetiresCancelledCallsWithoutWaitingForPeerCompletion) {
  for (const bool half_close_before_abort : {false, true}) {
    for (const bool cancel_before_abort : {false, true}) {
      auto created =
          Session::CreateShared("terminal-call", {}, {}, {}, TestOptions());
      ASSERT_TRUE(created.ok()) << created.status();
      auto session = *created;
      const auto pair = net::InProcessWireStream::CreatePair();
      ASSERT_TRUE(pair.ok()) << pair.status();
      actions::ActionSchema schema;
      schema.name = "unanswered";
      auto made =
          actions::Action::Create(schema, "unanswered", {},
                                  session->GetNodeMap(), pair->first, session);
      ASSERT_TRUE(made.ok()) << made.status();
      auto action = *made;
      ASSERT_TRUE(action->Call().Await().ok());
      if (cancel_before_abort) {
        EXPECT_TRUE(action->Cancel().ok());
      }
      EXPECT_EQ(session->Actions().size(), 1);
      if (half_close_before_abort) {
        EXPECT_TRUE(session->HalfClose().ok());
      }
      EXPECT_TRUE(session->Abort(absl::CancelledError("Owner stopped")).ok());
      EXPECT_TRUE(session->Done().Await(absl::Now() + absl::Seconds(1)).ok());
      EXPECT_TRUE(session->Actions().empty());
      EXPECT_EQ(action->Wait(absl::Seconds(1)).Await().status().code(),
                absl::StatusCode::kCancelled);
      pair->first->Abort(absl::CancelledError("Test finished")).IgnoreError();
      pair->second->Abort(absl::CancelledError("Test finished")).IgnoreError();
    }
  }
}

TEST(SessionTest, StreamRetentionExpiryCancelsRetainedCallsAndLocalActions) {
  for (const bool remote_call : {false, true}) {
    auto options = TestOptions();
    options.no_stream_timeout = absl::Milliseconds(50);
    auto created = Session::CreateShared("retention", {}, {}, {}, options);
    ASSERT_TRUE(created.ok()) << created.status();
    auto session = *created;
    const auto pair = net::InProcessWireStream::CreatePair();
    ASSERT_TRUE(pair.ok()) << pair.status();
    actions::ActionSchema schema;
    schema.name = "retained";
    auto made = actions::Action::Create(
        schema, "retained",
        actions::MakeAsyncActionHandler([](std::shared_ptr<actions::Action>) {
          thread::Select({thread::OnCancel()});
          return absl::CancelledError("Retained handler cancelled");
        }),
        session->GetNodeMap(), remote_call ? pair->first : nullptr, session);
    ASSERT_TRUE(made.ok()) << made.status();
    auto action = *made;
    if (remote_call) {
      ASSERT_TRUE(action->Call().Await().ok());
    } else {
      ASSERT_TRUE(action->Run().ok());
    }
    EXPECT_TRUE(session->Done().Await(absl::Now() + absl::Seconds(2)).ok());
    EXPECT_EQ(session->GetStatus().code(), absl::StatusCode::kDeadlineExceeded);
    EXPECT_TRUE(session->Actions().empty());
    EXPECT_EQ(action->Wait().Await().status().code(),
              absl::StatusCode::kCancelled);
    pair->first->Abort(absl::CancelledError("Test finished")).IgnoreError();
    pair->second->Abort(absl::CancelledError("Test finished")).IgnoreError();
  }
}

TEST(SessionTest, CloseMarkerRacingLocalAbortKeepsUnrelatedNodesUsable) {
  for (const bool defer_first : {false, true}) {
    SCOPED_TRACE(defer_first);
    auto backing = stores::LocalChunkStore::CreateShared("retired#__log__");
    ASSERT_TRUE(backing.ok()) << backing.status();
    auto store = std::make_shared<TerminalRaceStore>(*backing, defer_first,
                                                     absl::OkStatus());
    auto node_map = nodes::NodeMap::CreateShared(
        [store](std::string id)
            -> absl::StatusOr<std::shared_ptr<stores::ChunkStore>> {
          if (id == "retired#__log__") {
            return store;
          }
          auto local = stores::LocalChunkStore::CreateShared(std::move(id));
          if (!local.ok()) {
            return local.status();
          }
          return *std::move(local);
        });
    ASSERT_TRUE(node_map.ok()) << node_map.status();
    auto session =
        Session::CreateShared("session", {}, {}, {}, TestOptions(), *node_map);
    ASSERT_TRUE(session.ok()) << session.status();
    auto mirror = (*node_map)->Get("retired#__log__");
    ASSERT_TRUE(mirror.ok()) << mirror.status();
    const auto reason = absl::CancelledError("Action released its log");
    store->BeforeReply([weak = std::weak_ptr(*mirror), reason] {
      const auto node = weak.lock();
      ASSERT_NE(node, nullptr);
      EXPECT_TRUE(node->AbortWithStatus(reason)
                      .Await(absl::Now() + absl::Seconds(3))
                      .ok());
    });
    auto closing = data::MakeStatusChunk(absl::OkStatus(), true);
    ASSERT_TRUE(closing.ok()) << closing.status();
    const auto status =
        (*session)
            ->DispatchWireMessage({.node_fragments = {{.id = "retired#__log__",
                                                       .data = *closing,
                                                       .seq = 0}}},
                                  nullptr)
            .Await(absl::Now() + absl::Seconds(3));
    EXPECT_TRUE(status.ok()) << status.status();
    EXPECT_EQ((*mirror)->GetWriterAbortStatus(), reason);
    EXPECT_TRUE(
        (*session)
            ->DispatchNodeFragment({.id = "independent",
                                    .data = data::Chunk{.data = "available"},
                                    .seq = 0})
            .Await(absl::Now() + absl::Seconds(3))
            .ok());
    auto independent = (*node_map)->Get("independent");
    ASSERT_TRUE(independent.ok()) << independent.status();
    auto value =
        (*independent)->NextChunk().Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(value.ok()) << value.status();
    ASSERT_TRUE(value->has_value());
    EXPECT_EQ((**value).data, "available");
  }
}

TEST(SessionTest, CloseMarkerPreservesStorageClosureFailure) {
  const auto failure = absl::FailedPreconditionError("Storage close refused");
  auto backing = stores::LocalChunkStore::CreateShared("node");
  ASSERT_TRUE(backing.ok()) << backing.status();
  auto store = std::make_shared<TerminalRaceStore>(*backing, false, failure);
  auto node_map = nodes::NodeMap::CreateShared(
      [store](
          std::string) -> absl::StatusOr<std::shared_ptr<stores::ChunkStore>> {
        return store;
      });
  ASSERT_TRUE(node_map.ok()) << node_map.status();
  auto session =
      Session::CreateShared("session", {}, {}, {}, TestOptions(), *node_map);
  ASSERT_TRUE(session.ok()) << session.status();
  auto closing = data::MakeStatusChunk(absl::OkStatus(), true);
  ASSERT_TRUE(closing.ok()) << closing.status();
  auto result =
      (*session)
          ->DispatchNodeFragment({.id = "node", .data = *closing, .seq = 0})
          .Await(absl::Now() + absl::Seconds(3));
  EXPECT_EQ(result.status(), failure);
}

TEST(SessionTest, CloseMarkerClosesAnAlreadyFinalMirror) {
  auto session = *Session::CreateShared("session", {}, {}, {}, TestOptions());
  ASSERT_TRUE(session
                  ->DispatchNodeFragment({.id = "result",
                                          .data = data::Chunk{.data = "value"},
                                          .seq = 0,
                                          .continued = false})
                  .Await()
                  .ok());
  auto mirror = *session->GetNodeMap()->Get("result");
  ASSERT_FALSE(*mirror->IsWritable().Await());
  ASSERT_FALSE(mirror->GetChunkStore()->GetWriteStatus().Await()->has_value());
  auto retired = session->GetNodeMap()->Retire("result");
  ASSERT_FALSE(retired.IsReady());
  auto marker = *data::MakeStatusChunk(absl::OkStatus(), true);
  ASSERT_TRUE(
      session->DispatchNodeFragment({.id = "result", .data = marker, .seq = 0})
          .Await()
          .ok());
  ASSERT_TRUE(retired.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_EQ(session->GetNodeMap()->Size(), 0);
  auto value = mirror->NextChunk().Await();
  ASSERT_TRUE(value.ok()) << value.status();
  ASSERT_TRUE(value->has_value());
  EXPECT_EQ((**value).data, "value");
}

TEST(SessionTest, CompletedCallRetiresOptedInPortsAfterStorageClosure) {
  auto session = *Session::CreateShared("session", {}, {}, {}, TestOptions());
  const auto pair = *net::InProcessWireStream::CreatePair();
  actions::ActionSchema schema;
  schema.name = "echo";
  actions::ActionPortSchema port;
  port.name = "result";
  port.type = "application/octet-stream";
  port.unary = true;
  schema.outputs.emplace(port.name, port);
  auto unread = port;
  unread.name = "unused";
  schema.outputs.emplace(unread.name, unread);
  auto made = actions::Action::Create(schema, "call", {}, session->GetNodeMap(),
                                      pair.first, session);
  ASSERT_TRUE(made.ok()) << made.status();
  auto action = *std::move(made);
  auto output = *action->GetOutput("result");
  ASSERT_TRUE(action->ClearOutputsAfterRun().ok());
  ASSERT_TRUE(action->Call().Await().ok());
  const auto output_id = *actions::Action::MakeNodeId("call", "result");
  const auto status_id =
      *actions::Action::MakeNodeId("call", actions::kActionStatusOutput);
  const auto closing = *data::MakeStatusChunk(absl::OkStatus(), true);
  ASSERT_TRUE(session
                  ->DispatchNodeFragment({.id = output_id,
                                          .data = data::Chunk{.data = "reply"},
                                          .seq = 0,
                                          .continued = false})
                  .Await()
                  .ok());
  ASSERT_TRUE(
      session
          ->DispatchNodeFragment({.id = output_id, .data = closing, .seq = 0})
          .Await()
          .ok());
  ASSERT_TRUE(session
                  ->DispatchNodeFragment(
                      {.id = status_id,
                       .data = *actions::StatusToChunk(absl::OkStatus()),
                       .seq = 0,
                       .continued = false})
                  .Await()
                  .ok());
  ASSERT_TRUE(action->Wait(absl::Seconds(2)).Await().ok());
  EXPECT_FALSE(session->GetNodeMap()->Contains(output_id));
  EXPECT_TRUE(session->GetNodeMap()->Contains(status_id));
  for (const std::string_view name :
       {std::string_view("unused"), actions::kActionLogOutput}) {
    const auto late_id = *actions::Action::MakeNodeId("call", name);
    EXPECT_TRUE(session->GetNodeMap()->Contains(late_id));
    ASSERT_TRUE(
        session
            ->DispatchNodeFragment({.id = late_id, .data = closing, .seq = 0})
            .Await()
            .ok());
    EXPECT_FALSE(session->GetNodeMap()->Contains(late_id));
  }
  ASSERT_TRUE(
      session
          ->DispatchNodeFragment({.id = status_id, .data = closing, .seq = 0})
          .Await()
          .ok());
  EXPECT_EQ(session->GetNodeMap()->Size(), 0);
  auto value = output->NextChunk().Await();
  ASSERT_TRUE(value.ok()) << value.status();
  ASSERT_TRUE(value->has_value());
  EXPECT_EQ((**value).data, "reply");
  pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
  pair.second->Abort(absl::CancelledError("Test finished")).IgnoreError();
}

TEST(SessionTest, DispatchRejectionClosesMappedOutputsAndCompletionStorage) {
  auto client = *Session::CreateShared("client", {}, {}, {}, TestOptions());
  auto registry = std::make_shared<actions::ActionRegistry>();
  auto server = *Session::CreateShared("server", {}, {}, {}, TestOptions(),
                                       nullptr, registry);
  const auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(client->AddStream(pair.first, StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(
      server->AddStream(pair.second, StreamMode::kAccept)->Await().ok());
  actions::ActionSchema schema;
  schema.name = "unavailable";
  actions::ActionPortSchema port;
  port.name = "result";
  port.type = "application/octet-stream";
  port.unary = true;
  schema.outputs.emplace(port.name, port);
  const auto made = actions::Action::Create(
      schema, "rejected", {}, client->GetNodeMap(), pair.first, client);
  ASSERT_TRUE(made.ok()) << made.status();
  const auto action = *made;
  const auto output = *action->GetOutput("result");
  ASSERT_TRUE(action->ClearOutputsAfterRun().ok());
  ASSERT_TRUE(action->Call().Await().ok());
  EXPECT_EQ(action->Wait(absl::Seconds(2)).Await().status().code(),
            absl::StatusCode::kNotFound);
  const auto deadline = absl::Now() + absl::Seconds(2);
  EXPECT_TRUE(
      client->GetNodeMap()->Retire("rejected#result", deadline).Await().ok());
  EXPECT_TRUE(client->GetNodeMap()
                  ->Retire("rejected#__status__", deadline)
                  .Await()
                  .ok());
  EXPECT_EQ(client->GetNodeMap()->Size(), 0);
  EXPECT_EQ(server->GetNodeMap()->Size(), 0);
  EXPECT_TRUE(output->GetWriterAbortStatus().has_value());
  EXPECT_TRUE(client->GetStatus().ok()) << client->GetStatus();
  EXPECT_TRUE(server->GetStatus().ok()) << server->GetStatus();
  client->Abort(absl::CancelledError("Test finished")).IgnoreError();
  server->Abort(absl::CancelledError("Test finished")).IgnoreError();
}

TEST(SessionTest, CompletionDuringReceiptCreationHonorsOutputCleanup) {
  for (const bool clear : {false, true}) {
    for (const bool late : {false, true}) {
      SCOPED_TRACE(clear);
      SCOPED_TRACE(late);
      auto owner = std::make_shared<std::weak_ptr<Session>>();
      const auto nodes = nodes::NodeMap::CreateShared(
          [owner](std::string id)
              -> absl::StatusOr<std::shared_ptr<stores::ChunkStore>> {
            if (id == "call#__dispatch_status__") {
              const auto session = owner->lock();
              if (session == nullptr) {
                return absl::InternalError("Missing test Session");
              }
              if (session->GetAction("call").ok()) {
                const auto completion = session->DispatchNodeFragment(
                    {.id = "call#__status__",
                     .data = *actions::StatusToChunk(absl::OkStatus()),
                     .seq = 0,
                     .continued = false});
                const auto stored = completion.Await();
                if (!stored.ok()) {
                  return stored.status();
                }
              }
            }
            const auto store =
                stores::LocalChunkStore::CreateShared(std::move(id));
            if (!store.ok()) {
              return store.status();
            }
            return *store;
          });
      ASSERT_TRUE(nodes.ok()) << nodes.status();
      const auto session =
          *Session::CreateShared("session", {}, {}, {}, TestOptions(), *nodes);
      *owner = session;
      const auto pair = *net::InProcessWireStream::CreatePair();
      actions::ActionSchema schema;
      schema.name = "echo";
      const auto action = *actions::Action::Create(schema, "call", {}, *nodes,
                                                   pair.first, session);
      ASSERT_TRUE(action->ClearOutputsAfterRun(clear && !late).ok());
      ASSERT_TRUE(action->Call().Await().ok());
      if (late) {
        ASSERT_TRUE(action->ClearOutputsAfterRun(clear).ok());
      }
      if ((*nodes)->Contains("call#__dispatch_status__")) {
        ASSERT_TRUE(session
                        ->DispatchNodeFragment(
                            {.id = "call#__status__",
                             .data = *actions::StatusToChunk(absl::OkStatus()),
                             .seq = 0,
                             .continued = false})
                        .Await()
                        .ok());
      }
      const auto receipt = session->DispatchNodeFragment(
          {.id = "call#__dispatch_status__",
           .data = *actions::StatusToChunk(absl::OkStatus()),
           .seq = 0,
           .continued = false});
      ASSERT_TRUE(receipt.Await().ok());
      ASSERT_TRUE(action->WaitForCleanup(absl::Seconds(2)).Await().ok());
      EXPECT_EQ((*nodes)->Contains("call#__dispatch_status__"), !clear);
      session->Abort(absl::CancelledError("Test finished")).IgnoreError();
      pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
      pair.second->Abort(absl::CancelledError("Test finished")).IgnoreError();
    }
  }
}

TEST(SessionTest, FailedCallPreservesExistingReceiptAndDropsItsNewReceipt) {
  for (const bool prepared : {false, true}) {
    SCOPED_TRACE(prepared);
    const auto nodes = *nodes::NodeMap::CreateShared();
    actions::ActionSchema schema;
    schema.name = "echo";
    const auto action = *actions::Action::Create(schema, "call", {}, nodes);
    std::shared_ptr<nodes::AsyncNode> original;
    if (prepared) {
      original = *action->GetOutput("__dispatch_status__");
    }
    const auto call = action->Call().Await();
    EXPECT_EQ(call.status().code(), absl::StatusCode::kFailedPrecondition);
    const auto receipt = nodes->GetIfExists("call#__dispatch_status__");
    ASSERT_TRUE(receipt.ok()) << receipt.status();
    EXPECT_EQ(*receipt, original);
  }
}

TEST(SessionTest, FinishedStreamsReleaseTheirSessionCallbackState) {
  for (const bool abort : {false, true}) {
    SCOPED_TRACE(abort);
    auto sender = Session::CreateShared("sender", {}, {}, {}, TestOptions());
    auto receiver =
        Session::CreateShared("receiver", {}, {}, {}, TestOptions());
    ASSERT_TRUE(sender.ok()) << sender.status();
    ASSERT_TRUE(receiver.ok()) << receiver.status();
    auto pair = net::InProcessWireStream::CreatePair();
    ASSERT_TRUE(pair.ok()) << pair.status();
    auto first_released = std::make_shared<Promise<Unit>>();
    auto second_released = std::make_shared<Promise<Unit>>();
    // Observe the Session's owning references separately from the endpoint's
    // internal worker references. The deleter retains the original owner.
    const auto observed = [](std::shared_ptr<net::WireStream> original,
                             std::shared_ptr<Promise<Unit>> released) {
      auto* pointer = original.get();
      return std::shared_ptr<net::WireStream>(
          pointer,
          [original = std::move(original), released = std::move(released)](
              net::WireStream* absl_nonnull) mutable {
            original.reset();
            released->SetValue(Unit{}).IgnoreError();
          });
    };
    auto first = observed(std::move(pair->first), first_released);
    auto second = observed(std::move(pair->second), second_released);
    auto sending = (*sender)->AddStream(first, StreamMode::kStart);
    auto receiving = (*receiver)->AddStream(second, StreamMode::kAccept);
    ASSERT_TRUE(sending.ok()) << sending.status();
    ASSERT_TRUE(receiving.ok()) << receiving.status();
    ASSERT_TRUE(sending->Await(absl::Now() + absl::Seconds(3)).ok());
    ASSERT_TRUE(receiving->Await(absl::Now() + absl::Seconds(3)).ok());
    if (abort) {
      ASSERT_TRUE((*sender)->Abort(absl::CancelledError("Owner stopped")).ok());
      (*receiver)->Abort(absl::CancelledError("Owner stopped")).IgnoreError();
    } else {
      ASSERT_TRUE((*sender)->HalfClose().ok());
      ASSERT_TRUE((*receiver)->HalfClose().ok());
    }
    ASSERT_TRUE((*sender)->Done().Await(absl::Now() + absl::Seconds(3)).ok());
    ASSERT_TRUE((*receiver)->Done().Await(absl::Now() + absl::Seconds(3)).ok());
    first.reset();
    second.reset();
    EXPECT_TRUE(
        first_released->future().Await(absl::Now() + absl::Seconds(3)).ok());
    EXPECT_TRUE(
        second_released->future().Await(absl::Now() + absl::Seconds(3)).ok());
  }
}

TEST(SessionTest, DispatchesFragmentsIntoItsNodeMap) {
  auto session = *Session::CreateShared("session", {}, {}, {}, TestOptions());
  data::NodeFragment fragment{.id = "node",
                              .data = data::Chunk{.data = "payload"},
                              .seq = 0,
                              .continued = false};
  auto dispatched = session->DispatchNodeFragment(fragment).Await();
  ASSERT_TRUE(dispatched.ok()) << dispatched.status();
  EXPECT_EQ(*dispatched, 0);
  auto node = *session->GetNodeMap()->Get("node");
  auto read = node->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(read.ok()) << read.status();
  ASSERT_TRUE(read->has_value());
  EXPECT_EQ(read->value().data, "payload");
}

TEST(SessionTest, FiberDispatchesOneFragmentWithoutNestedFibers) {
  (void)thread::Fiber::Current();
  auto session = *Session::CreateShared("session", {}, {}, {}, TestOptions());
  data::WireMessage message{.node_fragments = {{
                                .id = "node",
                                .data = data::Chunk{.data = "payload"},
                                .seq = 0,
                                .continued = false,
                            }}};

  const size_t created = thread::internal::CreatedFiberCountForTesting();
  a11::Task dispatched = a11::SubmitTask(
      [session, message = std::move(message)]() mutable -> absl::Status {
        return session->DispatchWireMessage(std::move(message), nullptr)
            .Await()
            .status();
      });
  ASSERT_TRUE(dispatched.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created + 1);

  auto node = *session->GetNodeMap()->Get("node");
  auto read = node->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(read.ok()) << read.status();
  ASSERT_TRUE(read->has_value());
  EXPECT_EQ(read->value().data, "payload");
}

TEST(SessionTest, FiberDispatchesActionMessageWithoutNestedFibers) {
  (void)thread::Fiber::Current();
  auto completion = std::make_shared<a11::Promise<a11::Unit>>();
  auto registry = std::make_shared<actions::ActionRegistry>();
  actions::ActionSchema schema{.name = "hold"};
  ASSERT_TRUE(registry
                  ->Register("hold", schema,
                             [completion](std::shared_ptr<actions::Action>) {
                               return completion->future();
                             })
                  .ok());
  auto session = *Session::CreateShared("session", {}, {}, {}, TestOptions(),
                                        nullptr, registry);
  data::WireMessage message{.actions = {{.id = "action", .name = "hold"}}};

  const size_t created = thread::internal::CreatedFiberCountForTesting();
  a11::Task dispatched = a11::SubmitTask(
      [session, message = std::move(message)]() mutable -> absl::Status {
        return session->DispatchWireMessage(std::move(message), nullptr)
            .Await()
            .status();
      });
  ASSERT_TRUE(dispatched.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created + 1);

  auto action = session->GetAction("action");
  ASSERT_TRUE(action.ok()) << action.status();
  ASSERT_TRUE(completion->SetValue(a11::Unit{}).ok());
  EXPECT_TRUE((*action)->Wait(absl::Seconds(5)).Await().ok());
}

TEST(SessionTest, LocalObjectAdmissionDoesNotRequireSerialization) {
  auto receiver =
      *SessionWithRecv::CreateShared("object-receiver", {}, TestOptions());
  auto sender =
      *Session::CreateShared("object-sender", {}, {}, {}, TestOptions());
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(sender->AddStream(pair.first, StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(
      receiver->AddStream(pair.second, StreamMode::kAccept)->Await().ok());
  auto registry = std::make_shared<data::SerializationRegistry>();
  auto chunk = data::MakeChunkObject(std::string("session-object"), "string",
                                     "text/plain", registry);
  auto object = chunk.object;
  ASSERT_TRUE(sender
                  ->Send(data::WireMessage{
                      .node_fragments = {{.id = "object-node",
                                          .data = std::move(chunk)}}})
                  .ok());
  auto received = receiver->Receive(absl::Now() + absl::Seconds(3)).Await();
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(
      std::get<data::Chunk>((**received).node_fragments.front().data).object,
      object);
  sender->Abort(absl::CancelledError("Test finished")).IgnoreError();
  receiver->Abort(absl::CancelledError("Test finished")).IgnoreError();
}

TEST(SessionTest, DispatchReceiptMayFollowCompletionWithoutLosingTheStream) {
  for (const bool receipt_first : {false, true}) {
    auto client = *Session::CreateShared("client", {}, {}, {}, TestOptions());
    auto peer = *SessionWithRecv::CreateShared("peer", {}, TestOptions());
    auto pair = *net::InProcessWireStream::CreatePair();
    ASSERT_TRUE(
        client->AddStream(pair.first, StreamMode::kStart)->Await().ok());
    ASSERT_TRUE(
        peer->AddStream(pair.second, StreamMode::kAccept)->Await().ok());
    auto call =
        *actions::Action::Create({.name = "empty"}, "reordered", {},
                                 client->GetNodeMap(), pair.first, client);
    ASSERT_TRUE(call->Call().Await().ok());
    ASSERT_TRUE(peer->Receive(absl::Now() + absl::Seconds(3)).Await().ok());
    const auto status = *actions::StatusToChunk(absl::OkStatus());
    const auto receipt_id = *actions::Action::MakeNodeId(
        call->GetId(), actions::kActionDispatchStatusOutput);
    if (receipt_first) {
      ASSERT_TRUE(client
                      ->DispatchNodeFragment({.id = receipt_id,
                                              .data = status,
                                              .seq = 0,
                                              .continued = false})
                      .Await()
                      .ok());
    }
    const auto completion_id = *actions::Action::MakeNodeId(
        call->GetId(), actions::kActionStatusOutput);
    ASSERT_TRUE(client
                    ->DispatchNodeFragment({.id = completion_id,
                                            .data = status,
                                            .seq = 0,
                                            .continued = false})
                    .Await()
                    .ok());
    EXPECT_TRUE(call->Wait(absl::Seconds(3)).Await().ok());
    EXPECT_TRUE(call->WaitForDispatch(absl::Seconds(3)).Await().ok());
    EXPECT_TRUE(client->Actions().empty());
    ASSERT_TRUE(client->GetNodeMap()->Discard(receipt_id).ok());
    auto receipt = client->DispatchNodeFragment(
        {.id = receipt_id, .data = status, .seq = 0, .continued = false});
    EXPECT_TRUE(receipt.Await().ok()) << receipt.Await().status();
    EXPECT_FALSE(*client->GetNodeMap()->GetIfExists(receipt_id));
    EXPECT_TRUE(
        pair.second
            ->Send(
                {.node_fragments = {{.id = receipt_id,
                                     .data = status,
                                     .seq = 0,
                                     .continued = false},
                                    {.id = "subsequent",
                                     .data = data::Chunk{.data = "available"},
                                     .seq = 0,
                                     .continued = false}}})
            .ok());
    auto received = (*client->GetNodeMap()->Get("subsequent"))
                        ->NextChunk()
                        .Await(absl::Now() + absl::Seconds(3));
    EXPECT_TRUE(received.ok()) << received.status();
    if (received.ok()) {
      ASSERT_TRUE(received->has_value());
      EXPECT_EQ((**received).data, "available");
    }
    EXPECT_TRUE(pair.second->HalfClose().ok());
    EXPECT_TRUE(pair.first->HalfClose().ok());
    EXPECT_TRUE(pair.first->Done().Await(absl::Now() + absl::Seconds(3)).ok());
    EXPECT_TRUE(pair.first->GetStatus().ok()) << pair.first->GetStatus();
    EXPECT_TRUE(pair.second->GetStatus().ok()) << pair.second->GetStatus();
    EXPECT_FALSE(*client->GetNodeMap()->GetIfExists(receipt_id));
    client->Abort(absl::CancelledError("Test finished")).IgnoreError();
    peer->Abort(absl::CancelledError("Test finished")).IgnoreError();
  }
}

TEST(SessionTest, UnownedDispatchReceiptsStillValidateTheirPayload) {
  auto session = *Session::CreateShared("session", {}, {}, {}, TestOptions());
  const auto receipt = *actions::Action::MakeNodeId(
      "unowned", actions::kActionDispatchStatusOutput);
  auto invalid = session->DispatchNodeFragment(
      {.id = receipt, .data = data::Chunk{.data = "invalid"}});
  EXPECT_TRUE(absl::IsInvalidArgument(invalid.Await().status()));
  const auto completion =
      *actions::Action::MakeNodeId("unowned", actions::kActionStatusOutput);
  auto unknown = session->DispatchNodeFragment(
      {.id = completion,
       .data = *actions::StatusToChunk(absl::OkStatus()),
       .seq = 0,
       .continued = false});
  EXPECT_TRUE(absl::IsNotFound(unknown.Await().status()));
  EXPECT_FALSE(*session->GetNodeMap()->GetIfExists(receipt));
  EXPECT_FALSE(*session->GetNodeMap()->GetIfExists(completion));
}

TEST(SessionTest, RetiredActionCompletionIsExplicitValidatedAndBounded) {
  auto session = *Session::CreateShared("session", {}, {}, {}, TestOptions());
  EXPECT_TRUE(absl::IsInvalidArgument(session->ExpectRetiredActionStatus("")));
  EXPECT_TRUE(absl::IsInvalidArgument(
      session->ExpectRetiredActionStatus(std::string(129, 'a'))));
  ASSERT_TRUE(session->ExpectRetiredActionStatus("retired").ok());
  ASSERT_TRUE(session->ExpectRetiredActionStatus("retired").ok());
  const std::string terminal = "retired#__status__";
  auto invalid = session->DispatchNodeFragment(
      {.id = terminal, .data = data::Chunk{.data = "invalid"}});
  EXPECT_TRUE(absl::IsInvalidArgument(invalid.Await().status()));
  auto malformed = *actions::StatusToChunk(absl::OkStatus());
  malformed.data = "invalid";
  EXPECT_FALSE(
      session
          ->DispatchNodeFragment({.id = terminal, .data = std::move(malformed)})
          .Await()
          .ok());
  // A valid cancellation tail can arrive after the former caller graph was
  // replaced. It must neither poison another call nor retain mirror nodes.
  ASSERT_TRUE(session
                  ->DispatchNodeFragment({.id = "retired#operations",
                                          .data = *actions::StatusToChunk(
                                              absl::CancelledError("retired")),
                                          .seq = 0,
                                          .continued = false})
                  .Await()
                  .ok());
  EXPECT_TRUE(session->GetNodeMap()->Contains("retired#operations"));
  ASSERT_TRUE(session
                  ->DispatchNodeFragment({.id = terminal,
                                          .data = *actions::StatusToChunk(
                                              absl::CancelledError("retired")),
                                          .seq = 0,
                                          .continued = false})
                  .Await()
                  .ok());
  EXPECT_EQ(session->GetNodeMap()->Size(), 0);
  auto duplicate = session->DispatchNodeFragment(
      {.id = terminal,
       .data = *actions::StatusToChunk(absl::OkStatus()),
       .seq = 0,
       .continued = false});
  EXPECT_TRUE(absl::IsNotFound(duplicate.Await().status()));
  for (int i = 0; i < 1024; ++i) {
    ASSERT_TRUE(
        session->ExpectRetiredActionStatus(absl::StrCat("owned-", i)).ok());
  }
  EXPECT_TRUE(absl::IsResourceExhausted(
      session->ExpectRetiredActionStatus("one-too-many")));
  ASSERT_TRUE(session
                  ->DispatchNodeFragment(
                      {.id = "owned-0#__status__",
                       .data = *actions::StatusToChunk(absl::OkStatus()),
                       .seq = 0,
                       .continued = false})
                  .Await()
                  .ok());
  EXPECT_TRUE(session->ExpectRetiredActionStatus("replacement").ok());
  ASSERT_TRUE(session->Abort(absl::CancelledError("Test complete")).ok());
  EXPECT_TRUE(
      absl::IsFailedPrecondition(session->ExpectRetiredActionStatus("closed")));
}

TEST(SessionTest, RetiredPeerCancellationDoesNotAbortReplacementTransport) {
  auto cancelled = std::make_shared<Promise<Unit>>();
  auto pending = std::make_shared<Promise<Unit>>();
  auto registry = std::make_shared<actions::ActionRegistry>();
  actions::ActionSchema schema{.name = "owned-resource"};
  ASSERT_TRUE(
      registry
          ->Register(
              "owned-resource", schema,
              [cancelled, pending](std::shared_ptr<actions::Action> action) {
                auto installed = action->SetOnCancelled(
                    [cancelled](const std::shared_ptr<actions::Action>&) {
                      return cancelled->SetValue(Unit{});
                    });
                return installed.ok() ? SubmitTask([pending] {
                  return pending->future().Await().status();
                })
                                      : FailedTask(installed);
              })
          .ok());
  auto peer = *Session::CreateShared("retained-peer", {}, {}, {}, TestOptions(),
                                     nullptr, registry);
  auto client =
      *Session::CreateShared("replacement-client", {}, {}, {}, TestOptions());
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(client->ExpectRetiredActionStatus("owned-call").ok());
  ASSERT_TRUE(client->AddStream(pair.first, StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(peer->AddStream(pair.second, StreamMode::kAccept)->Await().ok());
  ASSERT_TRUE(
      peer->DispatchActionMessage(
              {.id = "owned-call", .name = "owned-resource"}, pair.second)
          .Await()
          .ok());
  auto resource = peer->GetAction("owned-call");
  ASSERT_TRUE(resource.ok());
  EXPECT_TRUE(
      absl::IsAlreadyExists(peer->ExpectRetiredActionStatus("owned-call")));
  ASSERT_TRUE(
      client
          ->Send({.actions = {{.id = "cancel-retired",
                               .name = std::string(actions::kCancelActionName),
                               .headers = {{std::string(
                                                actions::kCancelActionHeader),
                                            "owned-call"}}}}})
          .ok());
  ASSERT_TRUE(cancelled->future().Await(absl::Now() + absl::Seconds(3)).ok());
  EXPECT_TRUE(
      absl::IsCancelled((*resource)->Wait(absl::Seconds(3)).Await().status()));
  const auto sent = pair.second->Send(
      {.node_fragments = {{.id = "fresh-result",
                           .data = data::Chunk{.data = "still usable"},
                           .seq = 0,
                           .continued = false}}});
  ASSERT_TRUE(sent.ok()) << sent << " peer=" << pair.second->GetStatus()
                         << " client=" << pair.first->GetStatus();
  auto next = (*client->GetNodeMap()->Get("fresh-result"))
                  ->NextChunk()
                  .Await(absl::Now() + absl::Seconds(3));
  ASSERT_TRUE(next.ok()) << next.status();
  ASSERT_TRUE(next->has_value());
  EXPECT_EQ((**next).data, "still usable");
  EXPECT_FALSE(client->GetNodeMap()->Contains("owned-call#__status__"));
  EXPECT_EQ(client->GetNodeMap()->Size(), 1);
  EXPECT_TRUE(peer->Actions().empty());
  EXPECT_TRUE(client->HalfClose().ok());
  EXPECT_TRUE(peer->HalfClose().ok());
  EXPECT_TRUE(client->Done().Await(absl::Now() + absl::Seconds(3)).ok());
  EXPECT_TRUE(peer->Done().Await(absl::Now() + absl::Seconds(3)).ok());
}

TEST(SessionTest, ReceiveAdapterReturnsStreamIdAndSessionHalfClose) {
  auto receiver = *SessionWithRecv::CreateShared("receiver", {}, TestOptions());
  auto sender = *Session::CreateShared("sender", {}, {}, {}, TestOptions());
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(sender->AddStream(pair.first, StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(
      receiver->AddStream(pair.second, StreamMode::kAccept)->Await().ok());
  data::WireMessage message{
      .node_fragments = {{.id = "n", .data = data::Chunk{.data = "x"}}}};
  ASSERT_TRUE(sender->Send(message).ok());
  auto received =
      receiver->ReceiveWithStreamId(absl::Now() + absl::Seconds(5)).Await();
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(received->value().message, message);
  EXPECT_EQ(received->value().stream_id, pair.second->GetId());

  ASSERT_TRUE(sender->HalfClose().ok());
  auto eof = receiver->Receive(absl::Now() + absl::Seconds(5)).Await();
  ASSERT_TRUE(eof.ok()) << eof.status();
  EXPECT_FALSE(eof->has_value());
}

TEST(SessionTest, CancelledReceiveDoesNotConsumeALaterMessage) {
  auto receiver = *SessionWithRecv::CreateShared("receiver", {}, TestOptions());
  auto sender = *Session::CreateShared("sender", {}, {}, {}, TestOptions());
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(sender->AddStream(pair.first, StreamMode::kStart)->Await().ok());
  ASSERT_TRUE(
      receiver->AddStream(pair.second, StreamMode::kAccept)->Await().ok());
  const data::WireMessage message{
      .node_fragments = {
          {.id = "after-cancel", .data = data::Chunk{.data = "message"}}}};
  ASSERT_TRUE(sender->Send(message).ok());
  const auto initial =
      receiver->Receive(absl::Now() + absl::Seconds(2)).Await();
  ASSERT_TRUE(initial.ok()) << initial.status();
  ASSERT_TRUE(initial->has_value());
  EXPECT_EQ(**initial, message);
  for (int index = 0; index < 128; ++index) {
    auto cancelled = receiver->Receive();
    thread::SleepFor(absl::Milliseconds(1));
    ASSERT_TRUE(cancelled.Cancel().ok());
    ASSERT_TRUE(sender->Send(message).ok());
    const auto next = receiver->Receive(absl::Now() + absl::Seconds(2)).Await();
    if (!next.ok()) {
      receiver->Abort(absl::CancelledError("test cleanup")).IgnoreError();
      sender->Abort(absl::CancelledError("test cleanup")).IgnoreError();
    }
    ASSERT_TRUE(next.ok()) << "iteration=" << index << " " << next.status();
    ASSERT_TRUE(next->has_value());
    EXPECT_EQ(**next, message);
    EXPECT_TRUE(absl::IsCancelled(cancelled.Await().status()));
  }
  receiver->Abort(absl::CancelledError("test cleanup")).IgnoreError();
  sender->Abort(absl::CancelledError("test cleanup")).IgnoreError();
}

TEST(SessionTest, AbortStatusPrecedesDoneCallback) {
  absl::Status observed;
  bool closed = false;
  OnSessionStreamDone on_done = [&observed, &closed](
                                    const std::shared_ptr<net::WireStream>&,
                                    const std::shared_ptr<Session>& session) {
    observed = session->GetStatus();
    closed = session->IsClosed();
    return a11::ReadyTask();
  };
  auto receiver =
      *Session::CreateShared("receiver", {}, on_done, {}, TestOptions());
  auto sender = *Session::CreateShared("sender", {}, {}, {}, TestOptions());
  auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(sender->AddStream(pair.first)->Await().ok());
  ASSERT_TRUE(
      receiver->AddStream(pair.second, StreamMode::kAccept)->Await().ok());
  ASSERT_TRUE(sender->Abort(absl::DataLossError("session failed")).ok());
  ASSERT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(observed.code(), absl::StatusCode::kAborted);
  EXPECT_TRUE(closed);
}

TEST(SessionTest, MultiFragmentSyncWireMessageDispatchesWithoutNestedFibers) {
  (void)thread::Fiber::Current();
  auto session =
      *Session::CreateShared("multi-sync", {}, {}, {}, TestOptions());
  const data::Chunk close_chunk =
      *data::MakeStatusChunk(absl::OkStatus(), /*closing=*/true);
  data::WireMessage message;
  for (int i = 0; i < 4; ++i) {
    const std::string id = absl::StrCat("stream-", i);
    message.node_fragments.push_back(data::NodeFragment{
        .id = id,
        .data = data::Chunk{.data = absl::StrCat("v0-", i)},
        .seq = 0,
        .continued = true,
    });
    message.node_fragments.push_back(data::NodeFragment{
        .id = id,
        .data = data::Chunk{.data = absl::StrCat("v1-", i)},
        .seq = 1,
        .continued = false,
    });
    message.node_fragments.push_back(data::NodeFragment{
        .id = id,
        .data = close_chunk,
        .seq = 0,
        .continued = false,
    });
  }

  const size_t created = thread::internal::CreatedFiberCountForTesting();
  a11::Task dispatched = a11::SubmitTask(
      [session, message = std::move(message)]() mutable -> absl::Status {
        return session->DispatchWireMessage(std::move(message), nullptr)
            .Await()
            .status();
      });
  ASSERT_TRUE(dispatched.Await(absl::Now() + absl::Seconds(5)).ok());
  // Only the single outer SubmitTask fiber should have been created; zero
  // nested fibers from RunAllToCompletion for sync LocalChunkStore nodes.
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created + 1);

  for (int i = 0; i < 4; ++i) {
    auto node = *session->GetNodeMap()->Get(absl::StrCat("stream-", i));
    auto first = node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(first.ok() && first->has_value());
    EXPECT_EQ((**first).data, absl::StrCat("v0-", i));
    auto second = node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(second.ok() && second->has_value());
    EXPECT_EQ((**second).data, absl::StrCat("v1-", i));
    auto eof = node->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(eof.ok());
    EXPECT_FALSE(eof->has_value());
  }
}

class DeferredPutChunkStore final : public stores::ChunkStore {
 public:
  DeferredPutChunkStore(
      std::shared_ptr<stores::ChunkStore> backing, a11::Task gate,
      std::optional<std::uint32_t> fail_seq,
      std::vector<std::uint32_t>* absl_nullable put_order = nullptr)
      : backing_(std::move(backing)),
        gate_(std::move(gate)),
        fail_seq_(fail_seq),
        put_order_(put_order) {}

  bool HoldsObjects() const override { return backing_->HoldsObjects(); }

  Future<data::NodeFragment> Get(std::uint32_t seq,
                                 absl::Time deadline) override {
    return backing_->Get(seq, deadline);
  }

  Future<data::NodeFragment> GetByArrivalOrder(std::uint64_t order,
                                               absl::Time deadline) override {
    return backing_->GetByArrivalOrder(order, deadline);
  }

  Future<std::vector<std::optional<data::NodeFragment>>> Next(
      absl::Time deadline, size_t limit) override {
    return backing_->Next(deadline, limit);
  }

  Future<std::uint32_t> Put(data::NodeFragment fragment) override {
    return a11::ThenAsync(
        PutMany({std::move(fragment)}),
        [](const absl::StatusOr<std::vector<std::uint32_t>>& seqs)
            -> Future<std::uint32_t> {
          if (!seqs.ok()) {
            return FailedFuture<std::uint32_t>(seqs.status());
          }
          return ReadyFuture<std::uint32_t>(seqs->front());
        });
  }

  Future<std::vector<std::uint32_t>> PutMany(
      std::vector<data::NodeFragment> fragments) override {
    return a11::ThenAsync(
        gate_,
        [backing = backing_, fail_seq = fail_seq_, put_order = put_order_,
         fragments = std::move(fragments)](const absl::StatusOr<a11::Unit>&)
            -> Future<std::vector<std::uint32_t>> {
          for (const data::NodeFragment& frag : fragments) {
            if (put_order != nullptr && frag.seq.has_value()) {
              put_order->push_back(*frag.seq);
            }
            if (fail_seq.has_value() && frag.seq == fail_seq) {
              return FailedFuture<std::vector<std::uint32_t>>(
                  absl::DataLossError("injected async put failure"));
            }
          }
          return backing->PutMany(std::move(fragments));
        });
  }

  Future<data::NodeFragment> ClearData(std::uint32_t seq) override {
    return backing_->ClearData(seq);
  }

  Future<std::uint32_t> GetSeqForArrivalOrder(std::uint64_t order) override {
    return backing_->GetSeqForArrivalOrder(order);
  }

  Future<std::optional<std::uint32_t>> GetFinalSeq() override {
    return backing_->GetFinalSeq();
  }

  Future<std::optional<absl::Status>> GetWriteStatus() override {
    return backing_->GetWriteStatus();
  }

  Future<absl::Status> CloseWritesWithStatus(
      absl::Status status, bool return_status_if_already_closed) override {
    return backing_->CloseWritesWithStatus(std::move(status),
                                           return_status_if_already_closed);
  }

  Future<size_t> Size() override { return backing_->Size(); }

  absl::StatusOr<std::string> GetId() const override {
    return backing_->GetId();
  }

 private:
  std::shared_ptr<stores::ChunkStore> backing_;
  a11::Task gate_;
  std::optional<std::uint32_t> fail_seq_;
  std::vector<std::uint32_t>* absl_nullable put_order_;
};

TEST(SessionTest, MultiFragmentMixedSyncAndAsyncPreservesOrderAndErrors) {
  auto async_gate = std::make_shared<a11::Promise<a11::Unit>>();
  a11::Task gate_future = async_gate->future();
  std::vector<std::uint32_t> async_a_order;
  auto node_map = *nodes::NodeMap::CreateShared(
      [gate_future, &async_a_order](std::string id)
          -> absl::StatusOr<std::shared_ptr<stores::ChunkStore>> {
        ABSL_ASSIGN_OR_RETURN(std::shared_ptr<stores::LocalChunkStore> backing,
                              stores::LocalChunkStore::CreateShared(id));
        if (id == "async-a") {
          return std::make_shared<DeferredPutChunkStore>(
              std::move(backing), gate_future, std::nullopt, &async_a_order);
        }
        if (id == "async-b") {
          return std::make_shared<DeferredPutChunkStore>(
              std::move(backing), gate_future, /*fail_seq=*/0);
        }
        return backing;
      });

  auto session = *Session::CreateShared("mixed", {}, {}, {}, TestOptions(),
                                        node_map, nullptr);

  // Track an active action whose input node is already closed so a rejected
  // fragment cancels it.
  auto cancelled = std::make_shared<a11::Promise<a11::Unit>>();
  auto hold = std::make_shared<a11::Promise<a11::Unit>>();
  actions::ActionSchema schema{.name = "hold"};
  auto act = *actions::Action::Create(
      schema, "act-fail",
      [cancelled, hold](std::shared_ptr<actions::Action> action) {
        (void)action->SetOnCancelled(
            [cancelled](std::shared_ptr<actions::Action>) {
              return cancelled->SetValue(a11::Unit{});
            });
        return hold->future();
      },
      node_map, nullptr, session);
  ASSERT_TRUE(act->Run().ok());
  auto closed_input = *node_map->Get("act-fail#input");
  ASSERT_TRUE(closed_input->Close().Await().ok());

  data::WireMessage message;
  // Index 0: async-a seq 0 (succeeds asynchronously after gate)
  message.node_fragments.push_back(data::NodeFragment{
      .id = "async-a",
      .data = data::Chunk{.data = "first"},
      .seq = 0,
      .continued = true,
  });
  // Index 1: async-b seq 0 (fails asynchronously after gate, AFTER index 4)
  message.node_fragments.push_back(data::NodeFragment{
      .id = "async-b",
      .data = data::Chunk{.data = "bad-async"},
      .seq = 0,
      .continued = false,
  });
  // Index 2: sync-a seq 0 (succeeds synchronously)
  message.node_fragments.push_back(data::NodeFragment{
      .id = "sync-a",
      .data = data::Chunk{.data = "sync-ok-a"},
      .seq = 0,
      .continued = false,
  });
  // Index 3: async-a seq 1 (must wait for index 0 on same node and succeed)
  message.node_fragments.push_back(data::NodeFragment{
      .id = "async-a",
      .data = data::Chunk{.data = "second"},
      .seq = 1,
      .continued = false,
  });
  // Index 4: act-fail#input (fails synchronously before gate, cancels act-fail)
  message.node_fragments.push_back(data::NodeFragment{
      .id = "act-fail#input",
      .data = data::Chunk{.data = "rejected"},
      .seq = 0,
      .continued = false,
  });
  // Index 5: sync-b seq 0 (succeeds synchronously)
  message.node_fragments.push_back(data::NodeFragment{
      .id = "sync-b",
      .data = data::Chunk{.data = "sync-ok-b"},
      .seq = 0,
      .continued = false,
  });

  // Run DispatchWireMessage on its own fiber so the test fiber can release
  // async_gate while async fragments are pending.
  a11::Task dispatched = a11::SubmitTask(
      [session, message = std::move(message)]() mutable -> absl::Status {
        return session->DispatchWireMessage(std::move(message), nullptr)
            .Await()
            .status();
      });
  // Sync failure at index 4 cancels act-fail even before async gate releases.
  EXPECT_TRUE(cancelled->future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(async_gate->SetValue(a11::Unit{}).ok());
  const absl::Status result =
      dispatched.Await(absl::Now() + absl::Seconds(5)).status();
  ASSERT_FALSE(result.ok());

  // Deterministic element-order failure reporting: index 1 then index 4,
  // even though sync index 4 failed before async index 1 settled.
  const nlohmann::json details = StatusDetails(result);
  ASSERT_TRUE(details.is_array());
  ASSERT_EQ(details.size(), 2u);
  EXPECT_EQ(details[0]["element_type"], "node_fragment");
  EXPECT_EQ(details[0]["element_index"], 1u);
  EXPECT_EQ(details[1]["element_type"], "node_fragment");
  EXPECT_EQ(details[1]["element_index"], 4u);

  hold->SetValue(a11::Unit{}).IgnoreError();

  // Per-node ordering preserved for async-a.
  EXPECT_EQ(async_a_order, (std::vector<std::uint32_t>{0u, 1u}));

  // Sync and async succeeding fragments were all delivered intact.
  auto sa = (*node_map->Get("sync-a"))->NextChunk().Await();
  ASSERT_TRUE(sa.ok() && sa->has_value());
  EXPECT_EQ((**sa).data, "sync-ok-a");
  auto sb = (*node_map->Get("sync-b"))->NextChunk().Await();
  ASSERT_TRUE(sb.ok() && sb->has_value());
  EXPECT_EQ((**sb).data, "sync-ok-b");
  auto aa0 = (*node_map->Get("async-a"))->NextChunk().Await();
  ASSERT_TRUE(aa0.ok() && aa0->has_value());
  EXPECT_EQ((**aa0).data, "first");
  auto aa1 = (*node_map->Get("async-a"))->NextChunk().Await();
  ASSERT_TRUE(aa1.ok() && aa1->has_value());
  EXPECT_EQ((**aa1).data, "second");
  session->Abort(absl::CancelledError("Test finished")).IgnoreError();
}

#if !defined(__EMSCRIPTEN__)
// Spawns 8 concurrent OS threads; Emscripten runs a single pthread worker.
TEST(SessionTest,
     ConcurrentInProcessCallCancelStormKeepsSessionAndWireStreamHealthy) {
  auto registry = std::make_shared<actions::ActionRegistry>();

  actions::ActionSchema stream_schema;
  stream_schema.name = "stream_reply";
  stream_schema.outputs.emplace("result",
                                actions::ActionPortSchema{
                                    .name = "result",
                                    .type = "application/octet-stream",
                                });
  ASSERT_TRUE(
      registry
          ->Register(
              stream_schema.name, stream_schema,
              [](std::shared_ptr<actions::Action> action) -> a11::Task {
                return a11::SubmitTask([action = std::move(
                                            action)]() -> absl::Status {
                  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<nodes::AsyncNode> out,
                                        action->GetOutput("result"));
                  for (std::uint32_t seq = 0; seq < 4; ++seq) {
                    if (action->Cancelled()) {
                      return absl::CancelledError("Handler cancelled");
                    }
                    const absl::Status put =
                        out->PutChunk(
                               data::Chunk{.data = absl::StrCat("chunk-", seq)},
                               seq, /*final=*/seq == 3)
                            .Await()
                            .status();
                    if (!put.ok()) {
                      return put;
                    }
                    if ((seq % 2) == 0) {
                      thread::SleepFor(absl::Microseconds(100));
                    }
                  }
                  return out->Close().Await().status();
                });
              })
          .ok());

  actions::ActionSchema fast_schema;
  fast_schema.name = "fast_reply";
  fast_schema.outputs.emplace("result", actions::ActionPortSchema{
                                            .name = "result",
                                            .type = "application/octet-stream",
                                            .unary = true,
                                        });
  ASSERT_TRUE(
      registry
          ->Register(fast_schema.name, fast_schema,
                     [](std::shared_ptr<actions::Action> action) -> a11::Task {
                       return a11::SubmitTask([action = std::move(
                                                   action)]() -> absl::Status {
                         ABSL_ASSIGN_OR_RETURN(
                             std::shared_ptr<nodes::AsyncNode> out,
                             action->GetOutput("result"));
                         return out
                             ->Finalize(data::Chunk{.data = "fast-ok"},
                                        {.wait = true, .close = true, .seq = 0})
                             .Await()
                             .status();
                       });
                     })
          .ok());

  std::atomic<int> client_stream_done{0};
  std::atomic<int> server_stream_done{0};
  auto client = *Session::CreateShared(
      "client-storm", {},
      [&](std::shared_ptr<net::WireStream>, std::shared_ptr<Session>) {
        client_stream_done.fetch_add(1, std::memory_order_relaxed);
        return a11::ReadyTask();
      },
      {}, TestOptions());
  auto server = *Session::CreateShared(
      "server-storm", {},
      [&](std::shared_ptr<net::WireStream>, std::shared_ptr<Session>) {
        server_stream_done.fetch_add(1, std::memory_order_relaxed);
        return a11::ReadyTask();
      },
      {}, TestOptions(), nullptr, registry);

  const auto pair = *net::InProcessWireStream::CreatePair();
  ASSERT_TRUE(client->AddStream(pair.first, StreamMode::kStart)
                  ->Await(absl::Now() + absl::Seconds(5))
                  .ok());
  ASSERT_TRUE(server->AddStream(pair.second, StreamMode::kAccept)
                  ->Await(absl::Now() + absl::Seconds(5))
                  .ok());

  constexpr int kWorkers = 8;
  constexpr int kIterationsPerWorker = 40;
  std::atomic<int> unexpected_call_errors{0};
  std::atomic<int> cleanup_timeouts{0};

  std::vector<std::thread> workers;
  workers.reserve(kWorkers);
  for (int worker = 0; worker < kWorkers; ++worker) {
    workers.emplace_back([&, worker] {
      for (int i = 0; i < kIterationsPerWorker; ++i) {
        const int idx = worker * kIterationsPerWorker + i;
        const bool fast = (idx % 2) == 0;
        const actions::ActionSchema& schema =
            fast ? fast_schema : stream_schema;
        auto made = actions::Action::Create(
            schema, absl::StrCat("storm-", worker, "-", i), {},
            client->GetNodeMap(), pair.first, client);
        if (!made.ok()) {
          unexpected_call_errors.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        std::shared_ptr<actions::Action> action = *std::move(made);
        if ((idx % 3) == 0) {
          action->ClearOutputsAfterRun().IgnoreError();
        }
        const int race_mode = idx % 3;
        if (race_mode == 0) {
          // Concurrent Call() vs Cancel() across threads (kPreparing/kSending).
          std::atomic<bool> go{false};
          a11::Task canceller = a11::SubmitTask([action, &go]() {
            while (!go.load(std::memory_order_acquire)) {}
            return action->Cancel();
          });
          go.store(true, std::memory_order_release);
          absl::Status call_status =
              action->Call().Await(absl::Now() + absl::Seconds(5)).status();
          (void)canceller.Await(absl::Now() + absl::Seconds(5));
          if (!call_status.ok() && !absl::IsCancelled(call_status)) {
            unexpected_call_errors.fetch_add(1, std::memory_order_relaxed);
          }
        } else if (race_mode == 1) {
          // Cancel immediately after Call() returns.
          absl::Status call_status =
              action->Call().Await(absl::Now() + absl::Seconds(5)).status();
          if (!call_status.ok()) {
            unexpected_call_errors.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          action->Cancel().IgnoreError();
        } else {
          // Cancel mid-stream while #result fragments and close markers arrive.
          absl::Status call_status =
              action->Call().Await(absl::Now() + absl::Seconds(5)).status();
          if (!call_status.ok()) {
            unexpected_call_errors.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          auto out = action->GetOutput("result");
          if (out.ok()) {
            (void)(*out)->NextChunk().Await(absl::Now() +
                                            absl::Milliseconds(5));
          }
          action->Cancel().IgnoreError();
        }
        const absl::Status cleaned =
            action->WaitForCleanup(absl::Seconds(5)).Await().status();
        if (!cleaned.ok()) {
          cleanup_timeouts.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  for (std::thread& worker : workers) {
    worker.join();
  }

  EXPECT_EQ(unexpected_call_errors.load(), 0);
  EXPECT_EQ(cleanup_timeouts.load(), 0);
  EXPECT_EQ(client_stream_done.load(), 0);
  EXPECT_EQ(server_stream_done.load(), 0);
  EXPECT_TRUE(pair.first->GetStatus().ok()) << pair.first->GetStatus();
  EXPECT_TRUE(pair.second->GetStatus().ok()) << pair.second->GetStatus();

  // Verify the multiplexed Session and WireStream still accept normal RPCs.
  auto follow_up =
      *actions::Action::Create(fast_schema, "storm-followup", {},
                               client->GetNodeMap(), pair.first, client);
  ASSERT_TRUE(follow_up->Call().Await(absl::Now() + absl::Seconds(5)).ok());
  auto out = *follow_up->GetOutput("result");
  auto reply = out->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(reply.ok()) << reply.status();
  ASSERT_TRUE(reply->has_value());
  EXPECT_EQ((**reply).data, "fast-ok");
  ASSERT_TRUE(follow_up->Wait(absl::Seconds(5)).Await().ok());

  client->Abort(absl::CancelledError("Test finished")).IgnoreError();
  server->Abort(absl::CancelledError("Test finished")).IgnoreError();
  pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
  pair.second->Abort(absl::CancelledError("Test finished")).IgnoreError();
}
#endif  // !defined(__EMSCRIPTEN__)

TEST(SessionTest,
     PartialOutgoingSendFailureRetiresActionStatusWithoutAbortingStream) {
  class FailSecondSendStream final : public net::WireStream {
   public:
    explicit FailSecondSendStream(std::shared_ptr<net::WireStream> inner)
        : inner_(std::move(inner)) {}

    bool PreservesObjects() const override {
      return inner_->PreservesObjects();
    }

    absl::Status Send(data::WireMessage message) override {
      return SendValidated(std::move(message));
    }

    absl::Status SendValidated(data::WireMessage message) override {
      const int n = sends_.fetch_add(1, std::memory_order_relaxed);
      if (fail_next_ && n == fail_index_) {
        return absl::UnavailableError("Injected second-frame send failure");
      }
      return inner_->SendValidated(std::move(message));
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

    bool ValidatesIncomingMessages() const override {
      return inner_->ValidatesIncomingMessages();
    }

    void FailAtSendIndex(int index) {
      fail_index_ = index;
      fail_next_ = true;
    }

   private:
    std::shared_ptr<net::WireStream> inner_;
    std::atomic<int> sends_{0};
    int fail_index_ = -1;
    bool fail_next_ = false;
  };

  auto registry = std::make_shared<actions::ActionRegistry>();
  actions::ActionSchema schema;
  schema.name = "big_input_echo";
  schema.inputs.emplace("in", actions::ActionPortSchema{
                                  .name = "in",
                                  .type = "application/octet-stream",
                              });
  schema.outputs.emplace("out", actions::ActionPortSchema{
                                    .name = "out",
                                    .type = "application/octet-stream",
                                    .unary = true,
                                });
  ASSERT_TRUE(
      registry
          ->Register(schema.name, schema,
                     [](std::shared_ptr<actions::Action> action) -> a11::Task {
                       return a11::SubmitTask([action = std::move(
                                                   action)]() -> absl::Status {
                         ABSL_ASSIGN_OR_RETURN(
                             std::shared_ptr<nodes::AsyncNode> out,
                             action->GetOutput("out"));
                         return out
                             ->Finalize(data::Chunk{.data = "server-done"},
                                        {.wait = true, .close = true, .seq = 0})
                             .Await()
                             .status();
                       });
                     })
          .ok());

  SessionOptions opts = TestOptions();
  opts.max_single_message_size = 512;

  std::atomic<int> client_stream_done{0};
  auto client = *Session::CreateShared(
      "client-partial", {},
      [&](std::shared_ptr<net::WireStream>, std::shared_ptr<Session>) {
        client_stream_done.fetch_add(1, std::memory_order_relaxed);
        return a11::ReadyTask();
      },
      {}, opts);
  auto server = *Session::CreateShared("server-partial", {}, {}, {}, opts,
                                       nullptr, registry);

  const auto pair = *net::InProcessWireStream::CreatePair();
  auto wrapped_client_stream =
      std::make_shared<FailSecondSendStream>(pair.first);
  ASSERT_TRUE(client->AddStream(wrapped_client_stream, StreamMode::kStart)
                  ->Await(absl::Now() + absl::Seconds(5))
                  .ok());
  ASSERT_TRUE(server->AddStream(pair.second, StreamMode::kAccept)
                  ->Await(absl::Now() + absl::Seconds(5))
                  .ok());

  // Populate two chunks whose combined size forces PackFragmentsRespectingLimit
  // to split outgoing into at least 2 WireMessages (ActionMessage in [0],
  // piggybacked input fragment in [1]).
  auto broken =
      *actions::Action::Create(schema, "partial-call", {}, client->GetNodeMap(),
                               wrapped_client_stream, client);
  auto input_node = *broken->GetInput("in");
  ASSERT_TRUE(
      input_node->PutChunk(data::Chunk{.data = std::string(300, 'a')}, 0, false)
          .Await()
          .ok());
  ASSERT_TRUE(
      input_node->PutChunk(data::Chunk{.data = std::string(300, 'b')}, 1, true)
          .Await()
          .ok());
  ASSERT_TRUE(input_node->Close().Await().ok());

  wrapped_client_stream->FailAtSendIndex(1);
  absl::Status call_status =
      broken->Call().Await(absl::Now() + absl::Seconds(5)).status();
  ASSERT_EQ(call_status.code(), absl::StatusCode::kUnavailable);

  // Give the server time to finish "partial-call" and send back its
  // partial-call#__status__ frame. The client session must absorb it via
  // retired_action_statuses without aborting the WireStream.
  thread::SleepFor(absl::Milliseconds(50));
  EXPECT_EQ(client_stream_done.load(), 0);
  EXPECT_TRUE(pair.first->GetStatus().ok()) << pair.first->GetStatus();

  // Subsequent action on the same session and stream must succeed cleanly.
  auto ok_action = *actions::Action::Create(schema, "healthy-after-partial", {},
                                            client->GetNodeMap(),
                                            wrapped_client_stream, client);
  auto ok_input = *ok_action->GetInput("in");
  ASSERT_TRUE(ok_input->Finalize(data::Chunk{.data = "ok"}, {.wait = true})
                  .Await()
                  .ok());
  ASSERT_TRUE(ok_action->Call().Await(absl::Now() + absl::Seconds(5)).ok());
  auto out = *ok_action->GetOutput("out");
  auto reply = out->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(reply.ok()) << reply.status();
  ASSERT_TRUE(reply->has_value());
  EXPECT_EQ((**reply).data, "server-done");
  ASSERT_TRUE(ok_action->Wait(absl::Seconds(5)).Await().ok());

  client->Abort(absl::CancelledError("Test finished")).IgnoreError();
  server->Abort(absl::CancelledError("Test finished")).IgnoreError();
  pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
  pair.second->Abort(absl::CancelledError("Test finished")).IgnoreError();
}

}  // namespace
}  // namespace a11::service
