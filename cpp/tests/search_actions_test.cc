/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <memory>

#include <gtest/gtest.h>

#include "a11/json_codec.h"
#include "a11/nodes/async_node.h"
#include "sdk/flow/actions/ports.h"
#include "sdk/search/actions.h"
#include "sdk/search/log_tree.h"

namespace a11::sdk::search {
namespace {
namespace flow = ::a11::sdk::flow;

class OwnedSource final : public io::Source, public io::RandomAccess {
 public:
  explicit OwnedSource(std::shared_ptr<const std::string> text)
      : text_(std::move(text)), source_(*text_) {}

  absl::StatusOr<size_t> Read(io::MutableBytes bytes) override {
    return source_.Read(bytes);
  }

  absl::StatusOr<size_t> ReadAt(io::Offset offset,
                                io::MutableBytes bytes) const override {
    return source_.ReadAt(offset, bytes);
  }

 private:
  std::shared_ptr<const std::string> text_;
  io::MemorySource source_;
};

absl::Status Put(const std::shared_ptr<actions::Action>& action,
                 std::string_view name, const nlohmann::json& value) {
  ABSL_ASSIGN_OR_RETURN(auto node, action->GetInput(name));
  ABSL_ASSIGN_OR_RETURN(auto chunk, flow::JsonChunk(value));
  return node->PutChunk(std::move(chunk), std::nullopt, true).Await().status();
}

std::vector<std::string> Read(const std::shared_ptr<actions::Action>& action,
                              std::string_view name) {
  std::vector<std::string> result;
  auto node = action->GetOutput(name);
  if (!node.ok()) {
    return result;
  }
  while (true) {
    auto chunk = (*node)->NextChunk(absl::Seconds(5)).Await();
    if (!chunk.ok() || !*chunk) {
      break;
    }
    if (!(**chunk).IsNull()) {
      result.push_back((**chunk).data);
    }
  }
  return result;
}

TEST(SearchLogs, AuthorizedRetainedViewSharesPayloadAndSupportsStaleIndexes) {
  auto chunk = std::make_shared<data::Chunk>();
  chunk->data = "needle log entry";
  chunk->metadata = data::ChunkMetadata{.mimetype = "text/plain"};
  chunk->metadata->attributes["level"] = "WARNING";
  chunk->metadata->attributes["channel"] = "build";
  std::vector<RetainedLogEntry> entries{{9, "v1", chunk, "compile", "call-9"}};
  auto tree = LogTree(entries, {.minimum_level = actions::LogLevel::kWarning,
                                .channel = "build"});
  ASSERT_TRUE(tree.ok()) << tree.status();
  auto builder_result = a11::search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  ASSERT_TRUE(a11::search::IndexTree(**tree, builder).complete());
  auto index = builder.Finish();
  ASSERT_TRUE(index.ok());
  auto query = a11::search::Query::Compile(
      "needle", {.kind = a11::search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  a11::search::TreeOptions options;
  options.index = &*index;
  options.scan.mode = a11::search::ResultMode::kCount;
  auto result = a11::search::SearchTree(**tree, *query, {}, options);
  EXPECT_EQ(result.matches, 1);
  EXPECT_TRUE(result.complete());
  auto hidden = LogTree(entries, {.minimum_level = actions::LogLevel::kError});
  ASSERT_TRUE(hidden.ok());
  EXPECT_EQ(a11::search::SearchTree(**hidden, *query, {}, options).matches, 0);
  auto changed = std::make_shared<data::Chunk>();
  changed->data = "new unseen phrase";
  entries[0].chunk = changed;
  entries[0].revision = "v2";
  auto updated = LogTree(entries);
  ASSERT_TRUE(updated.ok());
  auto fresh = a11::search::Query::Compile(
      "unseen", {.kind = a11::search::PatternKind::kLiteral});
  ASSERT_TRUE(fresh.ok());
  EXPECT_EQ(a11::search::SearchTree(**updated, *fresh, {}, options).matches, 1);
  EXPECT_FALSE(LogTree(entries, {.max_metadata_bytes = 1}).ok());
}

TEST(SearchActions, CapabilitySearchRangeAndIndex) {
  auto pool = BlockingPool::CreateShared(size_t{2});
  ASSERT_TRUE(pool.ok());
  std::shared_ptr<BlockingPool> owned_pool = std::move(*pool);
  auto registry = std::make_shared<actions::ActionRegistry>();
  auto text = std::make_shared<const std::string>("needle\nother needle\n");
  SearchResources resources;
  resources.pool = owned_pool;
  resources.source =
      [text](const std::shared_ptr<actions::Action>&,
             std::string_view token) -> absl::StatusOr<SourceLease> {
    if (token != "document") {
      return absl::PermissionDeniedError("Unknown capability");
    }
    return SourceLease{std::make_unique<OwnedSource>(text), "immutable-1", 7};
  };
  resources.scan.max_matches = 2;
  ASSERT_TRUE(RegisterSearchActions(*registry, std::move(resources)).ok());
  EXPECT_TRUE(registry->IsRegistered("search_content"));
  EXPECT_FALSE(registry->IsRegistered("search_tree"));
  EXPECT_FALSE(registry->IsRegistered("transfer_bytes"));
  auto action = registry->MakeAction("search_content");
  ASSERT_TRUE(action.ok());
  ASSERT_TRUE(Put(*action, "source", "document").ok());
  ASSERT_TRUE(Put(*action, "pattern", "needle").ok());
  // An omitted options port uses defaults without starting an input reader.
  ASSERT_TRUE((*action)->Run().ok());
  EXPECT_EQ(Read(*action, "matches").size(), 2);
  auto stats = Read(*action, "statistics");
  ASSERT_EQ(stats.size(), 1);
  auto parsed = ::a11::ParseJson(stats[0], "search action statistics");
  ASSERT_TRUE(parsed.ok());
  EXPECT_EQ(parsed->at("matches"), 2);
  auto range = registry->MakeAction("read_range");
  ASSERT_TRUE(range.ok());
  ASSERT_TRUE(Put(*range, "source", "document").ok());
  ASSERT_TRUE(Put(*range, "options", {{"offset", 7}, {"length", 5}}).ok());
  ASSERT_TRUE((*range)->Run().ok());
  auto bytes = Read(*range, "bytes");
  ASSERT_EQ(bytes.size(), 1);
  EXPECT_EQ(bytes[0], "other");
  EXPECT_EQ(Read(*range, "statistics").size(), 1);
  auto index = registry->MakeAction("index_content");
  ASSERT_TRUE(index.ok());
  ASSERT_TRUE(Put(*index, "source", "document").ok());
  ASSERT_TRUE((*index)->Run().ok());
  auto pieces = Read(*index, "bytes");
  std::string serialized;
  for (const auto& piece : pieces) {
    serialized += piece;
  }
  io::MemorySource input(serialized);
  auto snapshot = ::a11::search::TrigramSnapshot::Read(input);
  ASSERT_TRUE(snapshot.ok()) << snapshot.status();
  EXPECT_EQ(snapshot->documents(), 1);
  EXPECT_EQ(Read(*index, "statistics").size(), 1);
  owned_pool->WaitIdle();
}

TEST(SearchActions, TreeIndexUsesAuthorizedFactoryAndPublishesSnapshot) {
  auto pool = BlockingPool::CreateShared(size_t{1});
  ASSERT_TRUE(pool.ok());
  std::shared_ptr<BlockingPool> owned = std::move(*pool);
  auto registry = std::make_shared<actions::ActionRegistry>();
  SearchResources resources;
  resources.pool = owned;
  resources.tree = [](const std::shared_ptr<actions::Action>&,
                      std::string_view token)
      -> absl::StatusOr<std::unique_ptr<a11::search::TreeProvider>> {
    if (token != "logs") {
      return absl::PermissionDeniedError("Unknown collection");
    }
    auto tree = std::make_unique<a11::search::MemoryTree>();
    ABSL_RETURN_IF_ERROR(
        tree->AddFile("root", "one", "one",
                      std::make_shared<const std::string>("needle"), 11, "v1"));
    return tree;
  };
  ASSERT_TRUE(RegisterSearchActions(*registry, std::move(resources)).ok());
  EXPECT_TRUE(registry->IsRegistered("index_tree"));
  EXPECT_FALSE(registry->IsRegistered("index_content"));
  auto action = registry->MakeAction("index_tree");
  ASSERT_TRUE(action.ok());
  ASSERT_TRUE(Put(*action, "source", "logs").ok());
  ASSERT_TRUE((*action)->Run().ok());
  std::string bytes;
  for (const auto& piece : Read(*action, "bytes")) {
    bytes += piece;
  }
  io::MemorySource source(bytes);
  auto snapshot = a11::search::TrigramSnapshot::Read(source);
  ASSERT_TRUE(snapshot.ok()) << snapshot.status();
  EXPECT_TRUE(snapshot->MatchesRevision(11, "v1"));
  const auto progress = Read(*action, "progress");
  ASSERT_FALSE(progress.empty());
  auto parsed = ::a11::ParseJson(progress.back(), "tree indexing progress");
  ASSERT_TRUE(parsed.ok());
  EXPECT_EQ(parsed->at("indexed"), 1);
  EXPECT_EQ(parsed->at("reused"), 0);
  EXPECT_EQ(Read(*action, "statistics").size(), 1);
  owned->WaitIdle();
}

TEST(SearchActions, NoImplicitHostFilesystemAccess) {
  auto pool = BlockingPool::CreateShared(size_t{1});
  ASSERT_TRUE(pool.ok());
  std::shared_ptr<BlockingPool> owned = std::move(*pool);
  auto registry = std::make_shared<actions::ActionRegistry>();
  SearchResources resources;
  resources.pool = owned;
  ASSERT_TRUE(RegisterSearchActions(*registry, std::move(resources)).ok());
  EXPECT_FALSE(registry->IsRegistered("search_content"));
  EXPECT_FALSE(registry->IsRegistered("read_range"));
}
}  // namespace
}  // namespace a11::sdk::search
