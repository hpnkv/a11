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

#include "a11/stores/chunk_store_writer.h"

#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/executor.h"
#include "a11/data/types.h"
#include "a11/net/in_process_wire_stream.h"
#include "a11/net/wire_stream.h"
#include "a11/net/wire_stream_with_recv.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "a11/stores/local_chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/introspect.h"
#include "thread/select.h"

namespace a11::stores {
namespace {

class ControlledCloseStore final : public ChunkStore {
 public:
  explicit ControlledCloseStore(
      std::shared_ptr<ChunkStore> store, absl::Status failure,
      std::shared_ptr<a11::Promise<absl::Status>> first_close = {})
      : store_(std::move(store)),
        failure_(std::move(failure)),
        first_close_(std::move(first_close)) {}

  a11::Future<data::NodeFragment> Get(std::uint32_t seq,
                                      absl::Time deadline) override {
    return store_->Get(seq, deadline);
  }

  a11::Future<data::NodeFragment> GetByArrivalOrder(
      std::uint64_t arrival_order, absl::Time deadline) override {
    return store_->GetByArrivalOrder(arrival_order, deadline);
  }

  a11::Future<std::vector<std::optional<data::NodeFragment>>> Next(
      absl::Time deadline, size_t limit) override {
    return store_->Next(deadline, limit);
  }

  a11::Future<std::uint32_t> Put(data::NodeFragment fragment) override {
    return store_->Put(std::move(fragment));
  }

  a11::Future<std::vector<std::uint32_t>> PutMany(
      std::vector<data::NodeFragment> fragments) override {
    return store_->PutMany(std::move(fragments));
  }

  a11::Future<data::NodeFragment> ClearData(std::uint32_t seq) override {
    return store_->ClearData(seq);
  }

  a11::Future<std::uint32_t> GetSeqForArrivalOrder(
      std::uint64_t arrival_order) override {
    return store_->GetSeqForArrivalOrder(arrival_order);
  }

  a11::Future<std::optional<std::uint32_t>> GetFinalSeq() override {
    return store_->GetFinalSeq();
  }

  a11::Future<absl::Status> CloseWritesWithStatus(
      absl::Status status, bool return_status_if_already_closed) override {
    close_statuses_.push_back(status);
    if (close_statuses_.size() == 1) {
      if (first_close_ != nullptr) {
        return first_close_->future();
      }
      return a11::FailedFuture<absl::Status>(failure_);
    }
    return store_->CloseWritesWithStatus(std::move(status),
                                         return_status_if_already_closed);
  }

  a11::Future<size_t> Size() override { return store_->Size(); }

  absl::StatusOr<std::string> GetId() const override { return store_->GetId(); }

  [[nodiscard]] const std::vector<absl::Status>& close_statuses() const {
    return close_statuses_;
  }

 private:
  const std::shared_ptr<ChunkStore> store_;
  const absl::Status failure_;
  const std::shared_ptr<a11::Promise<absl::Status>> first_close_;
  std::vector<absl::Status> close_statuses_;
};

class CountingSendStream final : public net::WireStream {
 public:
  absl::Status Send(data::WireMessage message) override {
    thread::MutexLock lock(&mu_);
    ++sends_;
    for (const auto& fragment : message.node_fragments) {
      if (fragment.seq.has_value()) {
        sequences_.push_back(*fragment.seq);
      }
    }
    last_message_ = std::move(message);
    return absl::OkStatus();
  }

  [[nodiscard]] std::optional<data::WireMessage> last_message() const {
    thread::MutexLock lock(&mu_);
    return last_message_;
  }

  [[nodiscard]] size_t sends() const {
    thread::MutexLock lock(&mu_);
    return sends_;
  }

  [[nodiscard]] std::vector<std::uint32_t> sequences() const {
    thread::MutexLock lock(&mu_);
    return sequences_;
  }

  a11::Task Start(net::OnMessage, net::OnDone) override {
    return a11::ReadyTask();
  }

  a11::Task Accept(net::OnMessage, net::OnDone) override {
    return a11::ReadyTask();
  }

  absl::Status HalfClose(data::ByteMap) override { return absl::OkStatus(); }

  a11::Task DrainOutgoingMessages() override { return a11::ReadyTask(); }

  absl::Status Abort(absl::Status) override { return absl::OkStatus(); }

  absl::Status SetDeadline(absl::Time) override { return absl::OkStatus(); }

  [[nodiscard]] absl::Time deadline() const override {
    return absl::InfiniteFuture();
  }

  [[nodiscard]] absl::Status GetStatus() const override {
    return absl::OkStatus();
  }

  [[nodiscard]] std::optional<data::ByteMap> GetTrailers() const override {
    return std::nullopt;
  }

  [[nodiscard]] std::string GetId() const override { return "gated-stream"; }

  [[nodiscard]] void* absl_nullable GetImpl() const override { return nullptr; }

 private:
  mutable thread::Mutex mu_;
  size_t sends_ ABSL_GUARDED_BY(mu_) = 0;
  std::vector<std::uint32_t> sequences_ ABSL_GUARDED_BY(mu_);
  std::optional<data::WireMessage> last_message_ ABSL_GUARDED_BY(mu_);
};

struct EncodeGate {
  thread::PermanentEvent entered;
  thread::PermanentEvent release;
};

class EncodedOnDemand final : public data::ChunkObject {
 public:
  explicit EncodedOnDemand(std::shared_ptr<int> encodes, bool fail = false,
                           std::shared_ptr<EncodeGate> gate = {})
      : encodes_(std::move(encodes)), fail_(fail), gate_(std::move(gate)) {}

  [[nodiscard]] std::string_view tag() const override { return "test.Value"; }

  [[nodiscard]] std::string_view mimetype() const override {
    return "text/plain";
  }

  absl::StatusOr<data::Bytes> Encode() const override {
    if (gate_ != nullptr) {
      gate_->entered.Notify();
      (void)thread::Select({gate_->release.OnEvent()});
    }
    ++*encodes_;
    if (fail_) {
      return absl::InvalidArgumentError("Test encoding failure");
    }
    return std::string("wire bytes");
  }

  [[nodiscard]] size_t ApproxBytes() const override { return 32; }

  [[nodiscard]] const void* absl_nonnull address() const override {
    return this;
  }

 private:
  std::shared_ptr<int> encodes_;
  bool fail_ = false;
  std::shared_ptr<EncodeGate> gate_;
};

/// A stream whose every Send fails, standing in for an unreachable peer.
class FailingSendStream final : public net::WireStream {
 public:
  explicit FailingSendStream(absl::Status failure)
      : failure_(std::move(failure)) {}

  absl::Status Send(data::WireMessage) override { return failure_; }

  a11::Task Start(net::OnMessage, net::OnDone) override {
    return a11::ReadyTask();
  }

  a11::Task Accept(net::OnMessage, net::OnDone) override {
    return a11::ReadyTask();
  }

  absl::Status HalfClose(data::ByteMap) override { return absl::OkStatus(); }

  a11::Task DrainOutgoingMessages() override { return a11::ReadyTask(); }

  absl::Status Abort(absl::Status) override { return absl::OkStatus(); }

  absl::Status SetDeadline(absl::Time) override { return absl::OkStatus(); }

  [[nodiscard]] absl::Time deadline() const override {
    return absl::InfiniteFuture();
  }

  [[nodiscard]] absl::Status GetStatus() const override { return failure_; }

  [[nodiscard]] std::optional<data::ByteMap> GetTrailers() const override {
    return std::nullopt;
  }

  [[nodiscard]] std::string GetId() const override {
    return "failing-send-stream";
  }

  [[nodiscard]] void* absl_nullable GetImpl() const override { return nullptr; }

 private:
  const absl::Status failure_;
};

TEST(ChunkStoreWriterTest, BatchesAndClosesStore) {
  auto store = *LocalChunkStore::CreateShared("writer");
  auto writer = *ChunkStoreWriter::Create(
      store, ChunkStoreWriterOptions{.max_chunks_to_write_at_once = 3});
  auto first = writer->PutChunk(data::Chunk{.data = "a"});
  auto second = writer->PutChunk(data::Chunk{.data = "b"});
  auto third = writer->PutChunk(data::Chunk{.data = "c"}, std::nullopt, true);
  EXPECT_EQ(*first.Await(), 0);
  EXPECT_EQ(*second.Await(), 1);
  EXPECT_EQ(*third.Await(), 2);
  EXPECT_TRUE(writer->DrainAndClose().Await().ok());
  ASSERT_TRUE(writer->GetStatus().has_value());
  EXPECT_TRUE(writer->GetStatus()->ok());
}

TEST(ChunkStoreWriterTest, AdmissionWaitsOnlyWhenBufferIsFull) {
  auto store = *LocalChunkStore::CreateShared("writer-admission");
  auto writer = *ChunkStoreWriter::Create(
      store, ChunkStoreWriterOptions{.num_chunks_to_buffer = 1});
  auto first = writer->EnqueueChunk(data::Chunk{.data = "a"}, std::nullopt,
                                    false, false);
  auto second =
      writer->EnqueueChunk(data::Chunk{.data = "b"}, std::nullopt, true, false);
  EXPECT_TRUE(first.admitted.IsReady());
  EXPECT_FALSE(second.admitted.IsReady());

  writer->Flush();
  EXPECT_TRUE(second.admitted.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(*first.confirmation.Await(), 0);
  EXPECT_EQ(*second.confirmation.Await(), 1);
  EXPECT_TRUE(writer->DrainAndClose().Await().ok());
}

TEST(ChunkStoreWriterTest, OffsetAssignsExplicitSequences) {
  auto store = *LocalChunkStore::CreateShared("writer-offset");
  auto writer =
      *ChunkStoreWriter::Create(store, ChunkStoreWriterOptions{.offset = 7});
  auto first = writer->PutChunk(data::Chunk{.data = "a"});
  auto second = writer->PutChunk(data::Chunk{.data = "b"}, std::nullopt, true);
  EXPECT_EQ(*first.Await(), 7);
  EXPECT_EQ(*second.Await(), 8);
  EXPECT_TRUE(writer->DrainAndClose().Await().ok());
}

TEST(ChunkStoreWriterTest, StickyMimetypeCompressesOnlyContiguousWrites) {
  auto store = *LocalChunkStore::CreateShared("writer-sticky-mimetype");
  auto writer = *ChunkStoreWriter::Create(
      store, ChunkStoreWriterOptions{.sticky_mimetype = true});
  const auto chunk = [](std::string value, bool with_details = false) {
    return data::Chunk{
        .metadata =
            data::ChunkMetadata{
                .mimetype = "text/plain",
                .timestamp = with_details ? std::optional(absl::UnixEpoch())
                                          : std::nullopt,
                .attributes = with_details
                                  ? data::ByteMap{{"role", "assistant"}}
                                  : data::ByteMap{}},
        .data = std::move(value),
    };
  };

  auto first = writer->PutChunk(chunk("first"));
  auto gap_anchor = writer->PutChunk(chunk("gap-anchor"), 3);
  auto detailed = writer->PutChunk(chunk("detailed", true), 4);
  auto stripped = writer->PutChunk(chunk("stripped"), 5);
  auto second_gap_anchor =
      writer->PutChunk(chunk("second-gap-anchor"), 7, true);
  EXPECT_EQ(*first.Await(), 0);
  EXPECT_EQ(*gap_anchor.Await(), 3);
  EXPECT_EQ(*detailed.Await(), 4);
  EXPECT_EQ(*stripped.Await(), 5);
  EXPECT_EQ(*second_gap_anchor.Await(), 7);
  ASSERT_TRUE(writer->DrainAndClose().Await().ok());

  auto stored_first = store->Get(0).Await();
  auto stored_gap_anchor = store->Get(3).Await();
  auto stored_detailed = store->Get(4).Await();
  auto stored_stripped = store->Get(5).Await();
  auto stored_second_gap_anchor = store->Get(7).Await();
  ASSERT_TRUE(stored_first.ok());
  ASSERT_TRUE(stored_gap_anchor.ok());
  ASSERT_TRUE(stored_detailed.ok());
  ASSERT_TRUE(stored_stripped.ok());
  ASSERT_TRUE(stored_second_gap_anchor.ok());
  const auto& first_chunk = std::get<data::Chunk>(stored_first->data);
  const auto& gap_chunk = std::get<data::Chunk>(stored_gap_anchor->data);
  const auto& detailed_chunk = std::get<data::Chunk>(stored_detailed->data);
  const auto& stripped_chunk = std::get<data::Chunk>(stored_stripped->data);
  const auto& second_gap_chunk =
      std::get<data::Chunk>(stored_second_gap_anchor->data);
  EXPECT_EQ(first_chunk.GetMimetype(), "text/plain");
  EXPECT_EQ(gap_chunk.GetMimetype(), "text/plain");
  ASSERT_TRUE(detailed_chunk.metadata.has_value());
  EXPECT_TRUE(detailed_chunk.metadata->mimetype.empty());
  EXPECT_TRUE(detailed_chunk.metadata->timestamp.has_value());
  EXPECT_EQ(*detailed_chunk.metadata->GetAttribute("role"), "assistant");
  EXPECT_FALSE(stripped_chunk.metadata.has_value());
  EXPECT_EQ(second_gap_chunk.GetMimetype(), "text/plain");
}

TEST(ChunkStoreWriterTest, AbortFailsQueuedWritesAndClosesProducer) {
  auto store = *LocalChunkStore::CreateShared("writer-abort");
  auto writer = *ChunkStoreWriter::Create(store);
  writer->EnsureStarted();
  EXPECT_TRUE(
      writer->AbortWithStatus(absl::DataLossError("bad source")).Await().ok());
  ASSERT_TRUE(writer->GetStatus().has_value());
  EXPECT_EQ(writer->GetStatus()->code(), absl::StatusCode::kDataLoss);
  EXPECT_EQ(
      writer->PutChunk(data::Chunk{.data = "late"}).Await().status().code(),
      absl::StatusCode::kDataLoss);
}

TEST(ChunkStoreWriterTest, FailedGracefulCloseCanBeRetriedAsAbort) {
  const absl::Status close_failure =
      absl::InternalError("graceful close failed");
  const absl::Status abort_status = absl::DataLossError("producer failed");
  auto local = *LocalChunkStore::CreateShared("writer-close-retry");
  auto store = std::make_shared<ControlledCloseStore>(local, close_failure);
  auto writer = *ChunkStoreWriter::Create(store);

  EXPECT_EQ(writer->DrainAndClose().Await().status(), close_failure);
  EXPECT_TRUE(writer->AbortWithStatus(abort_status).Await().ok());

  ASSERT_EQ(store->close_statuses().size(), 2);
  EXPECT_TRUE(store->close_statuses()[0].ok());
  EXPECT_EQ(store->close_statuses()[1], abort_status);
  ASSERT_TRUE(writer->GetStatus().has_value());
  EXPECT_EQ(*writer->GetStatus(), abort_status);
}

TEST(ChunkStoreWriterTest, AsynchronousCloseNotifiesEveryDrainWaiter) {
  auto local = *LocalChunkStore::CreateShared("writer-delayed-close");
  auto completion = std::make_shared<a11::Promise<absl::Status>>();
  auto store = std::make_shared<ControlledCloseStore>(local, absl::OkStatus(),
                                                      completion);
  auto writer = *ChunkStoreWriter::Create(store);
  ASSERT_TRUE(writer->PutChunk(data::Chunk{.data = "value"}).Await().ok());
  auto closing = writer->DrainAndClose();
  auto first_drain = writer->WaitForBufferToDrain();
  auto second_drain = writer->WaitForBufferToDrain();
  ASSERT_FALSE(closing.IsReady());
  EXPECT_FALSE(first_drain.IsReady());
  EXPECT_FALSE(second_drain.IsReady());
  auto closed = local->CloseWritesWithStatus(absl::OkStatus()).Await();
  ASSERT_TRUE(closed.ok());
  ASSERT_TRUE(completion->SetValue(*closed).ok());
  ASSERT_TRUE(closing.IsReady());
  EXPECT_TRUE(closing.Await().ok());
  ASSERT_TRUE(first_drain.IsReady());
  ASSERT_TRUE(second_drain.IsReady());
  EXPECT_TRUE(first_drain.Await().ok());
  EXPECT_TRUE(second_drain.Await().ok());
}

TEST(ChunkStoreWriterTest, AsynchronousCloseFailureNotifiesDrainWaiters) {
  auto local = *LocalChunkStore::CreateShared("writer-delayed-close-failure");
  auto completion = std::make_shared<a11::Promise<absl::Status>>();
  const auto failure = absl::InternalError("Controlled close failed");
  auto store =
      std::make_shared<ControlledCloseStore>(local, failure, completion);
  auto writer = *ChunkStoreWriter::Create(store);
  auto closing = writer->DrainAndClose();
  auto drained = writer->WaitForBufferToDrain();
  ASSERT_FALSE(closing.IsReady());
  EXPECT_FALSE(drained.IsReady());
  ASSERT_TRUE(completion->SetStatus(failure).ok());
  ASSERT_TRUE(closing.IsReady());
  EXPECT_EQ(closing.Await().status(), failure);
  ASSERT_TRUE(drained.IsReady());
  EXPECT_EQ(drained.Await().status(), failure);
  EXPECT_EQ(writer->WaitForBufferToDrain().Await().status(), failure);
}

TEST(ChunkStoreWriterTest, AsynchronousAbortPreservesTerminalStatusForDrains) {
  auto local = *LocalChunkStore::CreateShared("writer-delayed-abort");
  auto completion = std::make_shared<a11::Promise<absl::Status>>();
  const auto terminal = absl::DataLossError("Producer stopped");
  auto store =
      std::make_shared<ControlledCloseStore>(local, terminal, completion);
  auto writer = *ChunkStoreWriter::Create(store);
  auto closing = writer->AbortWithStatus(terminal);
  writer->Flush();
  auto drained = writer->WaitForBufferToDrain();
  auto closed = local->CloseWritesWithStatus(terminal).Await();
  ASSERT_TRUE(closed.ok());
  ASSERT_TRUE(completion->SetValue(*closed).ok());
  ASSERT_TRUE(closing.Await(absl::Now() + absl::Seconds(3)).ok());
  ASSERT_TRUE(drained.IsReady());
  EXPECT_EQ(drained.Await().status(), terminal);
  EXPECT_EQ(writer->WaitForBufferToDrain().Await().status(), terminal);
}

TEST(ChunkStoreWriterTest, TeesOnlyStoreConfirmedFragments) {
  auto pair = *net::InProcessWireStream::CreatePair();
  auto receiver = *net::WireStreamWithRecv::CreateShared(pair.second);
  ASSERT_TRUE(pair.first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver->Accept().Await().ok());

  auto store = *LocalChunkStore::CreateShared("writer-tee");
  auto writer = *ChunkStoreWriter::Create(store);
  ASSERT_TRUE(writer->AttachStream(pair.first).ok());
  auto confirmation =
      writer->PutChunk(data::Chunk{.data = "sent"}, std::nullopt, true);
  ASSERT_EQ(*confirmation.Await(), 0);
  auto received = receiver->Receive().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  ASSERT_EQ((**received).node_fragments.size(), 1);
  EXPECT_EQ((**received).node_fragments.front().id, "writer-tee");
  EXPECT_EQ((**received).node_fragments.front().seq, 0);

  ASSERT_TRUE(pair.first->HalfClose().ok());
  ASSERT_TRUE(receiver->HalfClose().ok());
  const absl::Time shutdown_deadline = absl::Now() + absl::Seconds(5);
  ASSERT_TRUE(pair.first->Done().Await(shutdown_deadline).ok());
  ASSERT_TRUE(pair.second->Done().Await(shutdown_deadline).ok());
}

void CheckSlowTee(bool cancel) {
  auto store = *LocalChunkStore::CreateShared("slow-tee");
  auto writer = *ChunkStoreWriter::Create(
      store, ChunkStoreWriterOptions{.num_chunks_to_buffer = 1});
  auto stream = std::make_shared<CountingSendStream>();
  ASSERT_TRUE(writer->AttachStream(stream).ok());
  auto gate = std::make_shared<EncodeGate>();
  bool gate_released = false;
  const auto release_gate = [&] {
    if (!gate_released) {
      gate_released = true;
      gate->release.Notify();
    }
  };
  const absl::Cleanup release = [&] {
    release_gate();
    writer->AbortWithStatus(absl::CancelledError("Test cleanup"))
        .Await(absl::Now() + absl::Seconds(5))
        .IgnoreError();
  };
  data::Chunk first;
  first.metadata = data::ChunkMetadata{.mimetype = "text/plain"};
  first.object = std::make_shared<const EncodedOnDemand>(
      std::make_shared<int>(0), false, gate);
  ASSERT_EQ(*writer->PutChunk(std::move(first)).Await(), 0);
  ASSERT_EQ(thread::SelectUntil(absl::Now() + absl::Seconds(5),
                                {gate->entered.OnEvent()}),
            0);
  auto second = writer->EnqueueChunk(data::Chunk{.data = "second"},
                                     std::nullopt, false, false);
  writer->Flush();
  auto third = writer->EnqueueChunk(data::Chunk{.data = "third"}, std::nullopt,
                                    true, false);
  writer->Flush();
  EXPECT_TRUE(second.admitted.IsReady());
  EXPECT_FALSE(third.admitted.IsReady());
  EXPECT_FALSE(second.confirmation.IsReady());
  if (cancel) {
    const auto cancelled =
        writer->Cancel().Await(absl::Now() + absl::Seconds(5));
    EXPECT_TRUE(cancelled.ok()) << cancelled.status() << '\n'
                                << thread::FormatFiberReport();
    EXPECT_TRUE(absl::IsAborted(second.confirmation.Await().status()));
    EXPECT_TRUE(absl::IsAborted(third.confirmation.Await().status()));
    EXPECT_TRUE(absl::IsAborted(third.admitted.Await().status()));
    release_gate();
    return;
  }
  release_gate();
  EXPECT_EQ(*second.confirmation.Await(absl::Now() + absl::Seconds(5)), 1);
  EXPECT_EQ(*third.confirmation.Await(absl::Now() + absl::Seconds(5)), 2);
  EXPECT_TRUE(writer->WaitForBufferToDrain()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  EXPECT_EQ(stream->sequences(), (std::vector<std::uint32_t>{0, 1, 2}));
  EXPECT_TRUE(
      writer->DrainAndClose().Await(absl::Now() + absl::Seconds(5)).ok());
}

TEST(ChunkStoreWriterTest, SlowByteTeeBoundsPendingWorkAndPreservesOrder) {
  CheckSlowTee(false);
}

TEST(ChunkStoreWriterTest, CancellationWakesAdmissionsBehindSlowByteTee) {
  CheckSlowTee(true);
}

TEST(ChunkStoreWriterTest, CancellingOperationWaitersPreservesNormalEof) {
  auto store = *LocalChunkStore::CreateShared("operation-cancel");
  auto writer = *ChunkStoreWriter::Create(
      store, ChunkStoreWriterOptions{.num_chunks_to_buffer = 1});
  auto stream = std::make_shared<CountingSendStream>();
  ASSERT_TRUE(writer->AttachStream(stream).ok());
  auto gate = std::make_shared<EncodeGate>();
  bool released = false;
  const absl::Cleanup cleanup = [&] {
    if (!released) {
      gate->release.Notify();
    }
    writer->AbortWithStatus(absl::CancelledError("Test cleanup"))
        .Await(absl::Now() + absl::Seconds(5))
        .IgnoreError();
  };
  data::Chunk first;
  first.metadata = data::ChunkMetadata{.mimetype = "text/plain"};
  first.object = std::make_shared<const EncodedOnDemand>(
      std::make_shared<int>(0), false, gate);
  ASSERT_EQ(*writer->PutChunk(std::move(first)).Await(), 0);
  ASSERT_EQ(thread::SelectUntil(absl::Now() + absl::Seconds(5),
                                {gate->entered.OnEvent()}),
            0);
  auto second = writer->EnqueueChunk(data::Chunk{.data = "second"},
                                     std::nullopt, false, false);
  writer->Flush();
  thread::PermanentEvent putting;
  auto put = a11::SubmitTask([&] {
    auto pending = writer->PutChunk(data::Chunk{.data = "third"});
    putting.Notify();
    return pending.Await().status();
  });
  thread::PermanentEvent draining;
  auto drain = a11::SubmitTask([&] {
    auto pending = writer->WaitForBufferToDrain();
    draining.Notify();
    return pending.Await().status();
  });
  const absl::Time deadline = absl::Now() + absl::Seconds(5);
  ASSERT_EQ(thread::SelectUntil(deadline, {putting.OnEvent()}), 0);
  ASSERT_EQ(thread::SelectUntil(deadline, {draining.OnEvent()}), 0);
  ASSERT_FALSE(put.IsReady());
  ASSERT_FALSE(drain.IsReady());
  EXPECT_TRUE(put.Cancel().ok());
  EXPECT_TRUE(drain.Cancel().ok());
  EXPECT_TRUE(absl::IsCancelled(put.Await(deadline).status()));
  EXPECT_TRUE(absl::IsCancelled(drain.Await(deadline).status()));
  released = true;
  gate->release.Notify();
  ASSERT_EQ(*second.confirmation.Await(deadline), 1);
  ASSERT_TRUE(writer->WaitForBufferToDrain().Await(deadline).ok());
  ASSERT_EQ(*writer->PutChunk(data::Chunk{.data = "last"}, std::nullopt, true)
                 .Await(deadline),
            3);
  ASSERT_TRUE(writer->WaitForBufferToDrain().Await(deadline).ok());
  EXPECT_EQ(stream->sequences(), (std::vector<std::uint32_t>{0, 1, 2, 3}));
  ASSERT_TRUE(writer->DrainAndClose().Await(deadline).ok());
  EXPECT_EQ(*store->GetFinalSeq().Await(deadline), 3);
  const auto final = store->Get(3, deadline).Await();
  ASSERT_TRUE(final.ok()) << final.status();
  EXPECT_FALSE(final->continued);
}

TEST(ChunkStoreWriterTest, LocalTeePreservesObjectWithoutEncoding) {
  auto pair = *net::InProcessWireStream::CreatePair();
  auto receiver = *net::WireStreamWithRecv::CreateShared(pair.second);
  ASSERT_TRUE(pair.first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver->Accept().Await().ok());

  auto store = *LocalChunkStore::CreateShared("object-tee");
  auto writer = *ChunkStoreWriter::Create(store);
  ASSERT_TRUE(writer->AttachStream(pair.first).ok());
  auto encodes = std::make_shared<int>(0);
  data::Chunk chunk;
  chunk.metadata = data::ChunkMetadata{.mimetype = "text/plain"};
  chunk.object = std::make_shared<const EncodedOnDemand>(encodes);
  ASSERT_EQ(*writer->PutChunk(std::move(chunk), std::nullopt, true).Await(), 0);

  auto stored = store->Get(0, absl::Now() + absl::Seconds(5)).Await();
  ASSERT_TRUE(stored.ok()) << stored.status();
  const data::Chunk* local = std::get_if<data::Chunk>(&stored->data);
  ASSERT_NE(local, nullptr);
  EXPECT_TRUE(local->HasObject());
  EXPECT_TRUE(local->data.empty());

  auto received = receiver->Receive().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  const data::Chunk* wire =
      std::get_if<data::Chunk>(&(**received).node_fragments.front().data);
  ASSERT_NE(wire, nullptr);
  EXPECT_TRUE(wire->HasObject());
  EXPECT_EQ(wire->object, local->object);
  EXPECT_TRUE(wire->data.empty());
  EXPECT_EQ(*encodes, 0);

  ASSERT_TRUE(pair.first->HalfClose().ok());
  ASSERT_TRUE(receiver->HalfClose().ok());
  const absl::Time deadline = absl::Now() + absl::Seconds(5);
  ASSERT_TRUE(pair.first->Done().Await(deadline).ok());
  ASSERT_TRUE(pair.second->Done().Await(deadline).ok());
}

TEST(ChunkStoreWriterTest, MixedTeesEncodeOnlyByteDestination) {
  auto pair = *net::InProcessWireStream::CreatePair();
  auto receiver = *net::WireStreamWithRecv::CreateShared(pair.second);
  ASSERT_TRUE(pair.first
                  ->Start([](const auto&) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver->Accept().Await().ok());
  auto store = *LocalChunkStore::CreateShared("mixed-object-tee");
  auto writer = *ChunkStoreWriter::Create(store);
  auto bytes = std::make_shared<CountingSendStream>();
  ASSERT_TRUE(writer->AttachStream(bytes).ok());
  ASSERT_TRUE(writer->AttachStream(pair.first).ok());
  auto encodes = std::make_shared<int>(0);
  data::Chunk chunk;
  chunk.object = std::make_shared<const EncodedOnDemand>(encodes);
  auto object = chunk.object;
  ASSERT_TRUE(
      writer->PutChunk(std::move(chunk), std::nullopt, true).Await().ok());
  ASSERT_TRUE(writer->WaitForBufferToDrain()
                  .Await(absl::Now() + absl::Seconds(3))
                  .ok());
  auto received = receiver->Receive().Await(absl::Now() + absl::Seconds(3));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(
      std::get<data::Chunk>((**received).node_fragments.front().data).object,
      object);
  auto encoded = bytes->last_message();
  ASSERT_TRUE(encoded.has_value());
  const auto& wire =
      std::get<data::Chunk>(encoded->node_fragments.front().data);
  EXPECT_FALSE(wire.HasObject());
  EXPECT_EQ(wire.data, "wire bytes");
  EXPECT_EQ(*encodes, 1);
  pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
  receiver->Abort(absl::CancelledError("Test finished")).IgnoreError();
}

TEST(ChunkStoreWriterTest, ByteTeeEncodingFailurePreservesStoredObject) {
  auto store = *LocalChunkStore::CreateShared("failed-object-tee");
  auto writer = *ChunkStoreWriter::Create(store);
  auto bytes = std::make_shared<CountingSendStream>();
  ASSERT_TRUE(writer->AttachStream(bytes).ok());
  auto encodes = std::make_shared<int>(0);
  data::Chunk chunk;
  chunk.object = std::make_shared<const EncodedOnDemand>(encodes, true);
  ASSERT_TRUE(
      writer->PutChunk(std::move(chunk), std::nullopt, true).Await().ok());
  EXPECT_EQ(writer->WaitForBufferToDrain()
                .Await(absl::Now() + absl::Seconds(3))
                .status()
                .code(),
            absl::StatusCode::kInvalidArgument);
  auto stored = store->Get(0, absl::Now() + absl::Seconds(3)).Await();
  ASSERT_TRUE(stored.ok());
  EXPECT_TRUE(std::get<data::Chunk>(stored->data).HasObject());
  EXPECT_EQ(bytes->sends(), 0);
  EXPECT_EQ(*encodes, 1);
}

TEST(ChunkStoreWriterTest, DrainTeesAClosureMarkerAfterTheData) {
  auto pair = *net::InProcessWireStream::CreatePair();
  auto receiver = *net::WireStreamWithRecv::CreateShared(pair.second);
  ASSERT_TRUE(pair.first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver->Accept().Await().ok());

  auto store = *LocalChunkStore::CreateShared("writer-close-tee");
  auto writer = *ChunkStoreWriter::Create(store);
  ASSERT_TRUE(writer->AttachStream(pair.first).ok());
  // Omit a final fragment so the peer receives only the closure marker.
  ASSERT_EQ(*writer->PutChunk(data::Chunk{.data = "sent"}).Await(), 0);
  EXPECT_TRUE(writer->DrainAndClose().Await().ok());

  const absl::Time deadline = absl::Now() + absl::Seconds(5);
  auto data_message = receiver->Receive().Await(deadline);
  ASSERT_TRUE(data_message.ok()) << data_message.status();
  ASSERT_TRUE(data_message->has_value());
  ASSERT_EQ((**data_message).node_fragments.size(), 1);
  const data::Chunk* data_chunk =
      std::get_if<data::Chunk>(&(**data_message).node_fragments.front().data);
  ASSERT_NE(data_chunk, nullptr);
  EXPECT_EQ(data_chunk->data, "sent");
  EXPECT_FALSE(data::IsCloseStatusChunk(*data_chunk));

  auto close_message = receiver->Receive().Await(deadline);
  ASSERT_TRUE(close_message.ok()) << close_message.status();
  ASSERT_TRUE(close_message->has_value());
  ASSERT_EQ((**close_message).node_fragments.size(), 1);
  const data::NodeFragment& marker = (**close_message).node_fragments.front();
  EXPECT_EQ(marker.id, "writer-close-tee");
  EXPECT_FALSE(marker.continued);
  const data::Chunk* marker_chunk = std::get_if<data::Chunk>(&marker.data);
  ASSERT_NE(marker_chunk, nullptr);
  ASSERT_TRUE(data::IsCloseStatusChunk(*marker_chunk));
  const absl::StatusOr<absl::Status> closed =
      data::StatusFromStatusChunk(*marker_chunk);
  ASSERT_TRUE(closed.ok()) << closed.status();
  EXPECT_TRUE(closed->ok());

  ASSERT_TRUE(pair.first->HalfClose().ok());
  ASSERT_TRUE(receiver->HalfClose().ok());
  const absl::Time shutdown_deadline = absl::Now() + absl::Seconds(5);
  ASSERT_TRUE(pair.first->Done().Await(shutdown_deadline).ok());
  ASSERT_TRUE(pair.second->Done().Await(shutdown_deadline).ok());
}

TEST(ChunkStoreWriterTest, ClosureMarkerFailureStillClosesTheStore) {
  auto store = *LocalChunkStore::CreateShared("writer-close-tee-failure");
  auto writer = *ChunkStoreWriter::Create(store);
  const absl::Status send_failure = absl::UnavailableError("peer is gone");
  ASSERT_TRUE(
      writer->AttachStream(std::make_shared<FailingSendStream>(send_failure))
          .ok());

  EXPECT_EQ(writer->DrainAndClose().Await().status(), send_failure);
  ASSERT_TRUE(writer->GetStatus().has_value());
  EXPECT_EQ(*writer->GetStatus(), send_failure);
  EXPECT_FALSE(writer->IsWritable());
  // The store closed regardless, so a second close reports the recorded status.
  const absl::StatusOr<absl::Status> second =
      store->CloseWritesWithStatus(absl::OkStatus(), true).Await();
  ASSERT_TRUE(second.ok()) << second.status();
  EXPECT_TRUE(second->ok());
}

TEST(ChunkStoreWriterTest, ManyWritersShareStacklessPump) {
  (void)thread::Fiber::Current();
  const size_t created = thread::internal::CreatedFiberCountForTesting();
  auto stream = std::make_shared<CountingSendStream>();
  std::vector<std::shared_ptr<ChunkStoreWriter>> writers;
  std::vector<a11::Future<std::uint32_t>> writes;
  writers.reserve(256);
  writes.reserve(256);
  for (int index = 0; index < 256; ++index) {
    auto store =
        *LocalChunkStore::CreateShared("writer-pool-" + std::to_string(index));
    auto writer = *ChunkStoreWriter::Create(store);
    ASSERT_TRUE(writer->AttachStream(stream).ok());
    writes.push_back(
        writer->PutChunk(data::Chunk{.data = "value"}, std::nullopt, true));
    writers.push_back(std::move(writer));
  }
  for (const auto& write : writes) {
    ASSERT_TRUE(write.Await(absl::Now() + absl::Seconds(5)).ok());
  }
  for (const auto& writer : writers) {
    ASSERT_TRUE(writer->WaitForBufferToDrain()
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());
  }
  EXPECT_EQ(stream->sends(), 256U);
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created);
}

TEST(CircularFifoTest, SmallFifoInlineSpillWrapGrowAndMoveOnly) {
  struct MoveOnly {
    int value;

    explicit MoveOnly(int v) : value(v) {}

    MoveOnly(MoveOnly&& other) noexcept : value(other.value) {
      other.value = -1;
    }

    MoveOnly& operator=(MoveOnly&& other) noexcept {
      value = other.value;
      other.value = -1;
      return *this;
    }

    MoveOnly(const MoveOnly&) = delete;
    MoveOnly& operator=(const MoveOnly&) = delete;
  };

  internal::SmallFifo<MoveOnly, 1> fifo;
  EXPECT_TRUE(fifo.empty());
  EXPECT_EQ(fifo.size(), 0U);

  // 0 -> 1 -> 0 inline fast path.
  fifo.emplace_back(10);
  EXPECT_EQ(fifo.size(), 1U);
  EXPECT_EQ(fifo.front().value, 10);
  EXPECT_EQ(fifo[0].value, 10);
  fifo.pop_front();
  EXPECT_TRUE(fifo.empty());

  // Spill inline to ring, wrap around, grow while wrapped, and push_front.
  fifo.emplace_back(1);
  fifo.emplace_back(2);
  fifo.emplace_back(3);
  EXPECT_EQ(fifo.size(), 3U);
  EXPECT_EQ(fifo.front().value, 1);
  fifo.pop_front();
  fifo.pop_front();
  // Now head_ is non-zero; push enough elements to wrap and trigger GrowRing.
  for (int i = 4; i <= 20; ++i) {
    fifo.emplace_back(i);
  }
  fifo.push_front(MoveOnly(0));
  EXPECT_EQ(fifo.size(), 19U);
  EXPECT_EQ(fifo.front().value, 0);
  int expected_index = 0;
  for (const MoveOnly& item : fifo) {
    const int expected = expected_index == 0 ? 0 : expected_index + 2;
    EXPECT_EQ(item.value, expected);
    ++expected_index;
  }
  EXPECT_EQ(expected_index, 19);

  // Move construction and clear/reset.
  internal::SmallFifo<MoveOnly, 1> moved(std::move(fifo));
  EXPECT_TRUE(fifo.empty());
  EXPECT_EQ(moved.size(), 19U);
  EXPECT_EQ(moved.front().value, 0);
  moved.pop_front();
  EXPECT_EQ(moved.front().value, 3);
  moved.clear();
  EXPECT_TRUE(moved.empty());
  moved.reset();
  EXPECT_TRUE(moved.empty());
}

TEST(CircularFifoTest, CompactFifoWrapPushFrontAndSteadyStateRing) {
  internal::CompactFifo<int> fifo;
  EXPECT_TRUE(fifo.empty());
  EXPECT_EQ(fifo.capacity(), 0U);

  for (int round = 0; round < 64; ++round) {
    fifo.push_back(round * 2);
    fifo.push_back(round * 2 + 1);
    EXPECT_EQ(fifo.front(), round * 2);
    fifo.pop_front();
    EXPECT_EQ(fifo.front(), round * 2 + 1);
    fifo.pop_front();
  }
  // Ring never needed to grow beyond initial capacity under steady 2-in/2-out.
  EXPECT_EQ(fifo.capacity(), 4U);

  fifo.push_back(10);
  fifo.push_back(20);
  fifo.push_front(5);
  fifo.push_front(1);
  fifo.push_front(0);
  ASSERT_EQ(fifo.size(), 5U);
  const std::vector<int> expected = {0, 1, 5, 10, 20};
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(fifo[i], expected[i]);
  }
  fifo.reset();
  EXPECT_EQ(fifo.capacity(), 0U);
  EXPECT_TRUE(fifo.empty());
}

}  // namespace
}  // namespace a11::stores
