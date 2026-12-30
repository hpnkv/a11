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

#include "a11/stores/redis_chunk_store.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/data/types.h"
#include "redis/client.h"
#include "redis/command.h"
#include "redis/key.h"
#include "redis/reply.h"
#include "tests/redis_test_environment.h"

namespace a11::stores {
namespace {

absl::StatusOr<std::shared_ptr<redis::Client>> ConnectForTest() {
  return a11::testing::ConnectRedisForTest("a11-redis-chunk-store-test",
                                           absl::Seconds(3));
}

data::NodeFragment Fragment(std::optional<std::uint32_t> seq,
                            std::string payload, bool final = false) {
  return data::NodeFragment{
      .data = data::Chunk{.data = std::move(payload)},
      .seq = seq,
      .continued = !final,
  };
}

absl::Status DeleteStore(const std::shared_ptr<redis::Client>& client,
                         const RedisChunkStoreKeys& keys) {
  std::vector<redis::Key> del_keys;
  for (std::string key : keys.ScriptKeys()) {
    del_keys.emplace_back(std::move(key));
  }
  return client->Execute(redis::Del(del_keys)).Await().status();
}

TEST(RedisChunkStoreTest, ImplementsOrderingAtomicityAndMetadata) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  options.inline_data_threshold = 32;
  auto created = RedisChunkStore::CreateShared("redis-store", client, options);
  ASSERT_TRUE(created.ok()) << created.status();
  const std::shared_ptr<RedisChunkStore>& store = *created;

  ASSERT_TRUE(store->Initialize().Await().ok());
  absl::StatusOr<RedisChunkStoreMetadata> empty = store->GetMetadata().Await();
  ASSERT_TRUE(empty.ok()) << empty.status();
  EXPECT_EQ(empty->id, "redis-store");
  EXPECT_EQ(empty->size, 0);
  EXPECT_FALSE(empty->closed);

  absl::StatusOr<std::vector<std::uint32_t>> duplicate =
      store->PutMany({Fragment(0, "first"), Fragment(0, "duplicate", true)})
          .Await();
  EXPECT_TRUE(absl::IsInvalidArgument(duplicate.status()));
  ASSERT_EQ(*store->Size().Await(), 0);

  absl::StatusOr<std::vector<std::uint32_t>> assigned =
      store
          ->PutMany({Fragment(2, std::string(1024, 'x'), true),
                     Fragment(0, "zero"), Fragment(1, "one")})
          .Await();
  ASSERT_TRUE(assigned.ok()) << assigned.status();
  EXPECT_EQ(*assigned, (std::vector<std::uint32_t>{2, 0, 1}));
  EXPECT_EQ(*store->GetSeqForArrivalOrder(0).Await(), 2);
  EXPECT_EQ(*store->GetSeqForArrivalOrder(1).Await(), 0);

  absl::StatusOr<redis::Reply> blob_count =
      client->Command({"HLEN", store->keys().blobs}).Await();
  ASSERT_TRUE(blob_count.ok()) << blob_count.status();
  EXPECT_EQ(*blob_count->AsInteger(), 1);

  absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> batch =
      store->Next(absl::Now() + absl::Seconds(2), 3).Await();
  ASSERT_TRUE(batch.ok()) << batch.status();
  ASSERT_EQ(batch->size(), 4);
  EXPECT_EQ((*batch)[0]->seq, 0);
  EXPECT_EQ((*batch)[1]->seq, 1);
  EXPECT_EQ((*batch)[2]->seq, 2);
  EXPECT_FALSE((*batch)[3].has_value());

  absl::StatusOr<RedisChunkStoreMetadata> metadata =
      store->GetMetadata().Await();
  ASSERT_TRUE(metadata.ok()) << metadata.status();
  EXPECT_EQ(metadata->size, 3);
  EXPECT_EQ(metadata->total_chunks_put, 3);
  EXPECT_EQ(metadata->next_cursor, 3);
  EXPECT_EQ(metadata->final_seq, 2);
  EXPECT_EQ(metadata->max_seq, 2);
  EXPECT_GT(metadata->revision, 0);

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, PersistsTypedNodeReferences) {
  auto connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable";
  }
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:ref:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  auto store = *RedisChunkStore::CreateShared("refs", *connected, options);
  ASSERT_TRUE(store->Initialize().Await().ok());
  data::NodeRef reference{.id = "target",
                          .offset = 2,
                          .length = 3,
                          .storage = data::StorageIdentity{.id = "shared"}};
  auto written = store
                     ->PutMany({data::NodeFragment{
                         .data = reference, .seq = 0, .continued = false}})
                     .Await();
  ASSERT_TRUE(written.ok()) << written.status();
  auto read = store->Get(0).Await();
  ASSERT_TRUE(read.ok()) << read.status();
  EXPECT_EQ(std::get<data::NodeRef>(read->data), reference);
  EXPECT_EQ(store->ClearData(0).Await().status().code(),
            absl::StatusCode::kUnimplemented);
  ASSERT_TRUE(DeleteStore(*connected, store->keys()).ok());
}

TEST(RedisChunkStoreTest, WaitsForWritesAndPropagatesCloseStatus) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  auto store = *RedisChunkStore::CreateShared("redis-wait", client, options);

  a11::Future<data::NodeFragment> waiting =
      store->Get(1, absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(store->Put(Fragment(0, "zero")).Await().ok());
  EXPECT_FALSE(waiting.IsReady());
  ASSERT_TRUE(store->Put(Fragment(1, "one", true)).Await().ok());
  absl::StatusOr<data::NodeFragment> fragment = waiting.Await();
  ASSERT_TRUE(fragment.ok()) << fragment.status();
  EXPECT_EQ(fragment->seq, 1);

  a11::Future<data::NodeFragment> missing =
      store->Get(7, absl::Now() + absl::Seconds(2));
  absl::Status terminal = absl::AbortedError("producer failed");
  absl::StatusOr<absl::Status> closed =
      store->CloseWritesWithStatus(terminal, false).Await();
  ASSERT_TRUE(closed.ok());
  EXPECT_EQ(closed->code(), absl::StatusCode::kAborted);
  EXPECT_EQ(missing.Await().status().code(), absl::StatusCode::kAborted);
  EXPECT_EQ(store->Put(Fragment(2, "late")).Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
  absl::StatusOr<absl::Status> existing =
      store->CloseWritesWithStatus(absl::OkStatus(), true).Await();
  ASSERT_TRUE(existing.ok());
  EXPECT_EQ(existing->code(), absl::StatusCode::kAborted);

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, ClearDataPreservesMetadataAndRemovesLargePayload) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  options.inline_data_threshold = 16;
  auto store = *RedisChunkStore::CreateShared("redis-clear", client, options);
  data::ChunkMetadata metadata{
      .mimetype = "text/plain",
      .timestamp = std::nullopt,
      .attributes = {{"source", "test"}},
  };
  data::NodeFragment value{
      .data =
          data::Chunk{
              .metadata = metadata, .ref = {}, .data = std::string(512, 'a')},
      .seq = 0,
      .continued = false,
  };
  ASSERT_TRUE(store->Put(std::move(value)).Await().ok());

  absl::StatusOr<data::NodeFragment> original = store->ClearData(0).Await();
  ASSERT_TRUE(original.ok()) << original.status();
  EXPECT_EQ(std::get<data::Chunk>(original->data).data.size(), 512);
  absl::StatusOr<data::NodeFragment> cleared = store->Get(0).Await();
  ASSERT_TRUE(cleared.ok()) << cleared.status();
  const data::Chunk& tombstone = std::get<data::Chunk>(cleared->data);
  EXPECT_EQ(tombstone.ref, "__tombstone__");
  EXPECT_TRUE(tombstone.data.empty());
  EXPECT_EQ(tombstone.metadata, metadata);
  absl::StatusOr<redis::Reply> blob_count =
      client->Command({"HLEN", store->keys().blobs}).Await();
  ASSERT_TRUE(blob_count.ok()) << blob_count.status();
  EXPECT_EQ(*blob_count->AsInteger(), 0);

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, UsesRawDataSizeForInlineThreshold) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  options.inline_data_threshold = 16;
  auto store =
      *RedisChunkStore::CreateShared("redis-threshold", client, options);

  ASSERT_TRUE(store->Put(Fragment(0, std::string(16, 'a'))).Await().ok());
  ASSERT_TRUE(store->Put(Fragment(1, std::string(17, 'b'), true)).Await().ok());
  absl::StatusOr<redis::Reply> blob_count =
      client->Command({"HLEN", store->keys().blobs}).Await();
  ASSERT_TRUE(blob_count.ok()) << blob_count.status();
  EXPECT_EQ(*blob_count->AsInteger(), 1);

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, MetadataRemainsReadableWhenChunkDataIsMissing) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  options.inline_data_threshold = 1;
  auto store =
      *RedisChunkStore::CreateShared("redis-metadata", client, options);
  ASSERT_TRUE(store->Put(Fragment(0, "payload", true)).Await().ok());
  ASSERT_TRUE(client
                  ->Execute(redis::HDel(redis::HashKey<>(store->keys().blobs),
                                        std::string("0")))
                  .Await()
                  .ok());

  absl::StatusOr<RedisChunkStoreMetadata> metadata =
      store->GetMetadata().Await();
  ASSERT_TRUE(metadata.ok()) << metadata.status();
  EXPECT_EQ(metadata->size, 1);
  EXPECT_EQ(metadata->final_seq, 0);
  EXPECT_TRUE(absl::IsDataLoss(store->Get(0).Await().status()));

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, ReservesS3ReferencesWithoutPretendingToReadThem) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  auto store = *RedisChunkStore::CreateShared("redis-s3", client, options);
  ASSERT_TRUE(store->Put(Fragment(0, "placeholder")).Await().ok());

  absl::StatusOr<std::optional<std::string>> old_id =
      client
          ->Execute(redis::HGet(redis::HashKey<>(store->keys().sequence_index),
                                std::string("0")))
          .Await();
  ASSERT_TRUE(old_id.ok()) << old_id.status();
  ASSERT_TRUE(old_id->has_value());
  std::string old_id_text = std::move(**old_id);
  const std::vector<std::pair<std::string, std::string>> s3_fields = {
      {"v", "1"},      {"kind", "chunk"}, {"seq", "0"},
      {"arrival", "0"}, {"storage", "s3"}, {"ref", "s3://bucket/object"},
  };
  absl::StatusOr<std::string> new_id_text =
      client
          ->Execute(
              redis::XAdd(redis::StreamKey(store->keys().stream), s3_fields))
          .Await();
  ASSERT_TRUE(new_id_text.ok()) << new_id_text.status();
  ASSERT_TRUE(
      client
          ->Execute(redis::HSet(redis::HashKey<>(store->keys().sequence_index),
                                std::string("0"), std::move(*new_id_text)))
          .Await()
          .ok());
  ASSERT_TRUE(
      client->Command({"XDEL", store->keys().stream, std::move(old_id_text)})
          .Await()
          .ok());

  EXPECT_TRUE(absl::IsUnimplemented(store->Get(0).Await().status()));
  EXPECT_TRUE(absl::IsUnimplemented(store->ClearData(0).Await().status()));
  EXPECT_TRUE(absl::IsUnimplemented(store->Next().Await().status()));
  absl::StatusOr<RedisChunkStoreMetadata> metadata =
      store->GetMetadata().Await();
  ASSERT_TRUE(metadata.ok()) << metadata.status();
  EXPECT_EQ(metadata->size, 1);

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, RejectsCorruptMetadataBeforeWritingAnything) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  auto store = *RedisChunkStore::CreateShared("redis-corrupt", client, options);
  ASSERT_TRUE(store->Initialize().Await().ok());
  ASSERT_TRUE(client
                  ->Execute(redis::HSet(redis::HashKey<>(store->keys().metadata),
                                        std::string("size"), std::string("-1")))
                  .Await()
                  .ok());

  EXPECT_TRUE(absl::IsDataLoss(
      store->Put(Fragment(0, "must-not-land")).Await().status()));
  absl::StatusOr<std::int64_t> stream_size =
      client->Execute(redis::XLen(redis::StreamKey(store->keys().stream)))
          .Await();
  absl::StatusOr<redis::Reply> index_size =
      client->Command({"HLEN", store->keys().sequence_index}).Await();
  ASSERT_TRUE(stream_size.ok()) << stream_size.status();
  ASSERT_TRUE(index_size.ok()) << index_size.status();
  EXPECT_EQ(*stream_size, 0);
  EXPECT_EQ(*index_size->AsInteger(), 0);

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, PreflightsRevisionAndStreamIdExhaustion) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";

  auto revision_store =
      *RedisChunkStore::CreateShared("redis-revision", client, options);
  ASSERT_TRUE(revision_store->Initialize().Await().ok());
  ASSERT_TRUE(
      client
          ->Execute(
              redis::HSet(redis::HashKey<>(revision_store->keys().metadata),
                          std::string("revision"), std::string("8589934593")))
          .Await()
          .ok());
  EXPECT_TRUE(absl::IsResourceExhausted(
      revision_store->CloseWritesWithStatus(absl::OkStatus(), false)
          .Await()
          .status()));
  absl::StatusOr<std::optional<std::string>> closed =
      client
          ->Execute(
              redis::HGet(redis::HashKey<>(revision_store->keys().metadata),
                          std::string("closed")))
          .Await();
  absl::StatusOr<std::int64_t> revision_stream_size =
      client
          ->Execute(redis::XLen(redis::StreamKey(revision_store->keys().stream)))
          .Await();
  ASSERT_TRUE(closed.ok()) << closed.status();
  ASSERT_TRUE(closed->has_value());
  ASSERT_TRUE(revision_stream_size.ok()) << revision_stream_size.status();
  EXPECT_EQ(**closed, "0");
  EXPECT_EQ(*revision_stream_size, 0);
  ASSERT_TRUE(DeleteStore(client, revision_store->keys()).ok());

  options.key_prefix += "stream:";
  auto stream_store =
      *RedisChunkStore::CreateShared("redis-stream-id", client, options);
  ASSERT_TRUE(stream_store->Put(Fragment(0, "payload")).Await().ok());
  absl::StatusOr<redis::Reply> set_id =
      client
          ->Command(
              {"XSETID", stream_store->keys().stream, "18446744073709551615-0"})
          .Await();
  ASSERT_TRUE(set_id.ok()) << set_id.status();
  EXPECT_TRUE(
      absl::IsResourceExhausted(stream_store->ClearData(0).Await().status()));
  absl::StatusOr<data::NodeFragment> unchanged = stream_store->Get(0).Await();
  ASSERT_TRUE(unchanged.ok()) << unchanged.status();
  EXPECT_EQ(std::get<data::Chunk>(unchanged->data).data, "payload");
  ASSERT_TRUE(DeleteStore(client, stream_store->keys()).ok());
}

TEST(RedisChunkStoreTest, ConcurrentBatchesAndCloseCommitWholeBatches) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  auto store = *RedisChunkStore::CreateShared("redis-race", client, options);

  constexpr size_t kBatchCount = 24;
  constexpr size_t kBatchSize = 4;
  std::vector<a11::Future<std::vector<std::uint32_t>>> writes;
  writes.reserve(kBatchCount);
  for (size_t batch = 0; batch < kBatchCount; ++batch) {
    std::vector<data::NodeFragment> fragments;
    fragments.reserve(kBatchSize);
    for (size_t index = 0; index < kBatchSize; ++index) {
      fragments.push_back(
          Fragment(std::nullopt, std::to_string(batch * kBatchSize + index)));
    }
    writes.push_back(store->PutMany(std::move(fragments)));
  }
  a11::Future<absl::Status> closing =
      store->CloseWritesWithStatus(absl::OkStatus(), false);

  size_t successful_chunks = 0;
  absl::flat_hash_set<std::uint32_t> assigned;
  for (const auto& write : writes) {
    absl::StatusOr<std::vector<std::uint32_t>> result = write.Await();
    if (!result.ok()) {
      EXPECT_TRUE(absl::IsFailedPrecondition(result.status()))
          << result.status();
      continue;
    }
    ASSERT_EQ(result->size(), kBatchSize);
    successful_chunks += result->size();
    for (std::uint32_t seq : *result) {
      EXPECT_TRUE(assigned.insert(seq).second);
    }
  }
  absl::StatusOr<absl::Status> closed_status = closing.Await();
  ASSERT_TRUE(closed_status.ok());
  EXPECT_TRUE(closed_status->ok());
  EXPECT_TRUE(absl::IsFailedPrecondition(
      store->Put(Fragment(std::nullopt, "late")).Await().status()));

  absl::StatusOr<RedisChunkStoreMetadata> metadata =
      store->GetMetadata().Await();
  ASSERT_TRUE(metadata.ok()) << metadata.status();
  EXPECT_TRUE(metadata->closed);
  EXPECT_EQ(metadata->size, successful_chunks);
  EXPECT_EQ(metadata->total_chunks_put, successful_chunks);
  EXPECT_EQ(assigned.size(), successful_chunks);
  for (std::uint64_t arrival = 0; arrival < successful_chunks; ++arrival) {
    absl::StatusOr<std::uint32_t> seq =
        store->GetSeqForArrivalOrder(arrival).Await();
    ASSERT_TRUE(seq.ok()) << seq.status();
    EXPECT_NE(assigned.find(*seq), assigned.end());
  }
  absl::StatusOr<std::int64_t> stream_size =
      client->Execute(redis::XLen(redis::StreamKey(store->keys().stream)))
          .Await();
  ASSERT_TRUE(stream_size.ok()) << stream_size.status();
  EXPECT_EQ(*stream_size, static_cast<std::int64_t>(successful_chunks + 1));

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, CancellingAWaitDoesNotConsumeFutureData) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  RedisChunkStoreOptions options;
  options.key_prefix =
      "a11:test:" + std::to_string(absl::ToUnixNanos(absl::Now())) + ":";
  auto store = *RedisChunkStore::CreateShared("redis-cancel", client, options);

  a11::Future<data::NodeFragment> waiting = store->Get(0);
  ASSERT_TRUE(waiting.Cancel().ok());
  absl::StatusOr<data::NodeFragment> cancelled =
      waiting.Await(absl::Now() + absl::Seconds(2));
  EXPECT_TRUE(absl::IsCancelled(cancelled.status())) << cancelled.status();

  ASSERT_TRUE(store->Put(Fragment(0, "available", true)).Await().ok());
  absl::StatusOr<data::NodeFragment> stored = store->Get(0).Await();
  ASSERT_TRUE(stored.ok()) << stored.status();
  EXPECT_EQ(std::get<data::Chunk>(stored->data).data, "available");

  ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
}

TEST(RedisChunkStoreTest, StoreWaitExceedsCommandTimeoutWithoutPrematureExpiry) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected =
      a11::testing::ConnectRedisForTest("a11-redis-chunk-store-long-wait",
                                        absl::Milliseconds(300));
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  const std::string base_prefix =
      "a11:test:longwait:" + std::to_string(absl::ToUnixNanos(absl::Now())) +
      ":";

  // 1. Late Close(ABORTED) well past command_timeout (300ms).
  {
    RedisChunkStoreOptions options;
    options.key_prefix = base_prefix + "close:";
    auto store = *RedisChunkStore::CreateShared("wait-close", client, options);
    a11::Future<data::NodeFragment> waiting =
        store->Get(0, absl::Now() + absl::Milliseconds(2500));
    absl::SleepFor(absl::Milliseconds(650));
    EXPECT_FALSE(waiting.IsReady());
    absl::StatusOr<absl::Status> closed =
        store->CloseWritesWithStatus(absl::AbortedError("late abort"), false)
            .Await();
    ASSERT_TRUE(closed.ok()) << closed.status();
    EXPECT_EQ(closed->code(), absl::StatusCode::kAborted);

    absl::StatusOr<data::NodeFragment> result =
        waiting.Await(absl::Now() + absl::Seconds(2));
    EXPECT_EQ(result.status().code(), absl::StatusCode::kAborted)
        << result.status();
    ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
  }

  // 2. Late Put well past command_timeout with multiple concurrent waiters
  //    (Get, GetByArrivalOrder, and Next).
  {
    RedisChunkStoreOptions options;
    options.key_prefix = base_prefix + "put:";
    auto store = *RedisChunkStore::CreateShared("wait-put", client, options);
    const absl::Time deadline = absl::Now() + absl::Milliseconds(2500);
    a11::Future<data::NodeFragment> get_waiter_a = store->Get(0, deadline);
    a11::Future<data::NodeFragment> get_waiter_b = store->Get(0, deadline);
    a11::Future<data::NodeFragment> arrival_waiter =
        store->GetByArrivalOrder(0, deadline);
    a11::Future<std::vector<std::optional<data::NodeFragment>>> next_waiter =
        store->Next(deadline, 1);

    absl::SleepFor(absl::Milliseconds(650));
    EXPECT_FALSE(get_waiter_a.IsReady());
    EXPECT_FALSE(get_waiter_b.IsReady());
    EXPECT_FALSE(arrival_waiter.IsReady());
    EXPECT_FALSE(next_waiter.IsReady());

    ASSERT_TRUE(store->Put(Fragment(0, "late-payload", true)).Await().ok());

    auto res_a = get_waiter_a.Await(absl::Now() + absl::Seconds(2));
    auto res_b = get_waiter_b.Await(absl::Now() + absl::Seconds(2));
    auto res_arrival = arrival_waiter.Await(absl::Now() + absl::Seconds(2));
    auto res_next = next_waiter.Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(res_a.ok()) << res_a.status();
    ASSERT_TRUE(res_b.ok()) << res_b.status();
    ASSERT_TRUE(res_arrival.ok()) << res_arrival.status();
    ASSERT_TRUE(res_next.ok()) << res_next.status();
    EXPECT_EQ(std::get<data::Chunk>(res_a->data).data, "late-payload");
    EXPECT_EQ(std::get<data::Chunk>(res_b->data).data, "late-payload");
    EXPECT_EQ(std::get<data::Chunk>(res_arrival->data).data, "late-payload");
    ASSERT_EQ(res_next->size(), 2);
    ASSERT_TRUE((*res_next)[0].has_value());
    EXPECT_EQ(std::get<data::Chunk>((*res_next)[0]->data).data, "late-payload");
    EXPECT_FALSE((*res_next)[1].has_value());
    ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
  }

  // 3. Caller cancel after exceeding command_timeout resolves with CANCELLED.
  {
    RedisChunkStoreOptions options;
    options.key_prefix = base_prefix + "cancel:";
    auto store = *RedisChunkStore::CreateShared("wait-cancel", client, options);
    const absl::Time deadline = absl::Now() + absl::Milliseconds(2500);
    a11::Future<data::NodeFragment> get_waiter = store->Get(0, deadline);
    a11::Future<std::vector<std::optional<data::NodeFragment>>> next_waiter =
        store->Next(deadline, 1);

    absl::SleepFor(absl::Milliseconds(450));
    EXPECT_FALSE(get_waiter.IsReady());
    EXPECT_FALSE(next_waiter.IsReady());

    ASSERT_TRUE(get_waiter.Cancel().ok());
    ASSERT_TRUE(next_waiter.Cancel().ok());
    EXPECT_TRUE(
        absl::IsCancelled(get_waiter.Await(absl::Now() + absl::Seconds(2))
                              .status()));
    EXPECT_TRUE(
        absl::IsCancelled(next_waiter.Await(absl::Now() + absl::Seconds(2))
                              .status()));
    ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
  }
}

TEST(RedisChunkStoreTest, NextPaginatesBeyond1024ChunksWithoutTruncation) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  const std::shared_ptr<redis::Client>& client = *connected;
  const std::string base_prefix =
      "a11:test:next1100:" + std::to_string(absl::ToUnixNanos(absl::Now())) +
      ":";
  constexpr size_t kTotalChunks = 1100;

  // 1. Exact limit > 1024 on an open stream returns all 1100 chunks in order.
  {
    RedisChunkStoreOptions options;
    options.key_prefix = base_prefix + "open:";
    auto store = *RedisChunkStore::CreateShared("next-open", client, options);
    std::vector<data::NodeFragment> batch;
    batch.reserve(kTotalChunks);
    for (size_t i = 0; i < kTotalChunks; ++i) {
      batch.push_back(Fragment(static_cast<std::uint32_t>(i),
                               "c" + std::to_string(i), /*final=*/false));
    }
    ASSERT_TRUE(store->PutMany(std::move(batch)).Await().ok());

    absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> read =
        store->Next(absl::Now() + absl::Seconds(5), kTotalChunks).Await();
    ASSERT_TRUE(read.ok()) << read.status();
    ASSERT_EQ(read->size(), kTotalChunks);
    for (size_t i = 0; i < kTotalChunks; ++i) {
      ASSERT_TRUE((*read)[i].has_value()) << "index " << i;
      EXPECT_EQ((*read)[i]->seq, static_cast<std::uint32_t>(i));
      EXPECT_EQ(std::get<data::Chunk>((*read)[i]->data).data,
                "c" + std::to_string(i));
    }
    ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
  }

  // 2. Unbounded limit on a finalized 1100-chunk stream returns all 1100
  //    chunks plus the trailing nullopt sentinel.
  {
    RedisChunkStoreOptions options;
    options.key_prefix = base_prefix + "final:";
    auto store = *RedisChunkStore::CreateShared("next-final", client, options);
    std::vector<data::NodeFragment> batch;
    batch.reserve(kTotalChunks);
    for (size_t i = 0; i < kTotalChunks; ++i) {
      batch.push_back(Fragment(static_cast<std::uint32_t>(i),
                               "f" + std::to_string(i),
                               /*final=*/i + 1 == kTotalChunks));
    }
    ASSERT_TRUE(store->PutMany(std::move(batch)).Await().ok());

    absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> read =
        store
            ->Next(absl::Now() + absl::Seconds(5),
                   std::numeric_limits<size_t>::max())
            .Await();
    ASSERT_TRUE(read.ok()) << read.status();
    ASSERT_EQ(read->size(), kTotalChunks + 1);
    for (size_t i = 0; i < kTotalChunks; ++i) {
      ASSERT_TRUE((*read)[i].has_value()) << "index " << i;
      EXPECT_EQ((*read)[i]->seq, static_cast<std::uint32_t>(i));
      EXPECT_EQ(std::get<data::Chunk>((*read)[i]->data).data,
                "f" + std::to_string(i));
    }
    EXPECT_FALSE((*read)[kTotalChunks].has_value());
    ASSERT_TRUE(DeleteStore(client, store->keys()).ok());
  }
}

TEST(RedisChunkStoreTest, KeysPreserveWireFormatAndShareClusterSlot) {
  absl::StatusOr<std::shared_ptr<redis::Client>> connected = ConnectForTest();
  if (!connected.ok()) {
    GTEST_SKIP() << "Redis is unavailable: " << connected.status();
  }
  RedisChunkStoreOptions options;
  options.key_prefix = "custom:prefix:";
  auto created =
      RedisChunkStore::CreateShared("node-slot-42", *connected, options);
  ASSERT_TRUE(created.ok()) << created.status();
  const std::shared_ptr<RedisChunkStore>& store = *created;

  const std::string expected_base = "custom:prefix:{chunk-store:node-slot-42}";
  EXPECT_EQ(store->keys().metadata, expected_base + ":metadata");
  EXPECT_EQ(store->keys().stream, expected_base + ":stream");
  EXPECT_EQ(store->keys().sequence_index, expected_base + ":sequences");
  EXPECT_EQ(store->keys().arrival_index, expected_base + ":arrivals");
  EXPECT_EQ(store->keys().blobs, expected_base + ":blobs");
  EXPECT_EQ(store->keys().events, expected_base + ":events");
  EXPECT_EQ(store->events_channel().str(), store->keys().events);

  const std::uint16_t expected_slot =
      redis::KeySlot("{chunk-store:node-slot-42}");
  EXPECT_EQ(store->events_channel().slot(), expected_slot);
  for (const std::string& key : store->keys().ScriptKeys()) {
    EXPECT_EQ(redis::KeySlot(key), expected_slot) << "key: " << key;
  }
}

}  // namespace
}  // namespace a11::stores
