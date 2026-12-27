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

#include "a11/nodes/async_node.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <absl/log/log_sink.h>
#include <absl/log/log_sink_registry.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "a11/data/serializable.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "a11/nodes/node_map.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/local_chunk_store.h"

namespace a11::nodes {
namespace {

class FinalizationWarnings final : public absl::LogSink {
 public:
  FinalizationWarnings() { absl::AddLogSink(this); }

  ~FinalizationWarnings() override { absl::RemoveLogSink(this); }

  void Send(const absl::LogEntry& entry) override {
    if (entry.text_message().find("AsyncNode cancellation-test ") !=
        std::string_view::npos) {
      ++count;
    }
  }

  std::atomic<int> count{0};
};

TEST(AsyncNodeFinalization, IntentionalAbortDoesNotWarnOnLateFinalization) {
  const auto node = *AsyncNode::CreateShared(
      *stores::LocalChunkStore::CreateShared("cancellation-test"));
  ASSERT_TRUE(
      node->AbortWithStatus(absl::CancelledError("Detached")).Await().ok());
  FinalizationWarnings warnings;
  EXPECT_TRUE(node->Finalize().Await().ok());
  EXPECT_EQ(warnings.count.load(), 0);
  EXPECT_TRUE(absl::IsFailedPrecondition(
      node->Finalize({.wait = true}).Await().status()));
  ASSERT_TRUE((*node->writer())->GetAbortStatus().has_value());
  EXPECT_TRUE(absl::IsCancelled(*(*node->writer())->GetAbortStatus()));
}

TEST(AsyncNodeFinalization, WriterCancellationDoesNotWarnOnLateFinalization) {
  const auto node = *AsyncNode::CreateShared(
      *stores::LocalChunkStore::CreateShared("cancellation-test"));
  node->CancelWriter();
  ASSERT_TRUE((*node->writer())->Cancel().Await().ok());
  FinalizationWarnings warnings;
  EXPECT_TRUE(node->Finalize().Await().ok());
  EXPECT_EQ(warnings.count.load(), 0);
}

TEST(AsyncNodeFinalization, UnexpectedAbortStillWarnsAndPreservesStatus) {
  const auto node = *AsyncNode::CreateShared(
      *stores::LocalChunkStore::CreateShared("cancellation-test"));
  const auto failure = absl::DataLossError("Corrupt source");
  ASSERT_TRUE(node->AbortWithStatus(failure).Await().ok());
  FinalizationWarnings warnings;
  EXPECT_TRUE(node->Finalize().Await().ok());
  EXPECT_EQ(warnings.count.load(), 2);
  EXPECT_EQ(node->Finalize({.wait = true}).Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
}

// --- the local fast path -----------------------------------------------------

/**
 * A value that counts how often it is encoded and decoded.
 *
 * The point of the fast path is that these counters stay at zero for a value
 * written and read back in one process, and a test that only checked the value
 * came back would pass just as well with the encoding still happening. So the
 * counters are the assertion.
 */
struct Counted {
  int number = 0;

  static int encodes;
  static int decodes;

  static void Reset() {
    encodes = 0;
    decodes = 0;
  }
};

int Counted::encodes = 0;
int Counted::decodes = 0;

inline std::string_view A11SerialTag(data::TypeTag<Counted>) {
  return "a11.test.Counted";
}

inline absl::StatusOr<nlohmann::json> A11ToJson(const Counted& value) {
  ++Counted::encodes;
  return nlohmann::json{{"number", value.number}};
}

inline absl::StatusOr<Counted> A11FromJson(data::TypeTag<Counted>,
                                           const nlohmann::json& json) {
  ++Counted::decodes;
  return Counted{.number = json.value("number", 0)};
}

std::shared_ptr<data::SerializationRegistry> CountedRegistry() {
  auto registry = std::make_shared<data::SerializationRegistry>(
      /*register_defaults=*/true);
  (void)data::RegisterJsonSerializable<Counted>(*registry);
  return registry;
}

std::shared_ptr<AsyncNode> CountedNode() {
  auto store = *stores::LocalChunkStore::CreateShared("counted");
  return *AsyncNode::CreateShared(store, CountedRegistry());
}

TEST(ChunkObjectTest, AValueWrittenAndReadLocallyIsNeverEncoded) {
  Counted::Reset();
  const std::shared_ptr<AsyncNode> node = CountedNode();
  ASSERT_TRUE(node->PutObject<Counted>(Counted{.number = 7}, "application/json",
                                       std::nullopt, true)
                  .Await()
                  .ok());
  const absl::StatusOr<std::optional<Counted>> back =
      node->NextObject<Counted>().Await();
  ASSERT_TRUE(back.ok()) << back.status();
  ASSERT_TRUE(back->has_value());
  EXPECT_EQ((*back)->number, 7);
  // The whole claim, in two lines.
  EXPECT_EQ(Counted::encodes, 0);
  EXPECT_EQ(Counted::decodes, 0);
}

TEST(ChunkObjectTest, EveryReaderGetsItsOwnCopy) {
  Counted::Reset();
  const std::shared_ptr<AsyncNode> node = CountedNode();
  ASSERT_TRUE(node->PutObject<Counted>(Counted{.number = 1}, "application/json",
                                       std::nullopt, true)
                  .Await()
                  .ok());
  const absl::StatusOr<std::optional<Counted>> first =
      node->NextObject<Counted>().Await();
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(node->ResetReader().ok());
  const absl::StatusOr<std::optional<Counted>> second =
      node->NextObject<Counted>().Await();
  ASSERT_TRUE(second.ok());
  ASSERT_TRUE(second->has_value());
  EXPECT_EQ((*second)->number, 1);
  // Copies, not aliases: a store replays to every reader, so two readers must
  // not be handed one object between them.
  EXPECT_NE(&**first, &**second);
  EXPECT_EQ(Counted::encodes, 0);
}

TEST(ChunkObjectTest, AskingForTheChunkProducesTheBytes) {
  Counted::Reset();
  const std::shared_ptr<AsyncNode> node = CountedNode();
  ASSERT_TRUE(node->PutObject<Counted>(Counted{.number = 3}, "application/json",
                                       std::nullopt, true)
                  .Await()
                  .ok());
  // A reader that wants bytes gets bytes, exactly as it did before chunks could
  // carry values. This is what keeps the mechanism invisible.
  const absl::StatusOr<std::optional<data::Chunk>> chunk =
      node->NextChunk().Await();
  ASSERT_TRUE(chunk.ok()) << chunk.status();
  ASSERT_TRUE(chunk->has_value());
  EXPECT_FALSE((*chunk)->HasObject());
  EXPECT_FALSE((*chunk)->data.empty());
  EXPECT_EQ(Counted::encodes, 1);
  EXPECT_EQ((*chunk)->GetMimetype(), "application/json");
}

TEST(ChunkObjectTest, AReaderWantingAnotherTypeFallsBackToTheBytes) {
  Counted::Reset();
  const std::shared_ptr<AsyncNode> node = CountedNode();
  ASSERT_TRUE(node->PutObject<Counted>(Counted{.number = 5}, "application/json",
                                       std::nullopt, true)
                  .Await()
                  .ok());
  const absl::StatusOr<std::optional<nlohmann::json>> as_json =
      node->NextObject<nlohmann::json>().Await();
  ASSERT_TRUE(as_json.ok()) << as_json.status();
  ASSERT_TRUE(as_json->has_value());
  EXPECT_EQ((*as_json)->value("number", 0), 5);
  // Encoded exactly once, because this reader asked for something the producer
  // did not write -- which is when the wire format earns its keep.
  EXPECT_EQ(Counted::encodes, 1);
}

TEST(ChunkObjectTest, AnObjectCarryingChunkIsNotEmptyAndNotNull) {
  // A chunk with no bytes that read as empty would read as a null stream
  // terminator, ending a stream on its first value.
  data::Chunk chunk = data::MakeChunkObject<Counted>(
      Counted{.number = 9}, "a11.test.Counted", "application/octet-stream",
      CountedRegistry());
  EXPECT_TRUE(chunk.HasObject());
  EXPECT_FALSE(chunk.IsEmpty());
  EXPECT_FALSE(chunk.IsNull());
  EXPECT_TRUE(chunk.Validate().ok());
}

TEST(ChunkObjectTest, MaterializeIsIdempotentAndReleasesTheValue) {
  Counted::Reset();
  data::Chunk chunk =
      data::MakeChunkObject<Counted>(Counted{.number = 2}, "a11.test.Counted",
                                     "application/json", CountedRegistry());
  ASSERT_TRUE(chunk.Materialize().ok());
  const std::string once = chunk.data;
  ASSERT_TRUE(chunk.Materialize().ok());
  EXPECT_EQ(chunk.data, once);
  EXPECT_FALSE(chunk.HasObject());
  EXPECT_EQ(Counted::encodes, 1) << "the second call must not encode again";
}

TEST(ChunkObjectTest, ATagMismatchDoesNotCast) {
  data::Chunk chunk =
      data::MakeChunkObject<Counted>(Counted{.number = 4}, "a11.test.Counted",
                                     "application/json", CountedRegistry());
  // The guard that stands in for RTTI. A wrong tag must yield nothing rather
  // than a plausible-looking reinterpretation of the bytes.
  EXPECT_FALSE(data::TryTakeObject<Counted>(chunk, "a11.test.SomethingElse")
                   .has_value());
  EXPECT_TRUE(
      data::TryTakeObject<Counted>(chunk, "a11.test.Counted").has_value());
}

class SameTagDifferentObject final : public data::ChunkObject {
 public:
  std::string_view tag() const override { return "a11.test.Counted"; }

  std::string_view mimetype() const override { return "application/json"; }

  absl::StatusOr<data::Bytes> Encode() const override {
    return std::string("{\"number\":8}");
  }

  size_t ApproxBytes() const override { return 32; }

  const void* absl_nonnull address() const override { return this; }
};

TEST(ChunkObjectTest, MatchingTagDoesNotCastAnotherObjectClass) {
  data::Chunk chunk;
  chunk.metadata = data::ChunkMetadata{.mimetype = "application/json"};
  chunk.object = std::make_shared<const SameTagDifferentObject>();
  EXPECT_FALSE(
      data::TryTakeObject<Counted>(chunk, "a11.test.Counted").has_value());
  ASSERT_TRUE(chunk.Materialize().ok());
  EXPECT_EQ(chunk.data, "{\"number\":8}");
}

TEST(AsyncNodeTest, SerializesAndStreamsObjects) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("values");
  nlohmann::json expected{{"answer", 42}};
  auto confirmation = node->Put(expected, std::nullopt, true);
  EXPECT_EQ(*confirmation.Await(), 0);
  auto restored = node->NextObject<nlohmann::json>().Await();
  ASSERT_TRUE(restored.ok()) << restored.status();
  ASSERT_TRUE(restored->has_value());
  EXPECT_EQ(**restored, expected);
  EXPECT_FALSE(node->NextObject<nlohmann::json>().Await()->has_value());
}

TEST(AsyncNodeTest, RawAndLogicalReadsHaveIndependentPositions) {
  auto store = *stores::LocalChunkStore::CreateShared("independent-readers");
  auto node = *AsyncNode::CreateShared(store);
  ASSERT_TRUE(node->PutChunk(data::Chunk{.data = "value"}, std::nullopt, true)
                  .Await()
                  .ok());

  auto logical = node->NextLogicalFragment().Await();
  auto raw = node->NextFragmentRaw().Await();
  ASSERT_TRUE(logical.ok()) << logical.status();
  ASSERT_TRUE(raw.ok()) << raw.status();
  ASSERT_TRUE(logical->has_value());
  ASSERT_TRUE(raw->has_value());
  EXPECT_EQ(std::get<data::Chunk>((*logical)->data).data, "value");
  EXPECT_EQ(std::get<data::Chunk>((*raw)->data).data, "value");
  EXPECT_TRUE(node->LogicalSawFinal());
}

TEST(AsyncNodeTest, FinalizeWritesTheLastValueAndCloses) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("unary");
  nlohmann::json expected{{"answer", 42}};
  ASSERT_TRUE(node->Finalize(expected, {.wait = true}).Await().ok());
  EXPECT_FALSE(*node->IsWritable().Await());
  auto restored = node->NextObject<nlohmann::json>().Await();
  ASSERT_TRUE(restored.ok()) << restored.status();
  ASSERT_TRUE(restored->has_value());
  EXPECT_EQ(**restored, expected);
  EXPECT_FALSE(node->NextObject<nlohmann::json>().Await()->has_value());
}

TEST(AsyncNodeTest, FinalizeWithoutWaitingStillEndsTheStream) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("deferred");
  // Nothing is awaited here: the write and the close are the writer's pump's
  // work, which is what lets a producer finalise and walk away.
  ASSERT_TRUE(node->Put(nlohmann::json{{"token", "hi"}}).Await().ok());
  ASSERT_TRUE(node->Finalize().Await().ok());
  auto first = node->NextObject<nlohmann::json>().Await();
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_TRUE(first->has_value());
  EXPECT_FALSE(node->NextObject<nlohmann::json>().Await()->has_value());
  EXPECT_FALSE(*node->IsWritable().Await());
}

TEST(AsyncNodeTest, FinalizeCanLeaveTheWriterOpen) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("open");
  ASSERT_TRUE(node->Finalize({.wait = true, .close = false}).Await().ok());
  // The node reports unwritable because a final sequence exists -- that is
  // finality, not closure. The writer itself is still open until Close().
  EXPECT_FALSE(*node->IsWritable().Await());
  EXPECT_TRUE((*node->writer())->IsWritable());
  EXPECT_FALSE(node->NextObject<nlohmann::json>().Await()->has_value());
  ASSERT_TRUE(node->Close().Await().ok());
  EXPECT_FALSE((*node->writer())->IsWritable());
}

TEST(AsyncNodeTest, CloseEndsAStreamWithNoFinality) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("logs");
  ASSERT_TRUE(node->Put(nlohmann::json{{"line", 1}}).Await().ok());
  ASSERT_TRUE(node->Close().Await().ok());
  EXPECT_TRUE(node->NextObject<nlohmann::json>().Await()->has_value());
  EXPECT_FALSE(node->NextObject<nlohmann::json>().Await()->has_value());
}

TEST(AsyncNodeTest, CompletionObservationPreservesUnreadData) {
  auto node = *(*NodeMap::CreateShared())->Get("observed");
  auto completion = node->ObserveCompletion();
  ASSERT_TRUE(node->Put(nlohmann::json(42)).Await().ok());
  EXPECT_FALSE(completion.IsReady());
  ASSERT_TRUE(node->Finalize({.wait = true, .close = false}).Await().ok());
  ASSERT_TRUE(completion.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_TRUE((*node->writer())->IsWritable());
  auto next = node->NextObject<nlohmann::json>().Await();
  ASSERT_TRUE(next.ok());
  ASSERT_TRUE(next->has_value());
  EXPECT_EQ(**next, 42);
}

TEST(AsyncNodeTest, CancelledObservationLeavesWriterOpen) {
  auto node = *(*NodeMap::CreateShared())->Get("observed");
  auto completion = node->ObserveCompletion();
  ASSERT_TRUE(completion.Cancel().ok());
  EXPECT_EQ(completion.Await().status().code(), absl::StatusCode::kCancelled);
  EXPECT_TRUE(*node->IsWritable().Await());
  ASSERT_TRUE(
      node->Finalize(nlohmann::json("later"), {.wait = true}).Await().ok());
  EXPECT_TRUE(node->ObserveCompletion().Await().ok());
}

TEST(AsyncNodeTest, NodeMapCachesAndDiscardsIdentity) {
  auto map = *NodeMap::CreateShared();
  auto first = *map->Get("node");
  auto second = *map->Get("node");
  EXPECT_EQ(first, second);
  EXPECT_EQ(map->Size(), 1);
  EXPECT_EQ(*map->Discard("node", first), first);
  EXPECT_EQ(map->Size(), 0);
}

TEST(NodeMap, ImportsWholeNodeReferencesWithoutCopyingTheirStreams) {
  auto source = *NodeMap::CreateShared();
  auto target = *NodeMap::CreateShared();
  data::NodeRef reference{.id = "shared", .offset = 0, .length = std::nullopt};
  auto original = *source->Resolve(reference);
  auto imported = target->ImportReference(reference, source);
  ASSERT_TRUE(imported.ok()) << imported.status();
  EXPECT_EQ(*imported, original);
  EXPECT_EQ(*target->Resolve(reference), original);
  auto other = *NodeMap::CreateShared();
  EXPECT_EQ(target->ImportReference(reference, other).status().code(),
            absl::StatusCode::kAlreadyExists);
  ASSERT_TRUE(source->Discard("shared", original).ok());
  source.reset();
  EXPECT_EQ(*target->ResolveForRead(reference), original);
  EXPECT_EQ(*target->Get("shared"), original);
  reference.offset = 1;
  EXPECT_EQ(target->Resolve(reference).status().code(),
            absl::StatusCode::kUnimplemented);
}

TEST(AsyncNodeReferences, ReadsFragmentWindowsInSourceOrder) {
  auto map = *NodeMap::CreateShared();
  auto target = *map->Get("target");
  auto destination = *map->Get("destination");
  for (const auto* value : {"one", "two", "three"}) {
    ASSERT_TRUE(target->PutChunk(data::Chunk{.data = value}).Await().ok());
  }
  ASSERT_TRUE(target->Close().Await().ok());
  ASSERT_TRUE(
      destination->PutChunk(data::Chunk{.data = "before"}).Await().ok());
  auto reference = target->Ref(1, 2, map);
  ASSERT_TRUE(reference.ok()) << reference.status();
  ASSERT_FALSE(reference->storage.has_value());
  ASSERT_TRUE(destination->PutReference(*reference).Await().ok());
  ASSERT_TRUE(destination
                  ->Finalize(data::Chunk{.data = "after"},
                             FinalizeOptions{.wait = true})
                  .Await()
                  .ok());
  for (const auto* expected : {"before", "two", "three", "after"}) {
    auto chunk = destination->NextChunk().Await();
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    ASSERT_TRUE(chunk->has_value());
    EXPECT_EQ((*chunk)->data, expected);
  }
  EXPECT_FALSE(destination->NextChunk().Await()->has_value());
}

TEST(AsyncNodeReferences, DisabledFollowingLeavesRawReferenceReadable) {
  auto map = *NodeMap::CreateShared();
  auto target = *map->Get("target");
  auto destination = *map->Get("destination");
  auto reference = *target->Ref();
  ASSERT_TRUE(destination->PutReference(reference, {}, true).Await().ok());
  ASSERT_TRUE(destination->Close().Await().ok());
  auto options = destination->GetReaderOptions();
  options.follow_node_refs = false;
  ASSERT_TRUE(destination->SetReaderOptions(options).ok());
  auto raw = destination->NextFragment().Await();
  ASSERT_TRUE(raw.ok());
  ASSERT_TRUE(raw->has_value());
  EXPECT_EQ(std::get<data::NodeRef>((*raw)->data), reference);
  auto logical = destination->NextChunk().Await();
  EXPECT_EQ(logical.status().code(), absl::StatusCode::kUnimplemented);
  EXPECT_EQ(destination->GetReaderStatus().code(),
            absl::StatusCode::kUnimplemented);
}

TEST(AsyncNodeReferences, LeafLimitDoesNotCountReferenceFragments) {
  auto map = *NodeMap::CreateShared();
  auto target = *map->Get("target");
  auto destination = *map->Get("destination");
  ASSERT_TRUE(target->PutChunk(data::Chunk{.data = "first"}).Await().ok());
  ASSERT_TRUE(
      target->PutChunk(data::Chunk{.data = "second"}, {}, true).Await().ok());
  ASSERT_TRUE(destination->PutReference(*target->Ref(), {}, true).Await().ok());
  auto options = destination->GetReaderOptions();
  options.max_chunks_to_read = 2;
  ASSERT_TRUE(destination->SetReaderOptions(options).ok());
  EXPECT_EQ(destination->NextChunk().Await()->value().data, "first");
  EXPECT_EQ(destination->NextChunk().Await()->value().data, "second");
  EXPECT_FALSE(destination->NextChunk().Await()->has_value());
}

TEST(AsyncNodeReferences, MissingTargetAndCycleHaveDistinctStatuses) {
  auto map = *NodeMap::CreateShared();
  auto destination = *map->Get("destination");
  ASSERT_TRUE(
      destination->PutReference(data::NodeRef{.id = "missing"}, {}, true)
          .Await()
          .ok());
  EXPECT_EQ(destination->NextChunk().Await().status().code(),
            absl::StatusCode::kNotFound);

  auto cyclic = *map->Get("cyclic");
  ASSERT_TRUE(cyclic->PutReference(*cyclic->Ref(), {}, true).Await().ok());
  EXPECT_EQ(cyclic->NextChunk().Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
}

TEST(AsyncNodeReferences, TimedOutDescendantResumesAtItsPosition) {
  auto map = *NodeMap::CreateShared();
  auto target = *map->Get("target");
  auto destination = *map->Get("destination");
  ASSERT_TRUE(destination->PutReference(*target->Ref(), {}, true).Await().ok());
  EXPECT_EQ(
      destination->NextChunk(absl::Milliseconds(1)).Await().status().code(),
      absl::StatusCode::kDeadlineExceeded);
  ASSERT_TRUE(
      target->PutChunk(data::Chunk{.data = "resumed"}, {}, true).Await().ok());
  auto chunk = destination->NextChunk().Await();
  ASSERT_TRUE(chunk.ok()) << chunk.status();
  ASSERT_TRUE(chunk->has_value());
  EXPECT_EQ((*chunk)->data, "resumed");
  EXPECT_FALSE(destination->NextChunk().Await()->has_value());
}

TEST(AsyncNodeReferences,
     PendingRootReadAcceptsLaterReferenceAndEmptyFragments) {
  auto map = *NodeMap::CreateShared();
  auto target = *map->Get("target-after-wait");
  auto destination = *map->Get("root-before-reference");
  auto pending = destination->NextChunk();
  ASSERT_FALSE(pending.IsReady());
  ASSERT_TRUE(target->PutChunk(data::Chunk{.data = "referenced"}, {}, true)
                  .Await()
                  .ok());
  ASSERT_TRUE(
      destination
          ->PutChunk(
              data::Chunk{.metadata =
                              data::ChunkMetadata{
                                  .mimetype = "application/octet-stream"}},
              {}, false)
          .Await()
          .ok());
  ASSERT_TRUE(destination->PutReference(*target->Ref(), {}, true).Await().ok());
  auto chunk = pending.Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(chunk.ok()) << chunk.status();
  ASSERT_TRUE(chunk->has_value());
  EXPECT_EQ((*chunk)->data, "referenced");
  EXPECT_FALSE(destination->NextChunk().Await()->has_value());
}

TEST(AsyncNodeReferences, EmptyWindowNeedsNoTargetResolution) {
  auto map = *NodeMap::CreateShared();
  auto destination = *map->Get("destination");
  ASSERT_TRUE(
      destination->PutReference(data::NodeRef{.id = "missing", .length = 0})
          .Await()
          .ok());
  ASSERT_TRUE(destination->Finalize(data::Chunk{.data = "after"}).Await().ok());
  auto chunk = destination->NextChunk().Await();
  ASSERT_TRUE(chunk.ok()) << chunk.status();
  EXPECT_EQ((*chunk)->data, "after");
}

TEST(AsyncNodeReferences, HostMayOpenUncachedDurableTargets) {
  auto backend =
      *NodeMap::CreateShared({}, data::StorageIdentity{.id = "durable"});
  auto host = *NodeMap::CreateShared();
  ASSERT_TRUE(host->RegisterStorage("durable", backend).ok());
  const data::NodeRef reference{
      .id = "uncached", .storage = data::StorageIdentity{.id = "durable"}};
  EXPECT_EQ(host->ResolveForRead(reference).status().code(),
            absl::StatusCode::kNotFound);
  backend->SetAllowLazyReadResolution(true);
  auto opened = host->ResolveForRead(reference);
  ASSERT_TRUE(opened.ok()) << opened.status();
  EXPECT_EQ(*opened, *backend->Get("uncached"));
}

TEST(NodeMapRetirement, FinalityKeepsMirrorUntilWriteClosure) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("reply");
  ASSERT_TRUE(
      node->PutChunk(data::Chunk{.data = "owned"}, {}, true).Await().ok());
  auto retired = map->Retire("reply");
  EXPECT_FALSE(retired.IsReady());
  EXPECT_EQ(*map->Get("reply"), node);
  ASSERT_TRUE(node->Close().Await().ok());
  EXPECT_TRUE(retired.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_EQ(map->Size(), 0);
  auto reply = node->NextChunk().Await();
  ASSERT_TRUE(reply.ok()) << reply.status();
  ASSERT_TRUE(reply->has_value());
  EXPECT_EQ((**reply).data, "owned");
}

TEST(NodeMapRetirement, DelayedCleanupPreservesReplacement) {
  auto map = *NodeMap::CreateShared();
  auto old = *map->Get("reused");
  auto retired = map->Retire("reused");
  ASSERT_TRUE(map->Discard("reused", old).ok());
  auto replacement = *map->Get("reused");
  ASSERT_NE(old, replacement);
  ASSERT_TRUE(old->Close().Await().ok());
  EXPECT_TRUE(retired.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_EQ(*map->Get("reused"), replacement);
}

TEST(NodeMapRetirement, CancellationAndDeadlinePreserveOpenBindings) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("pending");
  auto retired = map->Retire("pending");
  EXPECT_TRUE(retired.Cancel().ok());
  EXPECT_EQ(*map->Get("pending"), node);
  auto expired = map->Retire("pending", absl::Now());
  EXPECT_EQ(expired.Await().status().code(),
            absl::StatusCode::kDeadlineExceeded);
  EXPECT_EQ(*map->Get("pending"), node);
  ASSERT_TRUE(node->Close().Await().ok());
  EXPECT_EQ(*map->Get("pending"), node);
  EXPECT_TRUE(map->Retire("pending").Await().ok());
  EXPECT_EQ(map->Size(), 0);
}

TEST(NodeMapRetirement, AbortedClosureReleasesBindingAndMapHasNoCycle) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("aborted");
  auto retired = map->Retire("aborted");
  ASSERT_TRUE(node->AbortWithStatus(absl::DeadlineExceededError("producer"))
                  .Await()
                  .ok());
  EXPECT_TRUE(retired.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_EQ(map->Size(), 0);
  auto pending = *map->Get("pending");
  auto cleanup = map->Retire("pending");
  auto weak = std::weak_ptr(map);
  map.reset();
  EXPECT_TRUE(weak.expired());
  ASSERT_TRUE(pending->Close().Await().ok());
  EXPECT_TRUE(cleanup.Await(absl::Now() + absl::Seconds(2)).ok());
}

TEST(AsyncNodeLogicalFastPath,
     EscalatesMidStreamToReferencesAndPreservesState) {
  auto map = *NodeMap::CreateShared();
  auto target = *map->Get("target");
  ASSERT_TRUE(target->Finalize(data::Chunk{.data = "from-ref"}, {.wait = true})
                  .Await()
                  .ok());

  auto root = *map->Get("root");
  ASSERT_TRUE(root->SetReaderOptions(stores::ChunkStoreReaderOptions{
                                         .max_chunks_to_read = 3,
                                         .sticky_mimetype = true,
                                     })
                  .ok());
  ASSERT_TRUE(root
                  ->PutChunk(data::Chunk{
                      .metadata = data::ChunkMetadata{.mimetype = "text/plain"},
                      .data = "first"})
                  .Await()
                  .ok());
  ASSERT_TRUE(root->PutReference(*target->Ref()).Await().ok());
  ASSERT_TRUE(root->Finalize(data::Chunk{.data = "third"}, {.wait = true})
                  .Await()
                  .ok());

  // First read hits inline fast path and captures sticky mimetype.
  auto first = root->NextChunk();
  ASSERT_TRUE(first.IsReady());
  auto first_val = first.Await();
  ASSERT_TRUE(first_val.ok()) << first_val.status();
  ASSERT_TRUE(first_val->has_value());
  EXPECT_EQ((*first_val)->data, "first");
  EXPECT_EQ((*first_val)->GetMimetype(), "text/plain");
  // Options must be locked once inline logical reading has begun.
  EXPECT_TRUE(absl::IsFailedPrecondition(
      root->SetReaderOptions(stores::ChunkStoreReaderOptions{})));

  // Second read encounters a NodeRef and escalates to LogicalChunkStoreReader.
  auto second = root->NextChunk().Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(second.ok()) << second.status();
  ASSERT_TRUE(second->has_value());
  EXPECT_EQ((*second)->data, "from-ref");
  EXPECT_EQ((*second)->GetMimetype(), "text/plain");

  // Third read inherits sticky mimetype and observes final sequence.
  auto third = root->NextChunk().Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(third.ok()) << third.status();
  ASSERT_TRUE(third->has_value());
  EXPECT_EQ((*third)->data, "third");
  EXPECT_EQ((*third)->GetMimetype(), "text/plain");
  EXPECT_TRUE(root->LogicalSawFinal());

  auto eof = root->NextChunk().Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(eof.ok()) << eof.status();
  EXPECT_FALSE(eof->has_value());
}

TEST(AsyncNodeLogicalFastPath, EscalatesToAsyncWaitAndSupportsResetAndCancel) {
  auto store = *stores::LocalChunkStore::CreateShared("fast-escalate");
  auto node = *AsyncNode::CreateShared(store);
  ASSERT_TRUE(node->PutChunk(data::Chunk{.data = "one"}).Await().ok());

  // Inline fast path reads seq 0 immediately.
  auto first = node->NextChunk();
  ASSERT_TRUE(first.IsReady());
  ASSERT_EQ((*first.Await())->data, "one");

  // Seq 1 is not written yet; must escalate and wait asynchronously.
  auto second = node->NextChunk();
  EXPECT_FALSE(second.IsReady());
  ASSERT_TRUE(
      node->Finalize(data::Chunk{.data = "two"}, {.wait = true}).Await().ok());
  auto second_val = second.Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(second_val.ok()) << second_val.status();
  ASSERT_TRUE(second_val->has_value());
  EXPECT_EQ((*second_val)->data, "two");
  EXPECT_TRUE(node->LogicalSawFinal());

  // ResetReader clears inline and escalated logical state.
  ASSERT_TRUE(node->ResetReader().ok());
  EXPECT_FALSE(node->LogicalSawFinal());
  auto replay = node->NextChunk();
  ASSERT_TRUE(replay.IsReady());
  ASSERT_EQ((*replay.Await())->data, "one");

  // CancelReader cancels an active inline logical cursor.
  node->CancelReader();
  EXPECT_TRUE(absl::IsCancelled(node->GetReaderStatus()));
  EXPECT_TRUE(absl::IsCancelled(node->NextChunk().Await().status()));
}

TEST(AsyncNodeDirectWriterFastPath,
     DirectFinalizeAndCloseKeepWriterAndRetirementConsistent) {
  auto map = *NodeMap::CreateShared();
  auto node = *map->Get("direct-unary");

  // Direct Finalize (write + close) completes synchronously without allocating
  // ChunkStoreWriter::State.
  a11::Task finalized = node->Finalize(data::Chunk{.data = "done"},
                                       {.wait = true, .close = true});
  ASSERT_TRUE(finalized.IsReady());
  ASSERT_TRUE(finalized.Await().ok());

  EXPECT_TRUE(node->GetWriterStatus().ok());
  EXPECT_FALSE(node->WasWriterCancelled());
  EXPECT_FALSE(node->GetWriterAbortStatus().has_value());
  auto writable = node->IsWritable();
  ASSERT_TRUE(writable.IsReady());
  EXPECT_FALSE(*writable.Await());
  EXPECT_TRUE(absl::IsFailedPrecondition(
      node->SetWriterOptions(stores::ChunkStoreWriterOptions{})));

  // Calling writer() after direct close returns a writer in matching settled
  // state.
  auto materialized = node->writer();
  ASSERT_TRUE(materialized.ok()) << materialized.status();
  EXPECT_FALSE((*materialized)->IsWritable());
  ASSERT_TRUE((*materialized)->GetStatus().has_value());
  EXPECT_TRUE((*materialized)->GetStatus()->ok());

  // Already-closed LocalChunkStore retires synchronously via
  // TryGetWriteStatusSync().
  a11::Task retired = map->Retire("direct-unary");
  EXPECT_TRUE(retired.IsReady());
  EXPECT_TRUE(retired.Await().ok());
  EXPECT_FALSE(map->Contains("direct-unary"));

  // Payload remains readable on the retained AsyncNode handle.
  auto chunk = node->NextChunk();
  ASSERT_TRUE(chunk.IsReady());
  auto value = chunk.Await();
  ASSERT_TRUE(value.ok()) << value.status();
  ASSERT_TRUE(value->has_value());
  EXPECT_EQ((*value)->data, "done");
}

TEST(AsyncNodeDirectWriterFastPath,
     DirectCancelPropagatesToMaterializedWriter) {
  auto store = *stores::LocalChunkStore::CreateShared("direct-cancel");
  auto node = *AsyncNode::CreateShared(store);

  auto seq = node->PutChunk(data::Chunk{.data = "first"});
  ASSERT_TRUE(seq.IsReady());
  ASSERT_EQ(*seq.Await(), 0U);

  node->CancelWriter();
  EXPECT_TRUE(node->WasWriterCancelled());
  EXPECT_TRUE(node->GetWriterAbortStatus().has_value());
  EXPECT_TRUE(absl::IsAborted(node->GetWriterStatus()));
  EXPECT_FALSE(*node->IsWritable().Await());

  // Subsequent writes observe the cancelled state.
  EXPECT_TRUE(absl::IsAborted(
      node->PutChunk(data::Chunk{.data = "second"}).Await().status()));

  // Materializing the writer afterwards preserves cancellation metadata.
  auto materialized = node->writer();
  ASSERT_TRUE(materialized.ok()) << materialized.status();
  EXPECT_TRUE((*materialized)->WasCancelled());
  EXPECT_TRUE((*materialized)->GetAbortStatus().has_value());
  EXPECT_FALSE((*materialized)->IsWritable());
}

struct StreamRecord {
  int index = 0;
  std::string label;

  friend bool operator==(const StreamRecord&, const StreamRecord&) = default;
};

inline std::string_view A11SerialTag(data::TypeTag<StreamRecord>) {
  return "a11.test.StreamRecord";
}

inline absl::StatusOr<nlohmann::json> A11ToJson(const StreamRecord& value) {
  return nlohmann::json{{"index", value.index}, {"label", value.label}};
}

inline absl::StatusOr<StreamRecord> A11FromJson(data::TypeTag<StreamRecord>,
                                                const nlohmann::json& json) {
  return StreamRecord{
      .index = json.value("index", 0),
      .label = json.value("label", std::string{}),
  };
}

std::shared_ptr<data::SerializationRegistry> StreamRecordRegistry() {
  auto registry = std::make_shared<data::SerializationRegistry>(
      /*register_defaults=*/true);
  (void)data::RegisterSerializable<StreamRecord>(*registry);
  return registry;
}

TEST(AsyncNodeSyncDecodeTest, NextObjectDecodesWireBytesSynchronously) {
  std::shared_ptr<data::SerializationRegistry> registry =
      StreamRecordRegistry();
  auto store = *stores::LocalChunkStore::CreateShared("sync-wire-decode");
  auto node = *AsyncNode::CreateShared(store, registry);

  const StreamRecord first_expected{.index = 42, .label = "msgpack-wire"};
  const StreamRecord second_expected{.index = 99, .label = "json-wire"};
  absl::StatusOr<data::Chunk> msgpack_chunk =
      registry->ToChunk(first_expected, data::kMsgpackMimetype);
  ASSERT_TRUE(msgpack_chunk.ok()) << msgpack_chunk.status();
  ASSERT_FALSE(msgpack_chunk->HasObject());
  ASSERT_FALSE(msgpack_chunk->data.empty());

  ASSERT_TRUE(node->PutChunk(std::move(*msgpack_chunk), std::nullopt, false)
                  .Await()
                  .ok());
  ASSERT_TRUE(
      node->Put(second_expected, std::nullopt, true, data::kJsonMimetype)
          .Await()
          .ok());

  // Wire-received bytes are decoded synchronously without spawning a fiber.
  a11::Future<std::optional<StreamRecord>> first_future =
      node->NextObject<StreamRecord>();
  EXPECT_TRUE(first_future.IsReady());
  absl::StatusOr<std::optional<StreamRecord>> first = first_future.Await();
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_TRUE(first->has_value());
  EXPECT_EQ(**first, first_expected);

  a11::Future<std::optional<StreamRecord>> second_future =
      node->NextObject<StreamRecord>();
  EXPECT_TRUE(second_future.IsReady());
  absl::StatusOr<std::optional<StreamRecord>> second = second_future.Await();
  ASSERT_TRUE(second.ok()) << second.status();
  ASSERT_TRUE(second->has_value());
  EXPECT_EQ(**second, second_expected);

  a11::Future<std::optional<StreamRecord>> eof_future =
      node->NextObject<StreamRecord>();
  EXPECT_TRUE(eof_future.IsReady());
  absl::StatusOr<std::optional<StreamRecord>> eof = eof_future.Await();
  ASSERT_TRUE(eof.ok()) << eof.status();
  EXPECT_FALSE(eof->has_value());

  // Mismatched in-process ChunkObject fallback also decodes synchronously.
  Counted::Reset();
  const std::shared_ptr<AsyncNode> counted = CountedNode();
  ASSERT_TRUE(counted
                  ->PutObject<Counted>(Counted{.number = 11},
                                       "application/json", std::nullopt, true)
                  .Await()
                  .ok());
  a11::Future<std::optional<nlohmann::json>> fallback_future =
      counted->NextObject<nlohmann::json>();
  EXPECT_TRUE(fallback_future.IsReady());
  absl::StatusOr<std::optional<nlohmann::json>> fallback =
      fallback_future.Await();
  ASSERT_TRUE(fallback.ok()) << fallback.status();
  ASSERT_TRUE(fallback->has_value());
  EXPECT_EQ((*fallback)->value("number", 0), 11);
  EXPECT_EQ(Counted::encodes, 1);
}

TEST(AsyncNodeSyncDecodeTest, NextObjectsDecodesMsgpackStreamInBatches) {
  constexpr int kTotal = 1000;
  constexpr size_t kBatchSize = 64;
  std::shared_ptr<data::SerializationRegistry> registry =
      StreamRecordRegistry();
  auto store = *stores::LocalChunkStore::CreateShared("batch-msgpack-stream");
  auto node = *AsyncNode::CreateShared(store, registry);

  for (int index = 0; index < kTotal; ++index) {
    const StreamRecord record{.index = index,
                              .label = absl::StrCat("item-", index)};
    ASSERT_TRUE(node->Put(record, std::nullopt, index + 1 == kTotal,
                          data::kMsgpackMimetype)
                    .Await()
                    .ok());
  }

  EXPECT_EQ(node->NextObjects<StreamRecord>(0).Await().status().code(),
            absl::StatusCode::kInvalidArgument);

  std::vector<StreamRecord> decoded;
  decoded.reserve(kTotal);
  size_t batch_count = 0;
  while (true) {
    a11::Future<std::vector<StreamRecord>> batch_future =
        node->NextObjects<StreamRecord>(kBatchSize);
    EXPECT_TRUE(batch_future.IsReady());
    absl::StatusOr<std::vector<StreamRecord>> batch = batch_future.Await();
    ASSERT_TRUE(batch.ok()) << batch.status();
    if (batch->empty()) {
      break;
    }
    EXPECT_LE(batch->size(), kBatchSize);
    ++batch_count;
    for (StreamRecord& item : *batch) {
      decoded.push_back(std::move(item));
    }
  }

  EXPECT_EQ(batch_count, (kTotal + kBatchSize - 1) / kBatchSize);
  ASSERT_EQ(decoded.size(), static_cast<size_t>(kTotal));
  for (int index = 0; index < kTotal; ++index) {
    EXPECT_EQ(decoded[static_cast<size_t>(index)].index, index);
    EXPECT_EQ(decoded[static_cast<size_t>(index)].label,
              absl::StrCat("item-", index));
  }
}

TEST(AsyncNodeRetentionPolicyTest, ConsumeOnceStreamsWithBoundedLivePayloads) {
  constexpr int kTotal = 20000;
  constexpr int kWindow = 64;

  auto store = *stores::LocalChunkStore::CreateShared("consume-once-stream");
  auto node = *AsyncNode::CreateShared(store);
  EXPECT_EQ(node->GetRetentionPolicy(), stores::RetentionPolicy::kReplayable);
  node->SetRetentionPolicy(stores::RetentionPolicy::kConsumeOnce);
  EXPECT_EQ(node->GetRetentionPolicy(), stores::RetentionPolicy::kConsumeOnce);
  EXPECT_EQ(store->GetRetentionPolicy(), stores::RetentionPolicy::kConsumeOnce);

  size_t max_live_payloads = 0;
  int received = 0;
  for (int base = 0; base < kTotal; base += kWindow) {
    const int batch_end = std::min(base + kWindow, kTotal);
    for (int index = base; index < batch_end; ++index) {
      ASSERT_TRUE(
          node->PutChunk(data::Chunk{.data = absl::StrCat("payload-", index)},
                         std::nullopt, index + 1 == kTotal)
              .Await()
              .ok());
    }
    max_live_payloads = std::max(max_live_payloads, store->LivePayloadCount());

    a11::Future<std::vector<std::optional<data::NodeFragment>>> batch_future =
        node->NextLogicalFragments(static_cast<size_t>(kWindow));
    ASSERT_TRUE(batch_future.IsReady());
    absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> batch =
        batch_future.Await();
    ASSERT_TRUE(batch.ok()) << batch.status();
    for (const std::optional<data::NodeFragment>& item : *batch) {
      if (!item.has_value()) {
        break;
      }
      ASSERT_EQ(std::get<data::Chunk>(item->data).data,
                absl::StrCat("payload-", received));
      ++received;
    }
    EXPECT_EQ(store->LivePayloadCount(), 0U);
  }

  EXPECT_EQ(received, kTotal);
  EXPECT_LE(max_live_payloads, static_cast<size_t>(kWindow));
  EXPECT_EQ(store->LivePayloadCount(), 0U);
  absl::StatusOr<std::optional<data::Chunk>> eof = node->NextChunk().Await();
  ASSERT_TRUE(eof.ok()) << eof.status();
  EXPECT_FALSE(eof->has_value());

  // Also verify kConsumeOnce remains bounded if the inline cursor escalates to
  // LogicalChunkStoreReader mid-stream after an async wait.
  auto escalated_store =
      *stores::LocalChunkStore::CreateShared("consume-once-escalated");
  auto escalated_node = *AsyncNode::CreateShared(escalated_store);
  escalated_node->SetRetentionPolicy(stores::RetentionPolicy::kConsumeOnce);
  ASSERT_TRUE(
      escalated_node->PutChunk(data::Chunk{.data = "chunk-0"}).Await().ok());
  a11::Future<std::optional<data::Chunk>> first = escalated_node->NextChunk();
  ASSERT_TRUE(first.IsReady());
  ASSERT_EQ((*first.Await())->data, "chunk-0");
  EXPECT_EQ(escalated_store->LivePayloadCount(), 0U);

  // Reading before seq 1 exists forces escalation to LogicalChunkStoreReader.
  a11::Future<std::optional<data::Chunk>> waiting = escalated_node->NextChunk();
  EXPECT_FALSE(waiting.IsReady());
  ASSERT_TRUE(
      escalated_node->PutChunk(data::Chunk{.data = "chunk-1"}).Await().ok());
  absl::StatusOr<std::optional<data::Chunk>> second =
      waiting.Await(absl::Now() + absl::Seconds(2));
  ASSERT_TRUE(second.ok()) << second.status();
  ASSERT_TRUE(second->has_value());
  EXPECT_EQ((*second)->data, "chunk-1");
  EXPECT_EQ(escalated_store->LivePayloadCount(), 0U);

  constexpr int kEscalatedTotal = 200;
  for (int index = 2; index < kEscalatedTotal; ++index) {
    ASSERT_TRUE(
        escalated_node
            ->PutChunk(data::Chunk{.data = absl::StrCat("chunk-", index)},
                       std::nullopt, index + 1 == kEscalatedTotal)
            .Await()
            .ok());
    absl::StatusOr<std::optional<data::Chunk>> next =
        escalated_node->NextChunk().Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(next.ok()) << next.status();
    ASSERT_TRUE(next->has_value());
    EXPECT_EQ((*next)->data, absl::StrCat("chunk-", index));
    EXPECT_LE(escalated_store->LivePayloadCount(), 2U);
  }
  EXPECT_EQ(escalated_store->LivePayloadCount(), 0U);
}

TEST(AsyncNodeTest, CompactFootprintAndLazySlowStateOptions) {
  EXPECT_LE(sizeof(AsyncNode), 152U);

  // Default construction uses GlobalSerializationRegistry and default options.
  auto default_store = *stores::LocalChunkStore::CreateShared("default-opts");
  auto default_node = *AsyncNode::CreateShared(default_store);
  EXPECT_EQ(default_node->serialization_registry().get(),
            &data::GlobalSerializationRegistry());
  EXPECT_EQ(default_node->GetReaderOptions().num_chunks_to_buffer, 32U);
  EXPECT_EQ(default_node->GetWriterOptions().max_chunks_to_write_at_once, 8U);

  // Setting non-default options allocates SlowState and preserves values.
  stores::ChunkStoreReaderOptions custom_read;
  custom_read.num_chunks_to_buffer = 4;
  custom_read.sticky_mimetype = true;
  ASSERT_TRUE(default_node->SetReaderOptions(custom_read).ok());
  EXPECT_EQ(default_node->GetReaderOptions().num_chunks_to_buffer, 4U);
  EXPECT_TRUE(default_node->GetReaderOptions().sticky_mimetype);

  stores::ChunkStoreWriterOptions custom_write;
  custom_write.max_chunks_to_write_at_once = 2;
  custom_write.sticky_mimetype = true;
  ASSERT_TRUE(default_node->SetWriterOptions(custom_write).ok());
  EXPECT_EQ(default_node->GetWriterOptions().max_chunks_to_write_at_once, 2U);
  EXPECT_TRUE(default_node->GetWriterOptions().sticky_mimetype);

  // Custom SerializationRegistry is retained independently of global registry.
  auto custom_registry = std::make_shared<data::SerializationRegistry>(false);
  ASSERT_TRUE(default_node->SetSerializationRegistry(custom_registry).ok());
  EXPECT_EQ(default_node->serialization_registry(), custom_registry);

  // Resetting reader with new options updates them cleanly.
  stores::ChunkStoreReaderOptions reset_read;
  reset_read.num_chunks_to_buffer = 16;
  ASSERT_TRUE(default_node->ResetReader(reset_read).ok());
  EXPECT_EQ(default_node->GetReaderOptions().num_chunks_to_buffer, 16U);
  EXPECT_FALSE(default_node->GetReaderOptions().sticky_mimetype);
}

TEST(AsyncNodeTest, NodeMapTransparentLookupForLocalAndCustomStores) {
  // Default LocalChunkStore path borrows LocalChunkStore::id_view().
  auto local_map = *NodeMap::CreateShared();
  const std::string long_id =
      "01234567-89ab-cdef-0123-456789abcdef#output_port_name";
  auto local_node = *local_map->Get(long_id);
  EXPECT_TRUE(local_map->Contains(std::string_view(long_id)));
  EXPECT_EQ(*local_map->GetIfExists(std::string_view(long_id)), local_node);
  EXPECT_EQ(local_map->Ids(), (std::vector<std::string>{long_id}));
  EXPECT_EQ(*local_map->Discard(std::string_view(long_id), local_node),
            local_node);
  EXPECT_FALSE(local_map->Contains(std::string_view(long_id)));

  // Custom factory path stores key in AsyncNode::SlowState::node_map_key.
  int factory_calls = 0;
  auto custom_map = *NodeMap::CreateShared(
      [&factory_calls](std::string id)
          -> absl::StatusOr<std::shared_ptr<stores::ChunkStore>> {
        ++factory_calls;
        return stores::LocalChunkStore::CreateShared(std::move(id));
      });
  auto custom_node = *custom_map->Get(long_id);
  EXPECT_EQ(factory_calls, 1);
  EXPECT_TRUE(custom_map->Contains(std::string_view(long_id)));
  EXPECT_EQ(*custom_map->Get(long_id), custom_node);
  EXPECT_EQ(factory_calls, 1);
  EXPECT_EQ(*custom_map->GetIfExists(std::string_view(long_id)), custom_node);
  EXPECT_EQ(custom_map->Ids(), (std::vector<std::string>{long_id}));
  EXPECT_EQ(*custom_map->Discard(std::string_view(long_id), custom_node),
            custom_node);
  EXPECT_EQ(custom_map->Size(), 0U);
}

#if !defined(__EMSCRIPTEN__)
// Spawns 800 OS threads synchronously; Emscripten runs a single pthread worker.
TEST(AsyncNodeTest,
     DirectPutValidatedRacingAbortWithStatusNeverReturnsRawFailedPrecondition) {
  const absl::Status cancel_status = absl::CancelledError("cancelled call");
  for (int iter = 0; iter < 400; ++iter) {
    auto store = *stores::LocalChunkStore::CreateShared(
        absl::StrCat("race-node-", iter));
    auto node = *AsyncNode::CreateShared(store);

    std::atomic<bool> go{false};
    absl::Status put_status = absl::OkStatus();
    absl::Status abort_status = absl::OkStatus();

    std::thread putter([&] {
      while (!go.load(std::memory_order_acquire)) {}
      data::NodeFragment fragment{
          .id = absl::StrCat("race-node-", iter),
          .data = data::Chunk{.data = "payload"},
          .seq = 0,
          .continued = (iter % 2) == 0,
      };
      put_status = node->PutFragmentValidated(std::move(fragment))
                       .Await(absl::Now() + absl::Seconds(5))
                       .status();
      if ((iter % 3) == 0) {
        (void)node->Close().Await(absl::Now() + absl::Seconds(5));
      }
    });

    std::thread aborter([&] {
      while (!go.load(std::memory_order_acquire)) {}
      abort_status = node->AbortWithStatus(cancel_status)
                         .Await(absl::Now() + absl::Seconds(5))
                         .status();
    });

    go.store(true, std::memory_order_release);
    putter.join();
    aborter.join();

    if (!put_status.ok()) {
      EXPECT_EQ(put_status.code(), absl::StatusCode::kCancelled)
          << "iter=" << iter << " status=" << put_status;
    }
    EXPECT_TRUE(abort_status.ok() || absl::IsFailedPrecondition(abort_status))
        << "iter=" << iter << " abort_status=" << abort_status;
  }
}
#endif  // !defined(__EMSCRIPTEN__)

}  // namespace
}  // namespace a11::nodes
