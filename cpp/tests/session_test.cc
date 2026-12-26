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

#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include <absl/base/thread_annotations.h>
#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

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

}  // namespace
}  // namespace a11::service
