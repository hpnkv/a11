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

#include "a11/stores/local_chunk_store.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "thread/boost_primitives.h"

namespace a11::stores {
namespace {

data::NodeFragment Fragment(std::uint32_t seq, bool final = false) {
  return data::NodeFragment{.data = data::Chunk{.data = std::to_string(seq)},
                            .seq = seq,
                            .continued = !final};
}

TEST(LocalChunkStoreTest, PreservesSequenceAndArrivalOrder) {
  absl::StatusOr<std::shared_ptr<LocalChunkStore>> created =
      LocalChunkStore::CreateShared("test");
  ASSERT_TRUE(created.ok());
  const std::shared_ptr<LocalChunkStore>& store = *created;
  absl::StatusOr<std::vector<std::uint32_t>> sequences =
      store->PutMany({Fragment(2, true), Fragment(0), Fragment(1)})
          .Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(sequences.ok()) << sequences.status();
  EXPECT_EQ(*sequences, (std::vector<std::uint32_t>{2, 0, 1}));
  EXPECT_EQ(*store->GetSeqForArrivalOrder(0).Await(), 2);
  EXPECT_EQ(*store->GetSeqForArrivalOrder(1).Await(), 0);

  const auto first = store->Next(absl::Now() + absl::Seconds(5), 3).Await();
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_EQ(first->size(), 4);
  EXPECT_EQ((*first)[0]->seq, 0);
  EXPECT_EQ((*first)[1]->seq, 1);
  EXPECT_EQ((*first)[2]->seq, 2);
  EXPECT_FALSE((*first)[3].has_value());
  const auto end = store->Next().Await();
  ASSERT_TRUE(end.ok());
  ASSERT_EQ(end->size(), 1);
  EXPECT_FALSE(end->front().has_value());
}

TEST(LocalChunkStoreTest, ArrivalOrderSpansBatches) {
  auto store = *LocalChunkStore::CreateShared("arrival-batches");
  ASSERT_TRUE(store
                  ->PutMany({Fragment(9), Fragment(3), Fragment(8), Fragment(0),
                             Fragment(7)})
                  .Await()
                  .ok());
  ASSERT_TRUE(store
                  ->PutMany({Fragment(1), Fragment(2), Fragment(4), Fragment(5),
                             Fragment(6)})
                  .Await()
                  .ok());
  const std::vector<std::uint32_t> expected{9, 3, 8, 0, 7, 1, 2, 4, 5, 6};
  for (size_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(*store->GetSeqForArrivalOrder(index).Await(), expected[index]);
    auto fragment = store->GetByArrivalOrder(index).Await();
    ASSERT_TRUE(fragment.ok()) << fragment.status();
    EXPECT_EQ(fragment->seq, expected[index]);
  }
  EXPECT_TRUE(
      absl::IsNotFound(store->GetSeqForArrivalOrder(10).Await().status()));
}

TEST(LocalChunkStoreTest, CloseWakesBlockedRead) {
  auto created = LocalChunkStore::CreateShared("test");
  ASSERT_TRUE(created.ok());
  const std::shared_ptr<LocalChunkStore>& store = *created;
  auto pending = store->Get(7, absl::Now() + absl::Seconds(5));
  auto closed = store->CloseWritesWithStatus(absl::DataLossError("failed"));
  ASSERT_TRUE(closed.Await().ok());
  EXPECT_EQ(pending.Await().status().code(), absl::StatusCode::kDataLoss);
}

TEST(LocalChunkStoreTest, NextWakesAfterWriteAndClose) {
  auto store = *LocalChunkStore::CreateShared("next-wakeup");
  auto first = store->Next(absl::Now() + absl::Seconds(5), 1);
  EXPECT_FALSE(first.IsReady());
  thread::SleepFor(absl::Milliseconds(1));
  ASSERT_TRUE(store->Put(Fragment(0)).Await().ok());
  auto read = first.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(read.ok()) << read.status();
  ASSERT_EQ(read->size(), 1);
  ASSERT_TRUE(read->front().has_value());
  EXPECT_EQ(read->front()->seq, 0);

  auto second = store->Next(absl::Now() + absl::Seconds(5), 1);
  EXPECT_FALSE(second.IsReady());
  thread::SleepFor(absl::Milliseconds(1));
  ASSERT_TRUE(store->CloseWritesWithStatus(absl::OkStatus()).Await().ok());
  auto end = second.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(end.ok()) << end.status();
  ASSERT_EQ(end->size(), 1);
  EXPECT_FALSE(end->front().has_value());
}

TEST(LocalChunkStoreTest, NextWakesAfterEarlierWaitTimesOut) {
  auto store = *LocalChunkStore::CreateShared("next-after-timeout");
  auto expired = store->Next(absl::Now() + absl::Milliseconds(1), 1)
                     .Await(absl::Now() + absl::Seconds(5));
  EXPECT_TRUE(absl::IsDeadlineExceeded(expired.status()));

  auto pending = store->Next(absl::Now() + absl::Seconds(5), 1);
  ASSERT_TRUE(store->Put(Fragment(0, true)).Await().ok());
  auto read = pending.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(read.ok()) << read.status();
  ASSERT_FALSE(read->empty());
  ASSERT_TRUE(read->front().has_value());
  EXPECT_EQ(read->front()->seq, 0);
}

TEST(LocalChunkStoreTest, CancellationWakesBlockedReadAndStoreRemainsUsable) {
  auto store = *LocalChunkStore::CreateShared("cancel-read");
  a11::Future<data::NodeFragment> pending = store->Get(0);
  thread::SleepFor(absl::Milliseconds(1));
  ASSERT_TRUE(pending.Cancel().ok());
  absl::StatusOr<data::NodeFragment> cancelled =
      pending.Await(absl::Now() + absl::Seconds(5));
  EXPECT_TRUE(absl::IsCancelled(cancelled.status()));

  ASSERT_TRUE(store->Put(Fragment(0, true)).Await().ok());
  auto recovered = store->Get(0).Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(recovered.ok()) << recovered.status();
  EXPECT_EQ(recovered->seq, 0);
}

TEST(LocalChunkStoreTest, ClearLeavesTombstone) {
  auto created = LocalChunkStore::CreateShared("test");
  ASSERT_TRUE(created.ok());
  const std::shared_ptr<LocalChunkStore>& store = *created;
  ASSERT_TRUE(store->Put(Fragment(0, true)).Await().ok());
  auto original = store->ClearData(0).Await();
  ASSERT_TRUE(original.ok());
  EXPECT_EQ(std::get<data::Chunk>(original->data).data, "0");
  auto tombstone = store->Get(0).Await();
  ASSERT_TRUE(tombstone.ok());
  EXPECT_EQ(std::get<data::Chunk>(tombstone->data).ref, "__tombstone__");
}

TEST(LocalChunkStoreTest, ClearTransfersObjectOwnershipOutOfTheStore) {
  auto created = LocalChunkStore::CreateShared("object-clear");
  ASSERT_TRUE(created.ok());
  auto chunk = data::MakeChunkObject(
      std::string(1024 * 1024, 'x'), "bytes", std::string(data::kBytesMimetype),
      std::make_shared<data::SerializationRegistry>(true));
  std::weak_ptr<const data::ChunkObject> held = chunk.object;
  ASSERT_TRUE((*created)
                  ->Put(data::NodeFragment{.data = std::move(chunk), .seq = 0})
                  .Await()
                  .ok());
  EXPECT_FALSE(held.expired());
  {
    auto original = (*created)->ClearData(0).Await();
    ASSERT_TRUE(original.ok());
    auto value = original->GetChunk();
    ASSERT_TRUE(value.ok());
    EXPECT_TRUE((*value)->HasObject());
    EXPECT_FALSE(held.expired());
    auto tombstone = (*created)->Get(0).Await();
    ASSERT_TRUE(tombstone.ok());
    auto cleared = tombstone->GetChunk();
    ASSERT_TRUE(cleared.ok());
    EXPECT_EQ((*cleared)->ref, "__tombstone__");
    EXPECT_FALSE((*cleared)->HasObject());
    EXPECT_TRUE((*cleared)->data.empty());
    EXPECT_LT((*cleared)->ApproxBytes(), 1024);
  }
  EXPECT_TRUE(held.expired());
}

TEST(LocalChunkStoreTest, ClearReleasesLargeBytePayloadCapacity) {
  auto created = LocalChunkStore::CreateShared("byte-clear");
  ASSERT_TRUE(created.ok());
  std::string bytes(1024 * 1024, 'x');
  ASSERT_TRUE((*created)
                  ->Put(data::NodeFragment{
                      .data = data::Chunk{.data = std::move(bytes)}, .seq = 0})
                  .Await()
                  .ok());
  auto original = (*created)->ClearData(0);
  auto checked =
      a11::Then(original,
                [](const absl::StatusOr<data::NodeFragment>& result)
                    -> absl::StatusOr<a11::Unit> {
                  if (!result.ok()) {
                    return result.status();
                  }
                  auto value = result->GetChunk();
                  if (!value.ok()) {
                    return value.status();
                  }
                  EXPECT_EQ((*value)->data, std::string(1024 * 1024, 'x'));
                  return a11::Unit{};
                });
  ASSERT_TRUE(checked.Await().ok());
  auto tombstone = (*created)->Get(0).Await();
  ASSERT_TRUE(tombstone.ok());
  auto cleared = tombstone->GetChunk();
  ASSERT_TRUE(cleared.ok());
  EXPECT_TRUE((*cleared)->data.empty());
  EXPECT_LT((*cleared)->data.capacity(), 1024);
}

TEST(LocalChunkStoreTest, ClearedHistoryPreservesMetadataAndBothOrders) {
  auto store = *LocalChunkStore::CreateShared("cleared-history");
  constexpr std::uint32_t count = 512;
  std::vector<data::NodeFragment> batch;
  for (std::uint32_t arrival = 0; arrival < count; ++arrival) {
    const std::uint32_t seq = (arrival * 73) % count;
    auto fragment = Fragment(seq, seq == count - 1);
    auto& metadata = std::get<data::Chunk>(fragment.data).metadata.emplace();
    metadata.mimetype = seq / 16 % 2 == 0 ? "text/plain" : "application/json";
    metadata.timestamp = absl::UnixEpoch() + absl::Seconds(seq / 16);
    metadata.attributes.emplace("group", std::to_string(seq / 16));
    batch.push_back(std::move(fragment));
  }
  ASSERT_TRUE(store->PutMany(std::move(batch)).Await().ok());
  for (std::uint32_t pass = 0; pass < 2; ++pass) {
    for (std::uint32_t seq = pass; seq < count; seq += 2) {
      auto removed = store->ClearData(seq).Await();
      ASSERT_TRUE(removed.ok()) << removed.status();
      EXPECT_EQ(std::get<data::Chunk>(removed->data).data, std::to_string(seq));
    }
  }
  EXPECT_EQ(*store->Size().Await(), count);
  for (std::uint32_t arrival = 0; arrival < count; ++arrival) {
    const std::uint32_t seq = (arrival * 73) % count;
    EXPECT_EQ(*store->GetSeqForArrivalOrder(arrival).Await(), seq);
    auto by_arrival = store->GetByArrivalOrder(arrival).Await();
    auto by_seq = store->Get(seq).Await();
    auto repeated = store->ClearData(seq).Await();
    ASSERT_TRUE(by_arrival.ok()) << by_arrival.status();
    ASSERT_TRUE(by_seq.ok()) << by_seq.status();
    ASSERT_TRUE(repeated.ok()) << repeated.status();
    const auto& chunk = std::get<data::Chunk>(by_seq->data);
    EXPECT_EQ(chunk.ref, "__tombstone__");
    EXPECT_TRUE(chunk.data.empty());
    EXPECT_EQ(chunk.metadata, std::get<data::Chunk>(by_arrival->data).metadata);
    EXPECT_EQ(chunk.metadata, std::get<data::Chunk>(repeated->data).metadata);
    ASSERT_TRUE(chunk.metadata.has_value());
    EXPECT_EQ(chunk.metadata->timestamp,
              absl::UnixEpoch() + absl::Seconds(seq / 16));
    EXPECT_EQ(chunk.metadata->attributes.at("group"), std::to_string(seq / 16));
    EXPECT_EQ(by_seq->continued, seq != count - 1);
  }
  EXPECT_TRUE(absl::IsAlreadyExists(store->Put(Fragment(31)).Await().status()));
  auto next = store->Next(absl::InfiniteFuture(), count).Await();
  ASSERT_TRUE(next.ok()) << next.status();
  ASSERT_EQ(next->size(), count + 1);
  for (std::uint32_t seq = 0; seq < count; ++seq) {
    ASSERT_TRUE((*next)[seq].has_value());
    EXPECT_EQ((*next)[seq]->seq, seq);
    EXPECT_EQ(std::get<data::Chunk>((*next)[seq]->data).ref, "__tombstone__");
  }
  EXPECT_FALSE(next->back().has_value());
}

TEST(LocalChunkStoreTest, ClearedSlotsStillConstrainSequenceAssignment) {
  auto store = *LocalChunkStore::CreateShared("cleared-sequences");
  ASSERT_TRUE(store->Put(Fragment(1)).Await().ok());
  ASSERT_TRUE(store->ClearData(1).Await().ok());
  auto implicit = Fragment(0);
  implicit.seq.reset();
  auto assigned = store->Put(std::move(implicit)).Await();
  ASSERT_TRUE(assigned.ok()) << assigned.status();
  EXPECT_EQ(*assigned, 2);
  EXPECT_TRUE(
      absl::IsInvalidArgument(store->Put(Fragment(0, true)).Await().status()));
  ASSERT_TRUE(store->Put(Fragment(0)).Await().ok());
  ASSERT_TRUE(store->Put(Fragment(3, true)).Await().ok());
  EXPECT_EQ(*store->Size().Await(), 4);
}

TEST(LocalChunkStoreTest, LongConsumedStreamRetainsHistoricalReadsAndWakeups) {
  auto store = *LocalChunkStore::CreateShared("long-consumed-stream");
  constexpr std::uint32_t count = 8192;
  for (std::uint32_t seq = 0; seq < count; ++seq) {
    ASSERT_TRUE(store->Put(Fragment(seq)).Await().ok());
    ASSERT_TRUE(store->ClearData(seq).Await().ok());
  }
  for (const auto seq : {0U, 1U, 127U, 4095U, count - 1}) {
    auto retained = store->GetByArrivalOrder(seq).Await();
    ASSERT_TRUE(retained.ok()) << retained.status();
    EXPECT_EQ(retained->seq, seq);
    EXPECT_EQ(std::get<data::Chunk>(retained->data).ref, "__tombstone__");
  }
  auto cancelled = store->Get(count);
  ASSERT_FALSE(cancelled.IsReady());
  ASSERT_TRUE(cancelled.Cancel().ok());
  EXPECT_TRUE(absl::IsCancelled(cancelled.Await().status()));
  auto pending = store->GetByArrivalOrder(count);
  ASSERT_FALSE(pending.IsReady());
  ASSERT_TRUE(store->Put(Fragment(count, true)).Await().ok());
  auto arrived = pending.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(arrived.ok()) << arrived.status();
  EXPECT_EQ(std::get<data::Chunk>(arrived->data).data, std::to_string(count));
  EXPECT_FALSE(arrived->continued);
  ASSERT_TRUE(store->ClearData(count).Await().ok());
  ASSERT_TRUE(store->CloseWritesWithStatus(absl::OkStatus()).Await().ok());
  EXPECT_EQ(*store->Size().Await(), count + 1);
  EXPECT_TRUE(
      absl::IsNotFound(store->GetByArrivalOrder(count + 1).Await().status()));
}

TEST(LocalChunkStoreTest, ClearedRangesPreserveReferencesAndSequenceBoundary) {
  auto store = *LocalChunkStore::CreateShared("cleared-boundary");
  constexpr auto last = std::numeric_limits<std::uint32_t>::max();
  ASSERT_TRUE(
      store->PutMany({Fragment(last - 1), Fragment(last, true)}).Await().ok());
  ASSERT_TRUE(store->ClearData(last).Await().ok());
  ASSERT_TRUE(store->ClearData(last - 1).Await().ok());
  EXPECT_EQ(*store->GetSeqForArrivalOrder(0).Await(), last - 1);
  EXPECT_EQ(*store->GetSeqForArrivalOrder(1).Await(), last);
  auto boundary = store->Get(last).Await();
  ASSERT_TRUE(boundary.ok()) << boundary.status();
  EXPECT_FALSE(boundary->continued);
  ASSERT_TRUE(store
                  ->Put(data::NodeFragment{.data = data::NodeRef{.id = "other"},
                                           .seq = 0,
                                           .continued = true})
                  .Await()
                  .ok());
  EXPECT_TRUE(absl::IsUnimplemented(store->ClearData(0).Await().status()));
  auto reference = store->Get(0).Await();
  ASSERT_TRUE(reference.ok()) << reference.status();
  EXPECT_EQ(std::get<data::NodeRef>(reference->data).id, "other");
  EXPECT_TRUE(absl::IsFailedPrecondition(
      store->Put(Fragment(1, true)).Await().status()));
  ASSERT_TRUE(
      store->CloseWritesWithStatus(absl::DataLossError("lost")).Await().ok());
  EXPECT_TRUE(store->Get(last).Await().ok());
  EXPECT_TRUE(absl::IsDataLoss(store->Get(4).Await().status()));
}

}  // namespace
}  // namespace a11::stores
