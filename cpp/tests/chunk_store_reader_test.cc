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

#include "a11/stores/chunk_store_reader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/data/types.h"
#include "a11/stores/local_chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/introspect.h"

namespace a11::stores {
namespace {

class ReleaseObservedPayload final : public data::ChunkObject {
 public:
  explicit ReleaseObservedPayload(
      std::shared_ptr<a11::Promise<a11::Unit>> released)
      : released_(std::move(released)) {}

  ~ReleaseObservedPayload() override {
    released_->SetValue(a11::Unit{}).IgnoreError();
  }

  [[nodiscard]] std::string_view tag() const override { return "test.Payload"; }

  [[nodiscard]] std::string_view mimetype() const override {
    return "application/octet-stream";
  }

  absl::StatusOr<data::Bytes> Encode() const override {
    return absl::UnimplementedError("Payload must stay local");
  }

  [[nodiscard]] size_t ApproxBytes() const override { return 1024; }

  [[nodiscard]] const void* absl_nonnull address() const override {
    return this;
  }

 private:
  std::shared_ptr<a11::Promise<a11::Unit>> released_;
};

TEST(ChunkStoreReaderTest,
     ConsumedPendingFetchReleasesPayloadWhileReaderLives) {
  auto store = *LocalChunkStore::CreateShared("reader-pending-release");
  auto reader = *ChunkStoreReader::Create(
      store, ChunkStoreReaderOptions{.num_chunks_to_buffer = 0,
                                     .pop_chunks = true,
                                     .follow_node_refs = false});
  const absl::Cleanup cancel = [reader] {
    reader->Cancel();
  };
  auto released = std::make_shared<a11::Promise<a11::Unit>>();
  {
    auto pending = reader->Next();
    ASSERT_FALSE(pending.IsReady());
    data::Chunk chunk;
    chunk.object = std::make_shared<const ReleaseObservedPayload>(released);
    ASSERT_TRUE(store
                    ->Put(data::NodeFragment{
                        .data = std::move(chunk), .seq = 0, .continued = true})
                    .Await()
                    .ok());
    auto fragment = pending.Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(fragment.ok()) << fragment.status();
    ASSERT_TRUE(fragment->has_value());
    EXPECT_TRUE(std::get<data::Chunk>((*fragment)->data).HasObject());
  }
  EXPECT_TRUE(released->future().Await(absl::Now() + absl::Seconds(1)).ok());
  EXPECT_TRUE(reader->GetStatus().ok());
  EXPECT_FALSE(reader->Done().IsReady());
}

TEST(ChunkStoreReaderTest, StopsAfterOrderedFinalFragment) {
  auto store_result = LocalChunkStore::CreateShared("reader");
  ASSERT_TRUE(store_result.ok());
  const auto& store = *store_result;
  ASSERT_TRUE(store
                  ->PutMany({
                      data::NodeFragment{.data = data::Chunk{.data = "a"},
                                         .seq = 0,
                                         .continued = true},
                      data::NodeFragment{.data = data::Chunk{.data = "b"},
                                         .seq = 1,
                                         .continued = false},
                  })
                  .Await()
                  .ok());
  auto reader_result = ChunkStoreReader::Create(store);
  ASSERT_TRUE(reader_result.ok());
  const auto& reader = *reader_result;
  EXPECT_TRUE(reader->Next(absl::Seconds(1)).Await()->has_value());
  EXPECT_TRUE(reader->Next(absl::Seconds(1)).Await()->has_value());
  EXPECT_FALSE(reader->Next(absl::Seconds(1)).Await()->has_value());
  EXPECT_TRUE(reader->GetStatus().ok());
}

TEST(ChunkStoreReaderTest, LogicalReadCompletesBufferedChunksInline) {
  auto store = *LocalChunkStore::CreateShared("logical-ready");
  std::vector<data::NodeFragment> fragments;
  fragments.push_back(data::NodeFragment{
      .data =
          data::Chunk{.metadata = data::ChunkMetadata{.mimetype = "text/plain"},
                      .data = "first"},
      .seq = 0,
      .continued = true});
  fragments.push_back(data::NodeFragment{
      .data = data::Chunk{.metadata =
                              data::ChunkMetadata{
                                  .mimetype = "application/octet-stream"}},
      .seq = 1,
      .continued = true});
  for (std::uint32_t index = 0; index < 32; ++index) {
    fragments.push_back(data::NodeFragment{
        .data = data::Chunk{.data = index == 0 ? "second" : "more"},
        .seq = index + 2,
        .continued = index != 31});
  }
  ASSERT_TRUE(store->PutMany(std::move(fragments)).Await().ok());
  auto reader = *ChunkStoreReader::Create(
      store, ChunkStoreReaderOptions{.sticky_mimetype = true});
  auto first = reader->NextLogical().Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_TRUE(first->has_value());
  EXPECT_EQ(std::get<data::Chunk>((*first)->data).data, "first");

  bool saw_inline = false;
  for (int index = 0; index < 32; ++index) {
    auto next = reader->NextLogical();
    saw_inline |= next.IsReady();
    auto value = next.Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(value.ok()) << value.status();
    ASSERT_TRUE(value->has_value());
    EXPECT_EQ(std::get<data::Chunk>((*value)->data).data,
              index == 0 ? "second" : "more");
    EXPECT_EQ(std::get<data::Chunk>((*value)->data).GetMimetype(),
              "text/plain");
  }
  EXPECT_TRUE(saw_inline);
  EXPECT_FALSE(reader->NextLogical().Await()->has_value());
}

TEST(ChunkStoreReaderTest, ConcurrentLogicalReadsDoNotLoseValues) {
  auto store = *LocalChunkStore::CreateShared("logical-order");
  auto reader = *ChunkStoreReader::Create(store);
  auto first = reader->NextLogical();
  auto second = reader->NextLogical();
  EXPECT_FALSE(first.IsReady());
  EXPECT_FALSE(second.IsReady());
  ASSERT_TRUE(store
                  ->PutMany({
                      data::NodeFragment{.data = data::Chunk{.data = "first"},
                                         .seq = 0,
                                         .continued = true},
                      data::NodeFragment{.data = data::Chunk{.data = "second"},
                                         .seq = 1,
                                         .continued = false},
                  })
                  .Await()
                  .ok());
  auto one = first.Await(absl::Now() + absl::Seconds(2));
  auto two = second.Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(one.ok()) << one.status();
  ASSERT_TRUE(two.ok()) << two.status();
  ASSERT_TRUE(one->has_value());
  ASSERT_TRUE(two->has_value());
  const std::string a = std::get<data::Chunk>((*one)->data).data;
  const std::string b = std::get<data::Chunk>((*two)->data).data;
  EXPECT_TRUE((a == "first" && b == "second") ||
              (a == "second" && b == "first"));
}

TEST(ChunkStoreReaderTest, PendingSimpleReadersShareStacklessStorePumps) {
  const auto before = thread::SnapshotFibers(0).size();
  std::vector<std::shared_ptr<LocalChunkStore>> stores;
  std::vector<std::shared_ptr<ChunkStoreReader>> readers;
  std::vector<a11::Future<std::optional<data::NodeFragment>>> pending;
  for (int index = 0; index != 128; ++index) {
    auto store = *LocalChunkStore::CreateShared("logical-pending-population");
    auto reader = *ChunkStoreReader::Create(store);
    pending.push_back(reader->NextLogical());
    EXPECT_FALSE(pending.back().IsReady());
    stores.push_back(std::move(store));
    readers.push_back(std::move(reader));
  }
  EXPECT_LT(thread::SnapshotFibers(0).size(), before + 16);
  for (size_t index = 0; index != readers.size(); ++index) {
    ASSERT_TRUE(stores[index]
                    ->Put({.data = data::Chunk{.data = "delivered"},
                           .seq = 0,
                           .continued = false})
                    .Await()
                    .ok());
    auto next = pending[index].Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(next.ok()) << next.status();
    ASSERT_TRUE(next->has_value());
    EXPECT_EQ(std::get<data::Chunk>((**next).data).data, "delivered");
    EXPECT_FALSE(readers[index]->NextLogical().Await()->has_value());
    readers[index]->Cancel();
  }
}

TEST(ChunkStoreReaderTest, CancelPendingSimpleReadReleasesItsSourceWait) {
  auto store = *LocalChunkStore::CreateShared("logical-future-cancel");
  auto reader = *LogicalChunkStoreReader::Create(store, {});
  auto pending = reader->Next();
  ASSERT_FALSE(pending.IsReady());
  ASSERT_TRUE(pending.Cancel().ok());
  EXPECT_TRUE(absl::IsCancelled(
      pending.Await(absl::Now() + absl::Seconds(2)).status()));
  EXPECT_TRUE(absl::IsCancelled(reader->GetStatus()));
  EXPECT_TRUE(absl::IsCancelled(reader->Next().Await().status()));
  reader->Cancel();
}

TEST(ChunkStoreReaderTest, PendingBatchWaitsForEarlierSimpleRead) {
  auto store = *LocalChunkStore::CreateShared("logical-pending-batch");
  auto reader = *ChunkStoreReader::Create(store);
  auto first = reader->NextLogical();
  auto batch = reader->NextLogicalMany(8);
  ASSERT_TRUE(store
                  ->PutMany({{.data = data::Chunk{.data = "first"},
                              .seq = 0,
                              .continued = true},
                             {.data = data::Chunk{.data = "second"},
                              .seq = 1,
                              .continued = true},
                             {.data = data::Chunk{.data = "last"},
                              .seq = 2,
                              .continued = false}})
                  .Await()
                  .ok());
  auto one = first.Await(absl::Now() + absl::Seconds(2));
  auto many = batch.Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(one.ok()) << one.status();
  ASSERT_TRUE(many.ok()) << many.status();
  ASSERT_TRUE(one->has_value());
  EXPECT_EQ(std::get<data::Chunk>((**one).data).data, "first");
  std::vector<std::string> remaining;
  for (const auto& item : *many) {
    if (item) {
      remaining.push_back(std::get<data::Chunk>(item->data).data);
    }
  }
  while (true) {
    auto item = reader->NextLogical().Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(item.ok()) << item.status();
    if (!item->has_value()) {
      break;
    }
    remaining.push_back(std::get<data::Chunk>((**item).data).data);
  }
  EXPECT_EQ(remaining, (std::vector<std::string>{"second", "last"}));
  reader->Cancel();
}

TEST(ChunkStoreReaderTest, LogicalBatchesPreserveObjectsAndBoundReservations) {
  auto store = *LocalChunkStore::CreateShared("logical-batch");
  auto released = std::make_shared<a11::Promise<a11::Unit>>();
  auto payload = std::make_shared<const ReleaseObservedPayload>(released);
  for (std::uint32_t index = 0; index < 32; ++index) {
    data::Chunk chunk;
    chunk.object = payload;
    ASSERT_TRUE(store
                    ->Put({.data = std::move(chunk),
                           .seq = index,
                           .continued = index != 31})
                    .Await()
                    .ok());
  }
  auto reader = *ChunkStoreReader::Create(store);
  size_t count = 0;
  bool ended = false;
  while (!ended) {
    auto batch =
        reader->NextLogicalMany(8).Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(batch.ok()) << batch.status();
    ASSERT_FALSE(batch->empty());
    EXPECT_LE(batch->size(), 8);
    for (const auto& fragment : *batch) {
      if (!fragment.has_value()) {
        ended = true;
        break;
      }
      EXPECT_EQ(fragment->seq, count++);
      EXPECT_EQ(std::get<data::Chunk>(fragment->data).object, payload);
    }
  }
  EXPECT_EQ(count, 32);
  auto empty = reader->NextLogicalMany(std::numeric_limits<size_t>::max())
                   .Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(empty.ok()) << empty.status();
  ASSERT_EQ(empty->size(), 1);
  EXPECT_FALSE(empty->front().has_value());
  EXPECT_LE(empty->capacity(), 32);
}

TEST(ChunkStoreReaderTest, CancellationWakesAnEmptyLogicalBatch) {
  auto reader = *ChunkStoreReader::Create(
      *LocalChunkStore::CreateShared("logical-batch-cancel"));
  auto pending = reader->NextLogicalMany(8);
  reader->Cancel();
  const auto result = pending.Await(absl::Now() + absl::Seconds(2));
  EXPECT_TRUE(absl::IsCancelled(result.status())) << result.status();
}

TEST(ChunkStoreReaderTest, CancellationWakesAnEmptyLogicalRead) {
  auto reader = *ChunkStoreReader::Create(
      *LocalChunkStore::CreateShared("logical-single-cancel"));
  auto pending = reader->NextLogical();
  reader->Cancel();
  const auto result = pending.Await(absl::Now() + absl::Seconds(2));
  EXPECT_TRUE(absl::IsCancelled(result.status())) << result.status();
}

TEST(ChunkStoreReaderTest, PopReplacesStoredPayloadWithTombstone) {
  auto store = *LocalChunkStore::CreateShared("reader-pop");
  ASSERT_TRUE(
      store
          ->Put(data::NodeFragment{.data = data::Chunk{.data = "payload"},
                                   .seq = 0,
                                   .continued = false})
          .Await()
          .ok());
  auto reader = *ChunkStoreReader::Create(
      store,
      ChunkStoreReaderOptions{.pop_chunks = true, .follow_node_refs = false});
  auto fragment = reader->Next(absl::Seconds(1)).Await();
  ASSERT_TRUE(fragment.ok());
  EXPECT_EQ(std::get<data::Chunk>((*fragment)->data).data, "payload");
  auto stored = store->Get(0).Await();
  ASSERT_TRUE(stored.ok());
  EXPECT_EQ(std::get<data::Chunk>(stored->data).ref, "__tombstone__");
}

TEST(ChunkStoreReaderTest, CancelInterruptsPendingStoreRead) {
  auto store = *LocalChunkStore::CreateShared("reader-cancel");
  auto reader = *ChunkStoreReader::Create(store);
  a11::Future<std::optional<data::NodeFragment>> pending = reader->Next();
  thread::SleepFor(absl::Milliseconds(1));
  reader->Cancel();

  auto result = pending.Await(absl::Now() + absl::Seconds(5));
  EXPECT_TRUE(absl::IsAborted(result.status())) << result.status();
  EXPECT_TRUE(absl::IsAborted(reader->GetStatus()));
}

TEST(ChunkStoreReaderTest, DoneWaitsWhenObservedBeforeCompletion) {
  auto store = *LocalChunkStore::CreateShared("reader-done");
  auto reader = *ChunkStoreReader::Create(store);
  auto done = reader->Done();
  EXPECT_FALSE(done.IsReady());

  reader->Cancel();
  EXPECT_TRUE(done.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(reader->Done().IsReady());
}

TEST(ChunkStoreReaderTest, CancellingOneNextFutureDoesNotPoisonReader) {
  auto store = *LocalChunkStore::CreateShared("reader-request-cancel");
  auto reader = *ChunkStoreReader::Create(store);
  a11::Future<std::optional<data::NodeFragment>> pending = reader->Next();
  thread::SleepFor(absl::Milliseconds(1));
  ASSERT_TRUE(pending.Cancel().ok());
  auto cancelled = pending.Await(absl::Now() + absl::Seconds(5));
  EXPECT_TRUE(absl::IsCancelled(cancelled.status()));
  EXPECT_TRUE(reader->GetStatus().ok());

  ASSERT_TRUE(
      store
          ->Put(data::NodeFragment{.data = data::Chunk{.data = "after-cancel"},
                                   .seq = 0,
                                   .continued = false})
          .Await()
          .ok());
  auto recovered = reader->Next(absl::Seconds(5)).Await();
  ASSERT_TRUE(recovered.ok()) << recovered.status();
  ASSERT_TRUE(recovered->has_value());
  EXPECT_EQ(std::get<data::Chunk>((*recovered)->data).data, "after-cancel");
}

TEST(ChunkStoreReaderTest, ConcurrentRequestsUsePrefetchedResultsInOrder) {
  auto store = *LocalChunkStore::CreateShared("reader-concurrent");
  auto reader = *ChunkStoreReader::Create(
      store, ChunkStoreReaderOptions{.num_chunks_to_buffer = 0});
  auto first = reader->Next(absl::Seconds(5));
  auto second = reader->Next(absl::Seconds(5));
  auto end = reader->Next(absl::Seconds(5));

  ASSERT_TRUE(store
                  ->PutMany({
                      data::NodeFragment{.data = data::Chunk{.data = "a"},
                                         .seq = 0,
                                         .continued = true},
                      data::NodeFragment{.data = data::Chunk{.data = "b"},
                                         .seq = 1,
                                         .continued = false},
                  })
                  .Await()
                  .ok());
  ASSERT_EQ(std::get<data::Chunk>((**first.Await()).data).data, "a");
  ASSERT_EQ(std::get<data::Chunk>((**second.Await()).data).data, "b");
  EXPECT_FALSE(end.Await()->has_value());
}

TEST(ChunkStoreReaderTest, StickyMimetypeExpandsOrderedChunkMetadata) {
  auto store = *LocalChunkStore::CreateShared("reader-sticky-mimetype");
  ASSERT_TRUE(
      store
          ->PutMany({
              data::NodeFragment{.data = data::Chunk{.data = "before-anchor"},
                                 .seq = 0,
                                 .continued = true},
              data::NodeFragment{
                  .data = data::Chunk{.metadata =
                                          data::ChunkMetadata{.mimetype =
                                                                  "text/plain"},
                                      .data = "anchor"},
                  .seq = 1,
                  .continued = true},
              data::NodeFragment{
                  .data = data::Chunk{.metadata =
                                          data::ChunkMetadata{
                                              .attributes = {{"role",
                                                              "assistant"}}},
                                      .data = "attributes"},
                  .seq = 2,
                  .continued = true},
              data::NodeFragment{
                  .data = data::Chunk{.data = "missing-metadata"},
                  .seq = 3,
                  .continued = true},
              data::NodeFragment{
                  .data = data::Chunk{.metadata =
                                          data::ChunkMetadata{
                                              .mimetype = "application/json"},
                                      .data = "new-anchor"},
                  .seq = 4,
                  .continued = true},
              data::NodeFragment{
                  .data = data::Chunk{.data = "inherits-new-anchor"},
                  .seq = 5,
                  .continued = false},
          })
          .Await()
          .ok());
  auto reader = *ChunkStoreReader::Create(
      store, ChunkStoreReaderOptions{.sticky_mimetype = true});

  std::vector<data::Chunk> chunks;
  for (int index = 0; index < 6; ++index) {
    auto fragment = reader->Next(absl::Seconds(1)).Await();
    ASSERT_TRUE(fragment.ok()) << fragment.status();
    ASSERT_TRUE(fragment->has_value());
    chunks.push_back(std::get<data::Chunk>((*fragment)->data));
  }

  EXPECT_FALSE(chunks[0].metadata.has_value());
  EXPECT_EQ(chunks[1].GetMimetype(), "text/plain");
  EXPECT_EQ(chunks[2].GetMimetype(), "text/plain");
  ASSERT_TRUE(chunks[2].metadata.has_value());
  EXPECT_EQ(*chunks[2].metadata->GetAttribute("role"), "assistant");
  EXPECT_EQ(chunks[3].GetMimetype(), "text/plain");
  ASSERT_TRUE(chunks[3].metadata.has_value());
  EXPECT_EQ(chunks[4].GetMimetype(), "application/json");
  EXPECT_EQ(chunks[5].GetMimetype(), "application/json");
  EXPECT_FALSE(reader->Next(absl::Seconds(1)).Await()->has_value());
}

TEST(ChunkStoreReaderTest, UnorderedReaderDoesNotExpandStickyMimetype) {
  auto store = *LocalChunkStore::CreateShared("reader-unordered-sticky");
  ASSERT_TRUE(store
                  ->PutMany({
                      data::NodeFragment{
                          .data = data::Chunk{.metadata =
                                                  data::ChunkMetadata{
                                                      .mimetype = "text/plain"},
                                              .data = "anchor"},
                          .seq = 0,
                          .continued = true},
                      data::NodeFragment{.data = data::Chunk{.data = "missing"},
                                         .seq = 1,
                                         .continued = false},
                  })
                  .Await()
                  .ok());
  auto reader = *ChunkStoreReader::Create(
      store, ChunkStoreReaderOptions{.max_chunks_to_read = 2,
                                     .ordered = false,
                                     .sticky_mimetype = true,
                                     .follow_node_refs = false});

  ASSERT_TRUE(reader->Next(absl::Seconds(1)).Await()->has_value());
  auto second = reader->Next(absl::Seconds(1)).Await();
  ASSERT_TRUE(second.ok());
  ASSERT_TRUE(second->has_value());
  EXPECT_FALSE(std::get<data::Chunk>((*second)->data).metadata.has_value());
}

TEST(ChunkStoreReaderTest, ManyReadersShareStacklessPump) {
  (void)thread::Fiber::Current();
  const size_t created = thread::internal::CreatedFiberCountForTesting();
  std::vector<std::shared_ptr<ChunkStoreReader>> readers;
  readers.reserve(256);
  for (int index = 0; index < 256; ++index) {
    readers.push_back(*ChunkStoreReader::Create(*LocalChunkStore::CreateShared(
        "reader-pool-" + std::to_string(index))));
  }
  thread::SleepFor(absl::Milliseconds(2));
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created);
  for (const auto& reader : readers) {
    reader->Cancel();
  }
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created);
}

// A fragment that arrived while the reader was already prefetching the next
// sequence must still reach the caller that asks for it afterwards.
TEST(ChunkStoreReaderTest, BufferedFragmentReachesALaterReader) {
  auto store = *LocalChunkStore::CreateShared("reader-prefetch");
  auto reader = *ChunkStoreReader::Create(store);
  // Arms the first fetch, which waits on a store that is still empty.
  reader->EnsureStarted();
  thread::SleepFor(absl::Milliseconds(20));

  ASSERT_TRUE(
      store
          ->Put(data::NodeFragment{
              .data = data::Chunk{.data = "one"}, .seq = 0, .continued = true})
          .Await()
          .ok());
  // Long enough for the fetch to finish, the fragment to be buffered, and the
  // prefetch of seq 1 -- which nobody will write -- to be in flight.
  thread::SleepFor(absl::Milliseconds(50));
  EXPECT_EQ(reader->buffer_size(), 1);

  const absl::StatusOr<std::optional<data::NodeFragment>> fragment =
      reader->Next(absl::Seconds(2)).Await();
  ASSERT_TRUE(fragment.ok()) << fragment.status();
  ASSERT_TRUE(fragment->has_value());
  EXPECT_EQ(std::get<data::Chunk>((*fragment)->data).data, "one");
  reader->Cancel();
}

TEST(ChunkStoreReaderTest, ConsumeOnceStreams50kChunksWithConstantLiveMemory) {
  auto store = *LocalChunkStore::CreateShared("reader-consume-once-50k");
  store->SetRetentionPolicy(RetentionPolicy::kConsumeOnce);
  auto reader = *ChunkStoreReader::Create(
      store, ChunkStoreReaderOptions{.num_chunks_to_buffer = 64});
  const absl::Cleanup cancel = [reader] {
    reader->Cancel();
  };

  constexpr std::uint32_t kTotalChunks = 50000;
  constexpr std::uint32_t kBatchSize = 64;
  constexpr size_t kChunkBytes = 1024;
  std::uint32_t next_read = 0;
  size_t max_live_payloads = 0;

  for (std::uint32_t base = 0; base < kTotalChunks; base += kBatchSize) {
    const std::uint32_t count = std::min(kBatchSize, kTotalChunks - base);
    std::vector<data::NodeFragment> batch;
    batch.reserve(count);
    for (std::uint32_t offset = 0; offset < count; ++offset) {
      const std::uint32_t seq = base + offset;
      std::string payload(kChunkBytes, static_cast<char>('a' + (seq % 26)));
      batch.push_back(data::NodeFragment{
          .data = data::Chunk{.data = std::move(payload)},
          .seq = seq,
          .continued = (seq + 1) < kTotalChunks,
      });
    }
    ASSERT_TRUE(store->PutMany(std::move(batch)).Await().ok());
    max_live_payloads = std::max(max_live_payloads, store->LivePayloadCount());

    while (next_read < base + count) {
      auto read = reader->NextMany(kBatchSize, absl::Seconds(5)).Await();
      ASSERT_TRUE(read.ok()) << read.status();
      ASSERT_FALSE(read->empty());
      for (const std::optional<data::NodeFragment>& item : *read) {
        if (!item.has_value()) {
          break;
        }
        ASSERT_EQ(item->seq, next_read);
        const std::string& bytes = std::get<data::Chunk>(item->data).data;
        ASSERT_EQ(bytes.size(), kChunkBytes);
        ASSERT_EQ(bytes[0], static_cast<char>('a' + (next_read % 26)));
        ASSERT_EQ(bytes[kChunkBytes - 1],
                  static_cast<char>('a' + (next_read % 26)));
        ++next_read;
      }
    }
    EXPECT_EQ(store->LivePayloadCount(), 0);
  }

  auto end = reader->Next(absl::Seconds(2)).Await();
  ASSERT_TRUE(end.ok()) << end.status();
  EXPECT_FALSE(end->has_value());
  EXPECT_EQ(next_read, kTotalChunks);
  EXPECT_LE(max_live_payloads, kBatchSize);
  EXPECT_EQ(store->LivePayloadCount(), 0);
  EXPECT_EQ(*store->Size().Await(), kTotalChunks);
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(0).Await().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(12345).Await().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(
      store->Get(kTotalChunks - 1).Await().status()));
}

TEST(ChunkStoreReaderTest, ConsumeOnceReleasesPendingAsyncReadPayload) {
  auto store = *LocalChunkStore::CreateShared("reader-consume-once-async");
  store->SetRetentionPolicy(RetentionPolicy::kConsumeOnce);
  auto reader = *ChunkStoreReader::Create(
      store, ChunkStoreReaderOptions{.num_chunks_to_buffer = 0});
  const absl::Cleanup cancel = [reader] {
    reader->Cancel();
  };

  auto released = std::make_shared<a11::Promise<a11::Unit>>();
  {
    auto pending = reader->Next(absl::Seconds(2));
    ASSERT_FALSE(pending.IsReady());
    data::Chunk chunk;
    chunk.object = std::make_shared<const ReleaseObservedPayload>(released);
    ASSERT_TRUE(store
                    ->Put(data::NodeFragment{
                        .data = std::move(chunk), .seq = 0, .continued = true})
                    .Await()
                    .ok());
    auto fragment = pending.Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(fragment.ok()) << fragment.status();
    ASSERT_TRUE(fragment->has_value());
    EXPECT_EQ(store->LivePayloadCount(), 0);
    EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(0).Await().status()));
  }
  EXPECT_TRUE(released->future().Await(absl::Now() + absl::Seconds(1)).ok());
}

TEST(ChunkStoreReaderTest, ConsumeOnceWorksWithLogicalReaderBatches) {
  auto store = *LocalChunkStore::CreateShared("reader-consume-once-logical");
  store->SetRetentionPolicy(RetentionPolicy::kConsumeOnce);
  auto reader = *LogicalChunkStoreReader::Create(store, {});
  const absl::Cleanup cancel = [reader] {
    reader->Cancel();
  };

  constexpr std::uint32_t kTotalChunks = 2048;
  constexpr std::uint32_t kBatchSize = 64;
  std::uint32_t next_read = 0;

  for (std::uint32_t base = 0; base < kTotalChunks; base += kBatchSize) {
    std::vector<data::NodeFragment> batch;
    batch.reserve(kBatchSize);
    for (std::uint32_t offset = 0; offset < kBatchSize; ++offset) {
      const std::uint32_t seq = base + offset;
      batch.push_back(data::NodeFragment{
          .data = data::Chunk{.data = std::string(1024, 'z')},
          .seq = seq,
          .continued = (seq + 1) < kTotalChunks,
      });
    }
    ASSERT_TRUE(store->PutMany(std::move(batch)).Await().ok());
    while (next_read < base + kBatchSize) {
      auto read = reader->NextMany(kBatchSize, absl::Seconds(5)).Await();
      ASSERT_TRUE(read.ok()) << read.status();
      ASSERT_FALSE(read->empty());
      for (const std::optional<data::NodeFragment>& item : *read) {
        if (!item.has_value()) {
          break;
        }
        ASSERT_EQ(item->seq, next_read);
        ASSERT_EQ(std::get<data::Chunk>(item->data).data.size(), 1024);
        ++next_read;
      }
    }
    EXPECT_EQ(store->LivePayloadCount(), 0);
  }
  EXPECT_EQ(next_read, kTotalChunks);
  EXPECT_FALSE(reader->Next(absl::Seconds(2)).Await()->has_value());
  EXPECT_TRUE(reader->GetStatus().ok());
  EXPECT_TRUE(absl::IsFailedPrecondition(store->Get(0).Await().status()));
}

TEST(ChunkStoreReaderTest,
     DefaultReplayablePolicyReplaysAllChunksToSecondReader) {
  auto store = *LocalChunkStore::CreateShared("reader-default-replayable");
  EXPECT_EQ(store->GetRetentionPolicy(), RetentionPolicy::kReplayable);

  constexpr std::uint32_t kCount = 256;
  std::vector<data::NodeFragment> batch;
  batch.reserve(kCount);
  for (std::uint32_t seq = 0; seq < kCount; ++seq) {
    batch.push_back(data::NodeFragment{
        .data = data::Chunk{.data = std::string(
                                1024, static_cast<char>('0' + (seq % 10)))},
        .seq = seq,
        .continued = (seq + 1) < kCount,
    });
  }
  ASSERT_TRUE(store->PutMany(std::move(batch)).Await().ok());

  auto reader1 = *ChunkStoreReader::Create(store);
  std::uint32_t count1 = 0;
  while (true) {
    auto read = reader1->NextMany(64, absl::Seconds(2)).Await();
    ASSERT_TRUE(read.ok()) << read.status();
    bool ended = false;
    for (const std::optional<data::NodeFragment>& item : *read) {
      if (!item.has_value()) {
        ended = true;
        break;
      }
      ASSERT_EQ(item->seq, count1++);
    }
    if (ended) {
      break;
    }
  }
  EXPECT_EQ(count1, kCount);
  EXPECT_EQ(store->LivePayloadCount(), kCount);

  auto reader2 = *ChunkStoreReader::Create(store);
  std::uint32_t count2 = 0;
  while (true) {
    auto read = reader2->NextLogicalMany(64, absl::Seconds(2)).Await();
    ASSERT_TRUE(read.ok()) << read.status();
    bool ended = false;
    for (const std::optional<data::NodeFragment>& item : *read) {
      if (!item.has_value()) {
        ended = true;
        break;
      }
      ASSERT_EQ(item->seq, count2);
      EXPECT_EQ(std::get<data::Chunk>(item->data).data,
                std::string(1024, static_cast<char>('0' + (count2 % 10))));
      ++count2;
    }
    if (ended) {
      break;
    }
  }
  EXPECT_EQ(count2, kCount);
}

}  // namespace
}  // namespace a11::stores
