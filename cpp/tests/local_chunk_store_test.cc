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

TEST(LocalChunkStoreTest, DefaultRetentionPolicyIsReplayable) {
  auto store = *LocalChunkStore::CreateShared("default-replayable");
  EXPECT_EQ(store->GetRetentionPolicy(), RetentionPolicy::kReplayable);
  ASSERT_TRUE(
      store->PutMany({Fragment(0), Fragment(1), Fragment(2), Fragment(3, true)})
          .Await()
          .ok());
  store->ConsumeThrough(2);
  EXPECT_EQ(store->LivePayloadCount(), 4);
  for (std::uint32_t seq = 0; seq < 4; ++seq) {
    auto got = store->Get(seq).Await();
    ASSERT_TRUE(got.ok()) << got.status();
    EXPECT_EQ(std::get<data::Chunk>(got->data).data, std::to_string(seq));
  }
}

TEST(LocalChunkStoreTest, ConsumeOnceReleasesPayloadsAndWakesGapWaiters) {
  auto store = *LocalChunkStore::CreateShared("consume-once-store");
  store->SetRetentionPolicy(RetentionPolicy::kConsumeOnce);
  EXPECT_EQ(store->GetRetentionPolicy(), RetentionPolicy::kConsumeOnce);

  auto registry = std::make_shared<data::SerializationRegistry>(true);
  auto obj0 =
      data::MakeChunkObject(std::string(1024, 'a'), "bytes",
                            std::string(data::kBytesMimetype), registry);
  auto obj2 =
      data::MakeChunkObject(std::string(1024, 'c'), "bytes",
                            std::string(data::kBytesMimetype), registry);
  std::weak_ptr<const data::ChunkObject> held0 = obj0.object;
  std::weak_ptr<const data::ChunkObject> held2 = obj2.object;

  ASSERT_TRUE(
      store
          ->PutMany({data::NodeFragment{
                         .data = std::move(obj0), .seq = 0, .continued = true},
                     Fragment(1),
                     data::NodeFragment{
                         .data = std::move(obj2), .seq = 2, .continued = true},
                     Fragment(4)})
          .Await()
          .ok());
  EXPECT_EQ(store->LivePayloadCount(), 4);
  EXPECT_FALSE(held0.expired());
  EXPECT_FALSE(held2.expired());

  // Waiter on gap seq 3 must wake once ConsumeThrough advances past 3.
  auto gap_waiter = store->Get(3, absl::Now() + absl::Seconds(5));
  ASSERT_FALSE(gap_waiter.IsReady());

  store->ConsumeThrough(2);
  EXPECT_TRUE(held0.expired());
  EXPECT_TRUE(held2.expired());
  EXPECT_EQ(store->LivePayloadCount(), 1);
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(0).Await().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(1).Await().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(2).Await().status()));
  EXPECT_TRUE(
      absl::IsFailedPrecondition(store->GetByArrivalOrder(0).Await().status()));
  EXPECT_TRUE(
      absl::IsFailedPrecondition(store->Put(Fragment(1)).Await().status()));
  EXPECT_FALSE(gap_waiter.IsReady());

  // Older watermark is an idempotent no-op; seq 4 remains readable.
  store->ConsumeThrough(1);
  auto seq4 = store->Get(4).Await();
  ASSERT_TRUE(seq4.ok()) << seq4.status();
  EXPECT_EQ(std::get<data::Chunk>(seq4->data).data, "4");

  store->ConsumeThrough(3);
  auto woken = gap_waiter.Await(absl::Now() + absl::Seconds(5));
  EXPECT_TRUE(absl::IsFailedPrecondition(woken.status())) << woken.status();

  store->ConsumeThrough(4);
  EXPECT_EQ(store->LivePayloadCount(), 0);
}

TEST(LocalChunkStoreTest, ConsumeOnceCompactsOutOfOrderArrivalsAndClearedRuns) {
  auto store = *LocalChunkStore::CreateShared("consume-once-compact");
  store->SetRetentionPolicy(RetentionPolicy::kConsumeOnce);

  constexpr std::uint32_t kPairs = 256;
  for (std::uint32_t pair = 0; pair < kPairs; ++pair) {
    const std::uint32_t first = pair * 2;
    ASSERT_TRUE(
        store->PutMany({Fragment(first + 1), Fragment(first)}).Await().ok());
    if (pair == 0) {
      ASSERT_TRUE(store->ClearData(0).Await().ok());
      ASSERT_TRUE(store->ClearData(1).Await().ok());
    }
    store->ConsumeThrough(first + 1);
    EXPECT_EQ(store->LivePayloadCount(), 0);
  }
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(0).Await().status()));
  EXPECT_TRUE(
      absl::IsFailedPrecondition(store->GetByArrivalOrder(0).Await().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(
      store->GetSeqForArrivalOrder(0).Await().status()));

  ASSERT_TRUE(store->Put(Fragment(kPairs * 2, true)).Await().ok());
  EXPECT_EQ(store->LivePayloadCount(), 1);
  auto tail = store->GetByArrivalOrder(kPairs * 2).Await();
  ASSERT_TRUE(tail.ok()) << tail.status();
  EXPECT_EQ(tail->seq, kPairs * 2);
}

TEST(LocalChunkStoreTest, ConsumeOnceNextReclaimsStreamedPayloads) {
  auto store = *LocalChunkStore::CreateShared("consume-once-next");
  store->SetRetentionPolicy(RetentionPolicy::kConsumeOnce);

  constexpr std::uint32_t kCount = 1024;
  constexpr std::uint32_t kBatch = 32;
  std::uint32_t seen = 0;
  for (std::uint32_t base = 0; base < kCount; base += kBatch) {
    std::vector<data::NodeFragment> batch;
    batch.reserve(kBatch);
    for (std::uint32_t offset = 0; offset < kBatch; ++offset) {
      const std::uint32_t seq = base + offset;
      batch.push_back(Fragment(seq, seq + 1 == kCount));
    }
    ASSERT_TRUE(store->PutMany(std::move(batch)).Await().ok());
    auto read = store->Next(absl::Now() + absl::Seconds(5), kBatch).Await();
    ASSERT_TRUE(read.ok()) << read.status();
    for (const auto& item : *read) {
      if (!item.has_value()) {
        continue;
      }
      EXPECT_EQ(item->seq, seen);
      ++seen;
    }
    EXPECT_EQ(store->LivePayloadCount(), 0);
  }
  EXPECT_EQ(seen, kCount);
  EXPECT_EQ(*store->Size().Await(), kCount);
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(0).Await().status()));
}

TEST(LocalChunkStoreTest, CompactFootprintBounds) {
  constexpr size_t kStringExtra =
      sizeof(std::string) > 24 ? sizeof(std::string) - 24 : 0;
  EXPECT_LE(sizeof(data::Chunk), 80U + kStringExtra);
  EXPECT_LE(sizeof(data::NodeRef), 64U + kStringExtra);
  EXPECT_LE(sizeof(data::NodeFragment), 128U + 2 * kStringExtra);
  EXPECT_LE(sizeof(LocalChunkStore), 216U + kStringExtra);
}

TEST(LocalChunkStoreTest, BoxedOptionalValueSemantics) {
  data::BoxedOptional<data::ChunkMetadata> empty;
  EXPECT_FALSE(empty.has_value());
  EXPECT_FALSE(static_cast<bool>(empty));
  EXPECT_EQ(empty, std::nullopt);
  EXPECT_EQ(std::nullopt, empty);
  EXPECT_EQ(empty, std::optional<data::ChunkMetadata>{});
  EXPECT_EQ(
      empty.value_or(data::ChunkMetadata{.mimetype = "fallback"}).mimetype,
      "fallback");

  data::ChunkMetadata meta{.mimetype = "text/plain"};
  ASSERT_TRUE(meta.SetAttribute("k", "v").ok());
  data::BoxedOptional<data::ChunkMetadata> boxed(meta);
  ASSERT_TRUE(boxed.has_value());
  EXPECT_EQ(boxed, meta);
  EXPECT_EQ(meta, boxed);
  EXPECT_EQ(boxed, std::optional<data::ChunkMetadata>(meta));
  EXPECT_NE(boxed, std::nullopt);

  // Copy is independent (deep copy).
  data::BoxedOptional<data::ChunkMetadata> copied = boxed;
  EXPECT_EQ(copied, boxed);
  copied->mimetype = "application/json";
  EXPECT_NE(copied, boxed);
  EXPECT_EQ(boxed->mimetype, "text/plain");
  EXPECT_EQ(copied->mimetype, "application/json");

  // Implicit conversion to std::optional<T> and assignment from optional / {}.
  std::optional<data::ChunkMetadata> as_opt = boxed;
  ASSERT_TRUE(as_opt.has_value());
  EXPECT_EQ(*as_opt, meta);

  copied = std::move(as_opt);
  EXPECT_EQ(copied, boxed);

  data::BoxedOptional<data::ChunkMetadata> moved = std::move(copied);
  EXPECT_EQ(moved, boxed);

  moved = {};
  EXPECT_FALSE(moved.has_value());
  moved.emplace(data::ChunkMetadata{.mimetype = "image/png"});
  ASSERT_TRUE(moved.has_value());
  EXPECT_EQ(moved->mimetype, "image/png");
  moved.reset();
  EXPECT_FALSE(moved.has_value());

  // Boxed NodeRef::storage round-trips cleanly.
  data::NodeRef ref{
      .id = "n",
      .offset = 2,
      .length = 5,
      .storage = data::StorageIdentity{.id = "durable"},
  };
  data::NodeRef ref_copy = ref;
  EXPECT_EQ(ref, ref_copy);
  ref_copy.storage->id = "other";
  EXPECT_NE(ref, ref_copy);
  EXPECT_EQ(ref.storage->id, "durable");
}

TEST(LocalChunkStoreTest, BoxedNodeRefInlineAndOverflowAndForget) {
  auto store = *LocalChunkStore::CreateShared("boxed-noderef");
  const data::NodeRef ref0{
      .id = "target0",
      .offset = 0,
      .length = 3,
      .storage = data::StorageIdentity{.id = "s0"},
  };
  const data::NodeRef ref1{
      .id = "target1",
      .offset = 4,
      .length = std::nullopt,
      .storage = std::nullopt,
  };
  ASSERT_TRUE(
      store->Put(data::NodeFragment{.data = ref0, .seq = 0, .continued = true})
          .Await()
          .ok());
  ASSERT_TRUE(
      store->Put(data::NodeFragment{.data = ref1, .seq = 1, .continued = false})
          .Await()
          .ok());
  EXPECT_EQ(store->LivePayloadCount(), 2U);

  auto got0 = store->Get(0).Await();
  ASSERT_TRUE(got0.ok()) << got0.status();
  EXPECT_EQ(std::get<data::NodeRef>(got0->data), ref0);
  EXPECT_TRUE(got0->continued);

  auto got1 = store->GetByArrivalOrder(1).Await();
  ASSERT_TRUE(got1.ok()) << got1.status();
  EXPECT_EQ(std::get<data::NodeRef>(got1->data), ref1);
  EXPECT_FALSE(got1->continued);

  auto forgotten = store->ForgetData(0).Await();
  ASSERT_TRUE(forgotten.ok()) << forgotten.status();
  EXPECT_EQ(std::get<data::NodeRef>(forgotten->data), ref0);
  EXPECT_EQ(store->LivePayloadCount(), 1U);
}

TEST(LocalChunkStoreTest, SequentialThenOutOfOrderTransitionsArrivalRuns) {
  auto store = *LocalChunkStore::CreateShared("seq-to-ooo");
  // First two puts stay on the sequential fast path (arrival == seq).
  ASSERT_TRUE(store->Put(Fragment(0)).Await().ok());
  ASSERT_TRUE(store->Put(Fragment(1)).Await().ok());
  EXPECT_EQ(*store->GetSeqForArrivalOrder(0).Await(), 0U);
  EXPECT_EQ(*store->GetSeqForArrivalOrder(1).Await(), 1U);

  // Out-of-order put materializes the sequential prefix + new run in ColdState.
  ASSERT_TRUE(store->Put(Fragment(4)).Await().ok());
  ASSERT_TRUE(store->Put(Fragment(5, true)).Await().ok());
  ASSERT_TRUE(store->Put(Fragment(2)).Await().ok());
  ASSERT_TRUE(store->Put(Fragment(3)).Await().ok());

  const std::vector<std::uint32_t> expected_order{0, 1, 4, 5, 2, 3};
  for (size_t arrival = 0; arrival < expected_order.size(); ++arrival) {
    EXPECT_EQ(*store->GetSeqForArrivalOrder(arrival).Await(),
              expected_order[arrival]);
    auto frag = store->GetByArrivalOrder(arrival).Await();
    ASSERT_TRUE(frag.ok()) << frag.status();
    EXPECT_EQ(frag->seq, expected_order[arrival]);
  }
}

TEST(LocalChunkStoreTest, StacklessNextHandlesPartialCancelAndTimeout) {
  auto store = *LocalChunkStore::CreateShared("stackless-next");

  // Partial collection followed by cancellation returns already-collected items.
  ASSERT_TRUE(store->Put(Fragment(0)).Await().ok());
  auto pending_cancel = store->Next(absl::InfiniteFuture(), 3);
  EXPECT_FALSE(pending_cancel.IsReady());
  ASSERT_TRUE(pending_cancel.Cancel().ok());
  auto cancelled_result = pending_cancel.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(cancelled_result.ok()) << cancelled_result.status();
  ASSERT_EQ(cancelled_result->size(), 1U);
  ASSERT_TRUE((*cancelled_result)[0].has_value());
  EXPECT_EQ((*cancelled_result)[0]->seq, 0U);

  // Empty wait followed by cancellation yields CancelledError.
  auto empty_cancel = store->Next(absl::InfiniteFuture(), 2);
  EXPECT_FALSE(empty_cancel.IsReady());
  ASSERT_TRUE(empty_cancel.Cancel().ok());
  EXPECT_TRUE(absl::IsCancelled(
      empty_cancel.Await(absl::Now() + absl::Seconds(5)).status()));

  // Partial collection followed by deadline expiry returns collected items.
  ASSERT_TRUE(store->Put(Fragment(1)).Await().ok());
  auto partial_timeout = store->Next(absl::Now() + absl::Milliseconds(10), 3);
  auto timeout_result = partial_timeout.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(timeout_result.ok()) << timeout_result.status();
  ASSERT_EQ(timeout_result->size(), 1U);
  ASSERT_TRUE((*timeout_result)[0].has_value());
  EXPECT_EQ((*timeout_result)[0]->seq, 1U);

  // Full batch wakeup across multiple puts.
  auto multi = store->Next(absl::Now() + absl::Seconds(5), 2);
  EXPECT_FALSE(multi.IsReady());
  ASSERT_TRUE(store->Put(Fragment(2)).Await().ok());
  EXPECT_FALSE(multi.IsReady());
  ASSERT_TRUE(store->Put(Fragment(3, true)).Await().ok());
  auto completed = multi.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(completed.ok()) << completed.status();
  ASSERT_EQ(completed->size(), 3U);
  ASSERT_TRUE((*completed)[0].has_value());
  ASSERT_TRUE((*completed)[1].has_value());
  EXPECT_EQ((*completed)[0]->seq, 2U);
  EXPECT_EQ((*completed)[1]->seq, 3U);
  EXPECT_FALSE((*completed)[2].has_value());
}

}  // namespace
}  // namespace a11::stores
