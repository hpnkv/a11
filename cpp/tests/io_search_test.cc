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

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <thread>

#include <absl/time/clock.h>
#include <gtest/gtest.h>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "a11/internal/regex.h"
#include "a11/io/arena.h"
#include "a11/io/buffer.h"
#include "a11/io/buffer_builder.h"
#include "a11/io/file.h"
#include "a11/io/navigation.h"
#include "a11/io/read_all.h"
#include "a11/search/tree.h"
#include "thread/introspect.h"
#include "thread/select.h"

namespace a11 {
namespace {

TEST(IoSegments, BorrowSliceCursor) {
  const std::array<io::Bytes, 5> parts{"ab", "", "cd", "e", "f"};
  auto view = io::SegmentedView::Create(parts);
  ASSERT_TRUE(view.ok());
  EXPECT_EQ(view->size(), 6);
  auto slice = view->Slice(1, 4);
  ASSERT_TRUE(slice.ok());
  EXPECT_EQ(*slice->Copy(4), "bcde");
  EXPECT_FALSE(slice->Copy(3).ok());
  io::Cursor cursor(*view);
  ASSERT_TRUE(cursor.Advance(3).ok());
  EXPECT_EQ(cursor.Peek(), "d");
  ASSERT_TRUE(cursor.Seek(1).ok());
  EXPECT_EQ(cursor.Peek(), "b");
  ASSERT_TRUE(cursor.Seek(6).ok());
  EXPECT_TRUE(cursor.Peek().empty());
  EXPECT_FALSE(cursor.Advance(1).ok());
}

TEST(SearchQuery, BasicModes) {
  auto literal =
      search::Query::Compile("aba", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(literal.ok());
  const auto result = search::Scan(std::string_view("abababa\naba"), *literal,
                                   {}, {.mode = search::ResultMode::kCount});
  EXPECT_TRUE(result.complete());
  EXPECT_EQ(result.matches, 3);
  auto regex = search::Query::Compile("(ab)(a)");
  ASSERT_TRUE(regex.ok());
  auto match = regex->Find("xxaba", 0, true);
  ASSERT_TRUE(match.ok());
  ASSERT_TRUE(*match);
  EXPECT_EQ((**match).captures.size(), 3);
  EXPECT_EQ((**match).range.offset, 2);
}

TEST(SearchTree, ParallelAndIndex) {
  search::MemoryTree tree;
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  for (unsigned i = 0; i < 20; ++i) {
    std::string text = i % 2 == 0 ? "needle\n" : "haystack\n";
    std::string id = std::to_string(i);
    ASSERT_TRUE(tree.AddFile("root", id, "file" + id,
                             std::make_shared<const std::string>(text), i, "v1")
                    .ok());
    ASSERT_TRUE(builder.Begin(i, "v1").ok());
    ASSERT_TRUE(builder.Append(text).ok());
    ASSERT_TRUE(builder.Commit().ok());
  }
  auto index = builder.Finish();
  ASSERT_TRUE(index.ok());
  auto query =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  auto pool = a11::BlockingPool::Create(size_t{2});
  ASSERT_TRUE(pool.ok());
  search::TreeOptions options;
  options.scan.mode = search::ResultMode::kCount;
  options.pool = &*pool;
  options.ordering = search::Ordering::kUnordered;
  options.index = &*index;
  const auto result = search::SearchTree(tree, *query, {}, options);
  EXPECT_TRUE(result.complete()) << result.status;
  EXPECT_EQ(result.matches, 10);
  EXPECT_EQ(result.files_pruned, 10);
}

class ShortSource final : public io::Source {
 public:
  explicit ShortSource(std::string_view bytes, size_t chunk = 3,
                       size_t fail_after = std::string_view::npos)
      : bytes_(bytes), chunk_(chunk), fail_after_(fail_after) {}

  absl::StatusOr<size_t> Read(io::MutableBytes destination) override {
    if (position_ >= fail_after_) {
      return absl::UnavailableError("injected read failure");
    }
    const size_t n =
        std::min({chunk_, destination.size(), bytes_.size() - position_,
                  fail_after_ - position_});
    if (n != 0) {
      std::memcpy(destination.data(), bytes_.data() + position_, n);
    }
    position_ += n;
    return n;
  }

 private:
  std::string_view bytes_;
  size_t chunk_, fail_after_, position_ = 0;
};

class ShortSink final : public io::Sink {
 public:
  std::string bytes;
  size_t chunk = 2;
  size_t fail_after = std::string_view::npos;

  absl::StatusOr<size_t> Write(io::Bytes input) override {
    if (bytes.size() >= fail_after) {
      return absl::UnavailableError("injected write failure");
    }
    const size_t n = std::min({chunk, input.size(), fail_after - bytes.size()});
    bytes.append(input.substr(0, n));
    return n;
  }
};

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    static std::atomic<unsigned> counter{0};
    path = std::filesystem::temp_directory_path() /
           ("a11-io-test-" + std::to_string(absl::ToUnixNanos(absl::Now())) +
            "-" + std::to_string(counter++));
    std::filesystem::create_directory(path);
  }

  ~TempDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  void Write(std::string_view name, std::string_view bytes) const {
    const auto target = path / name;
    std::filesystem::create_directories(target.parent_path());
    std::ofstream output(target, std::ios::binary);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  }
};

TEST(IoOwnership, RetainedExternalAndDetachedSlices) {
  std::atomic<unsigned> released{0};
  std::string text(1024 * 1024, 'x');
  auto cord =
      absl::MakeCordFromExternal(text, [&](absl::string_view) { ++released; });
  auto retained = cord.Subcord(100, 128);
  auto detached = io::DetachedSlice(cord, 100, 128);
  cord.Clear();
  EXPECT_EQ(released, 0);
  retained.Clear();
  EXPECT_EQ(released, 1);
  ASSERT_TRUE(detached.ok());
  EXPECT_EQ(detached->size(), 128);
  EXPECT_FALSE(io::DetachedSlice(*detached, SIZE_MAX, 1).ok());
}

TEST(IoSegments, RandomSlicesAndPositionedReads) {
  std::mt19937 random(77);
  for (unsigned attempt = 0; attempt < 80; ++attempt) {
    std::string bytes(300, '\0');
    for (auto& c : bytes) {
      c = static_cast<char>(random() % 256);
    }
    std::vector<io::Bytes> parts;
    for (size_t at = 0; at < bytes.size();) {
      const size_t n = std::min<size_t>(1 + random() % 17, bytes.size() - at);
      parts.emplace_back(bytes.data() + at, n);
      parts.emplace_back();
      at += n;
    }
    auto view = io::SegmentedView::Create(parts);
    ASSERT_TRUE(view.ok());
    io::SegmentSource source(*view);
    io::Cursor cursor(*view);
    for (size_t at = 0; at <= bytes.size(); ++at) {
      ASSERT_TRUE(cursor.Seek(at).ok());
      auto suffix = view->At(at);
      ASSERT_TRUE(suffix.ok());
      EXPECT_EQ(*suffix, cursor.Peek());
      std::array<char, 19> buffer{};
      auto n = source.ReadAt(at, buffer);
      ASSERT_TRUE(n.ok());
      EXPECT_EQ(std::string_view(buffer.data(), *n),
                std::string_view(bytes).substr(at, buffer.size()));
    }
    auto slice = view->Slice(10, 270);
    ASSERT_TRUE(slice.ok());
    EXPECT_EQ(*slice->Copy(270), bytes.substr(10, 270));
    EXPECT_FALSE(view->Slice(UINT64_MAX, 1).ok());
  }
}

TEST(IoTransfer, ShortProgressFaultsAndBudgets) {
  ShortSource source("abcdefghijk");
  ShortSink sink;
  const auto result = io::Transfer(source, sink);
  EXPECT_TRUE(result.status.ok());
  EXPECT_TRUE(result.eof);
  EXPECT_EQ(sink.bytes, "abcdefghijk");
  ShortSource source2("abcdefghijk");
  ShortSink sink2;
  sink2.fail_after = 5;
  const auto failed = io::Transfer(source2, sink2);
  EXPECT_TRUE(absl::IsUnavailable(failed.status));
  EXPECT_EQ(failed.bytes_written, 5);
  EXPECT_EQ(sink2.bytes, "abcde");
  ShortSource source3("abc");
  ShortSink stalled;
  stalled.chunk = 0;
  EXPECT_TRUE(absl::IsDataLoss(io::Transfer(source3, stalled).status));
  ShortSource source4("abcdef");
  ShortSink bounded;
  const auto limited = io::Transfer(source4, bounded, {.max_bytes = 4});
  EXPECT_EQ(bounded.bytes, "abcd");
  EXPECT_FALSE(limited.eof);
  ShortSource source5("abc");
  ShortSink callback;
  const auto raised = io::Transfer(
      source5, callback, {},
      [](io::Bytes) -> absl::Status { throw std::runtime_error("observer"); });
  EXPECT_TRUE(absl::IsUnknown(raised.status));
  EXPECT_TRUE(callback.bytes.empty());
}

TEST(IoRecords, EveryBoundaryAndLongRecordLimit) {
  const std::string text = "a\n\nbcd\nef";
  for (size_t chunk = 1; chunk < 12; ++chunk) {
    ShortSource source(text, chunk);
    std::vector<std::string> records;
    std::vector<io::Offset> offsets;
    auto result = io::ForEachRecord(
        source,
        [&](const io::Record& record) -> absl::StatusOr<bool> {
          records.emplace_back(record.bytes);
          offsets.push_back(record.offset);
          return true;
        },
        {.input = {.buffer_bytes = chunk}});
    EXPECT_TRUE(result.status.ok());
    EXPECT_TRUE(result.eof);
    EXPECT_EQ(records, (std::vector<std::string>{"a", "", "bcd", "ef"}));
    EXPECT_EQ(offsets, (std::vector<io::Offset>{0, 2, 3, 7}));
  }
  ShortSource source("abcdef\n", 2);
  const auto result = io::ForEachRecord(
      source, [](const io::Record&) -> absl::StatusOr<bool> { return true; },
      {.max_record_bytes = 5});
  EXPECT_TRUE(absl::IsResourceExhausted(result.status));
  EXPECT_EQ(result.records, 0);
}

TEST(IoNavigation, SparseIndexAndPartialCoverage) {
  const std::string text = "abc\n\ndefghijklmnop\nend";
  io::LineIndex index(3);
  for (char c : text) {
    ASSERT_TRUE(index.Append(std::string_view(&c, 1)).ok());
  }
  EXPECT_EQ(index.newlines(), 3);
  EXPECT_LT(index.checkpoints(), text.size());
  io::MemorySource source(text);
  for (size_t at = 0; at <= text.size(); ++at) {
    auto position = index.Locate(source, at);
    ASSERT_TRUE(position.ok());
    EXPECT_EQ(
        position->line,
        1 + std::count(text.begin(),
                       text.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
    const auto last = at == 0 ? std::string::npos : text.rfind('\n', at - 1);
    EXPECT_EQ(position->byte_column,
              last == std::string::npos ? at + 1 : at - last);
  }
  EXPECT_FALSE(index.Locate(source, text.size() + 1).ok());
  io::MemorySource truncated("a");
  EXPECT_TRUE(absl::IsDataLoss(index.Locate(truncated, 2).status()));
  io::LineIndex invalid(0);
  EXPECT_FALSE(invalid.Append("a").ok());
}

TEST(SearchLiteral, RandomSegmentationOverlapAndEmpty) {
  std::mt19937 random(334);
  for (unsigned attempt = 0; attempt < 200; ++attempt) {
    std::string text(400, 'a');
    for (auto& c : text) {
      c = static_cast<char>('a' + random() % 4);
    }
    const std::string pattern =
        attempt % 7 == 0 ? "" : text.substr(random() % 100, random() % 14 + 1);
    search::Literal literal(pattern);
    search::Literal::State state;
    std::vector<io::Offset> actual, expected;
    for (size_t at = 0; at <= text.size();) {
      const size_t n = std::min<size_t>(random() % 19 + 1, text.size() - at);
      auto next =
          literal.Feed(state, std::string_view(text).substr(at, n),
                       [&](search::Range range) -> absl::StatusOr<bool> {
                         actual.push_back(range.offset);
                         return true;
                       });
      ASSERT_TRUE(next.ok());
      ASSERT_TRUE(*next);
      at += n;
      if (at == text.size()) {
        break;
      }
    }
    for (size_t at = 0; at <= text.size();) {
      const size_t match = text.find(pattern, at);
      if (match == std::string::npos) {
        break;
      }
      expected.push_back(match);
      at = match + 1;
    }
    EXPECT_EQ(actual, expected);
    for (size_t at : {size_t{0}, size_t{35}, size_t{401}}) {
      const auto found = literal.Find(text, at);
      const auto reference = text.find(pattern, at);
      ASSERT_EQ(found.has_value(), reference != std::string::npos);
      if (found) {
        EXPECT_EQ(found->offset, reference);
      }
    }
  }
  search::Literal long_literal(std::string(100, 'a') + 'b');
  EXPECT_FALSE(long_literal.Find(std::string(100000, 'a')));
  search::Literal::State overflow{UINT64_MAX, 0, false};
  EXPECT_TRUE(absl::IsOutOfRange(
      long_literal
          .Feed(overflow, "a",
                [](search::Range) -> absl::StatusOr<bool> { return true; })
          .status()));
}

TEST(SearchQuery, Re2DifferentialAndZeroLength) {
  const std::array<std::string, 10> patterns{
      "",          "a.*b",       "(a|b)+",          "^a?$",
      "\\bfoo\\b", "(?i)alpha",  "(\\p{L}+)(\\d*)", "a*",
      "z|a",       "(?:ab){2,4}"};
  const std::array<std::string, 5> texts{"", "ababa foo ALPHA 123", "éαβ 123",
                                         "aaabbbbb", "\xff\x80"};
  for (const auto& pattern : patterns) {
    auto query = search::Query::Compile(pattern);
    auto direct = internal::CompileRegex(pattern);
    ASSERT_TRUE(query.ok());
    ASSERT_TRUE(direct.ok());
    for (const auto& text : texts) {
      for (size_t start = 0; start <= text.size(); ++start) {
        auto actual = query->Find(text, start);
        auto expected = direct->FindRange(text, start);
        ASSERT_TRUE(actual.ok());
        ASSERT_TRUE(expected.ok());
        ASSERT_EQ(actual->has_value(), expected->has_value());
        if (*actual) {
          EXPECT_EQ((**actual).range.offset, (**expected).first);
          EXPECT_EQ((**actual).range.length,
                    (**expected).second - (**expected).first);
        }
      }
    }
  }
  auto empty = search::Query::Compile("");
  ASSERT_TRUE(empty.ok());
  auto result = search::Scan(std::string_view("éa"), *empty, {},
                             {.mode = search::ResultMode::kCount});
  EXPECT_EQ(result.matches, 3);
  auto bytes =
      search::Query::Compile("", {.encoding = search::Encoding::kBytes});
  ASSERT_TRUE(bytes.ok());
  EXPECT_EQ(search::Scan(std::string_view("éa"), *bytes, {},
                         {.mode = search::ResultMode::kCount})
                .matches,
            4);
}

TEST(SearchQuery, WholeWordsAlternativesCaseAndCaptures) {
  const std::array<std::string, 2> patterns{"a", "ab"};
  auto query = search::Query::Compile(patterns, {.whole_word = true});
  ASSERT_TRUE(query.ok());
  auto found = query->Find("ab");
  ASSERT_TRUE(found.ok());
  ASSERT_TRUE(*found);
  EXPECT_EQ((**found).range.length, 2);
  auto symbols = search::Query::Compile("-", {.whole_word = true});
  ASSERT_TRUE(symbols.ok());
  EXPECT_TRUE(*symbols->Find(" - "));
  EXPECT_FALSE(*symbols->Find("a-b"));
  auto smart =
      search::Query::Compile("hello", {.case_mode = search::CaseMode::kSmart});
  ASSERT_TRUE(smart.ok());
  EXPECT_TRUE(*smart->Find("HELLO"));
  auto upper =
      search::Query::Compile("Hello", {.case_mode = search::CaseMode::kSmart});
  ASSERT_TRUE(upper.ok());
  EXPECT_FALSE(*upper->Find("HELLO"));
  auto captures = search::Query::Compile("(ab)(c)?", {.whole_word = true});
  ASSERT_TRUE(captures.ok());
  auto match = captures->Find(" ab ", 0, true);
  ASSERT_TRUE(match.ok());
  ASSERT_TRUE(*match);
  EXPECT_EQ((**match).captures.size(), 3);
  EXPECT_EQ((**match).range.offset, 1);
  EXPECT_FALSE((**match).captures[2]);
  EXPECT_TRUE(*captures->Find("!ab ab", 1));
}

TEST(SearchScan, SegmentedStreamsLimitsAndFaults) {
  const std::string text = "xxneedle\nyyneedle\nneedle";
  auto query =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  std::vector<search::Range> reference;
  const auto expected = search::Scan(
      text, *query, [&](const search::Event& e) -> absl::StatusOr<bool> {
        reference.push_back(e.match.range);
        return true;
      });
  ASSERT_TRUE(expected.complete());
  for (size_t chunk = 1; chunk < text.size(); ++chunk) {
    ShortSource source(text, chunk);
    std::vector<search::Range> ranges;
    const auto result =
        search::Scan(source, *query,
                     [&](const search::Event& e) -> absl::StatusOr<bool> {
                       ranges.push_back(e.match.range);
                       return true;
                     },
                     {.buffer_bytes = chunk});
    EXPECT_TRUE(result.complete()) << result.status;
    EXPECT_EQ(ranges, reference);
  }
  thread::PermanentEvent cancellation;
  cancellation.Notify();
  EXPECT_TRUE(absl::IsCancelled(
      search::Scan(text, *query, {}, {.control = {.cancel = &cancellation}})
          .status));
  EXPECT_TRUE(absl::IsDeadlineExceeded(
      search::Scan(text, *query, {},
                   {.control = {.deadline = absl::InfinitePast()}})
          .status));
  auto limited = search::Scan(text, *query, {}, {.max_matches = 1});
  EXPECT_EQ(limited.matches, 1);
  EXPECT_EQ(limited.stop, search::StopReason::kResultLimit);
  ShortSource failed(text, 8, 12);
  auto partial = search::Scan(failed, *query);
  EXPECT_TRUE(absl::IsUnavailable(partial.status));
  EXPECT_EQ(partial.matches, 1);
  auto raised = search::Scan(text, *query,
                             [](const search::Event&) -> absl::StatusOr<bool> {
                               throw std::runtime_error("visitor");
                             });
  EXPECT_TRUE(absl::IsUnknown(raised.status));
  auto multiline = search::Query::Compile("needle\\nyy");
  ASSERT_TRUE(multiline.ok());
  EXPECT_EQ(search::Scan(text, *multiline).matches, 0);
  EXPECT_EQ(search::Scan(text, *multiline, {}, {.multiline = true}).matches, 1);
  ShortSource multiline_source(text, 1);
  EXPECT_EQ(search::Scan(multiline_source, *multiline, {}, {.multiline = true})
                .matches,
            1);
  EXPECT_TRUE(absl::IsResourceExhausted(
      search::Scan(text, *query, {},
                   {.max_record_bytes = 2, .context_bytes = 1})
          .status));
}

TEST(SearchGlob, ClassesEscapesAndSubsequence) {
  auto glob = search::Glob::Compile("**/a[0-9]?.cc");
  ASSERT_TRUE(glob.ok());
  EXPECT_TRUE(glob->Matches("a19.cc"));
  EXPECT_TRUE(glob->Matches("sub/a1x.cc"));
  EXPECT_FALSE(glob->Matches("sub/a1.cc"));
  auto escaped = search::Glob::Compile("a\\*b");
  ASSERT_TRUE(escaped.ok());
  EXPECT_TRUE(escaped->Matches("a*b"));
  EXPECT_FALSE(search::Glob::Compile("[").ok());
  EXPECT_TRUE(search::SubsequenceScore("SomeFile.cc", "sfc"));
  EXPECT_FALSE(search::SubsequenceScore("SomeFile.cc", "zzz"));
}

TEST(SearchIndex, SegmentsSnapshotsUpdatesStalenessAndLimits) {
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  ASSERT_TRUE(builder.Begin(1, "first").ok());
  ASSERT_TRUE(builder.Append("ab").ok());
  ASSERT_TRUE(builder.Append("cd").ok());
  ASSERT_TRUE(builder.Commit().ok());
  auto first = builder.Finish();
  ASSERT_TRUE(first.ok());
  EXPECT_TRUE(first->Select("bcd").MayContain(1, "first"));
  EXPECT_FALSE(first->Select("xyz").MayContain(1, "first"));
  EXPECT_TRUE(first->Select("xyz").MayContain(1, "edited"));
  EXPECT_TRUE(first->Select("xyz").MayContain(2, "first"));
  ASSERT_TRUE(builder.Begin(1, "second").ok());
  ASSERT_TRUE(builder.Append("xyz").ok());
  ASSERT_TRUE(builder.Commit().ok());
  auto second = builder.Finish();
  ASSERT_TRUE(second.ok());
  EXPECT_FALSE(second->Select("bcd").MayContain(1, "second"));
  EXPECT_TRUE(first->Select("bcd").MayContain(1, "first"));
  ASSERT_TRUE(builder.Remove(1).ok());
  auto removed = builder.Finish();
  ASSERT_TRUE(removed.ok());
  EXPECT_EQ(removed->documents(), 0);
  auto limited_result = search::TrigramBuilder::Create(
      search::IndexLimits{.max_document_trigrams = 1});
  ASSERT_TRUE(limited_result.ok()) << limited_result.status();
  auto& limited = *limited_result;
  ASSERT_TRUE(limited.Begin(9, "v").ok());
  EXPECT_TRUE(absl::IsResourceExhausted(limited.Append("abcdef")));
  EXPECT_FALSE(limited.Commit().ok());
  limited.Abort();
  EXPECT_EQ(limited.Finish()->documents(), 0);
  thread::PermanentEvent cancellation;
  cancellation.Notify();
  ASSERT_TRUE(builder.Begin(1, "third").ok());
  EXPECT_TRUE(
      absl::IsCancelled(builder.Append("abc", {.cancel = &cancellation})));
  builder.Abort();
}

TEST(SearchIndex, DifferentialAgainstScanning) {
  std::mt19937 random(876);
  std::vector<std::string> documents(100);
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  for (size_t id = 0; id < documents.size(); ++id) {
    auto& text = documents[id];
    text.resize(100);
    for (auto& c : text) {
      c = static_cast<char>('a' + random() % 8);
    }
    ASSERT_TRUE(builder.Begin(id, "v1").ok());
    for (char c : text) {
      ASSERT_TRUE(builder.Append(std::string_view(&c, 1)).ok());
    }
    ASSERT_TRUE(builder.Commit().ok());
  }
  auto index = builder.Finish();
  ASSERT_TRUE(index.ok());
  for (unsigned attempt = 0; attempt < 200; ++attempt) {
    const std::string query = documents[random() % documents.size()].substr(
        random() % 80, random() % 15 + 1);
    const auto candidates = index->Select(query);
    for (size_t id = 0; id < documents.size(); ++id) {
      if (documents[id].find(query) != std::string::npos) {
        EXPECT_TRUE(candidates.MayContain(id, "v1"));
      }
    }
  }
}

TEST(SearchTree, GlobalLimitsCancellationExistsAndProgress) {
  search::MemoryTree tree;
  for (unsigned i = 0; i < 100; ++i) {
    ASSERT_TRUE(
        tree.AddFile("root", std::to_string(i), "f" + std::to_string(i),
                     std::make_shared<const std::string>("match match\n"))
            .ok());
  }
  auto query =
      search::Query::Compile("match", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  auto pool = a11::BlockingPool::Create(size_t{3});
  ASSERT_TRUE(pool.ok());
  search::TreeOptions options;
  options.pool = &*pool;
  options.ordering = search::Ordering::kUnordered;
  options.max_pending_sources = 1;
  options.scan.max_matches = 7;
  auto limited = search::SearchTree(tree, *query, {}, options);
  EXPECT_EQ(limited.matches, 7);
  EXPECT_EQ(limited.stop, search::StopReason::kResultLimit);
  options.scan.mode = search::ResultMode::kExists;
  auto exists = search::SearchTree(tree, *query, {}, options);
  EXPECT_EQ(exists.matches, 1);
  options.scan.mode = search::ResultMode::kCount;
  limited = search::SearchTree(tree, *query, {}, options);
  EXPECT_EQ(limited.matches, 7);
  options.scan.max_matches = UINT64_MAX;
  options.max_total_bytes = 5;
  auto budget = search::SearchTree(tree, *query, {}, options);
  EXPECT_LE(budget.bytes_read, 5);
  EXPECT_EQ(budget.stop, search::StopReason::kByteBudget);
  options.max_total_bytes = UINT64_MAX;
  thread::PermanentEvent cancel;
  options.scan.control.cancel = &cancel;
  options.progress_interval = absl::ZeroDuration();
  unsigned notifications = 0;
  options.progress = [&](const search::TreeProgress& progress) {
    ++notifications;
    if (progress.bytes_read != 0 && !cancel.HasBeenNotified()) {
      cancel.Notify();
    }
    return absl::OkStatus();
  };
  auto cancelled = search::SearchTree(tree, *query, {}, options);
  EXPECT_TRUE(absl::IsCancelled(cancelled.status));
  EXPECT_GT(notifications, 0);
}

TEST(ThreadBlockingPool, BoundedQueueFifoAndLifetime) {
  auto pool = a11::BlockingPool::Create(size_t{1}, size_t{1});
  ASSERT_TRUE(pool.ok());
  thread::PermanentEvent entered, release;
  std::vector<int> order;
  ASSERT_TRUE(pool->TryPost([&] {
                    entered.Notify();
                    thread::Select({release.OnEvent()});
                    order.push_back(1);
                  })
                  .ok());
  thread::Select({entered.OnEvent()});
  ASSERT_TRUE(pool->TryPost([&] { order.push_back(2); }).ok());
  EXPECT_TRUE(absl::IsResourceExhausted(pool->TryPost([] {})));
  release.Notify();
  pool->WaitIdle();
  EXPECT_EQ(order, (std::vector<int>{1, 2}));
  EXPECT_FALSE(a11::BlockingPool::Create(size_t{0}).ok());
}

TEST(IoFile, PositionedVectoredMappingTransferAndSparseOffsets) {
  TempDirectory temp;
  auto file = io::File::Open((temp.path / "source").string(),
                             io::OpenMode::kCreateExclusive);
  ASSERT_TRUE(file.ok());
  const std::array<io::Bytes, 2> parts{"abc", "def"};
  ASSERT_EQ(*file->WriteV(parts), 6);
  std::array<char, 3> buffer{};
  ASSERT_EQ(*file->ReadAt(2, buffer), 3);
  EXPECT_EQ(std::string_view(buffer.data(), 3), "cde");
  auto mapping = io::MapImmutableFile(*file, 1, 4);
  ASSERT_TRUE(mapping.ok());
  ASSERT_TRUE(file->Close().ok());
  std::string mapped;
  absl::CopyCordToString(*mapping, &mapped);
  EXPECT_EQ(mapped, "bcde");
  mapping->Clear();
  auto source = io::File::Open((temp.path / "source").string());
  ASSERT_TRUE(source.ok());
  auto target = io::File::Open((temp.path / "target").string(),
                               io::OpenMode::kCreateExclusive);
  ASSERT_TRUE(target.ok());
  auto copied = io::CopyFileRange(*source, 1, *target, 2, 4);
  EXPECT_TRUE(copied.status.ok());
  EXPECT_EQ(copied.bytes_written, 4);
  std::array<char, 6> bytes{};
  ASSERT_EQ(*target->ReadAt(0, bytes), 6);
  EXPECT_EQ(std::string_view(bytes.data(), 6), std::string_view("\0\0bcde", 6));
  EXPECT_FALSE(io::CopyFileRange(*source, 0, *source, 1, 2).status.ok());
  const io::Offset sparse = io::Offset{1} << 33U;
  ASSERT_EQ(*target->WriteAt(sparse, "z"), 1);
  EXPECT_EQ(target->Stat()->size, sparse + 1);
  ASSERT_EQ(*target->ReadAt(sparse, buffer), 1);
  EXPECT_EQ(buffer[0], 'z');
  EXPECT_TRUE(absl::IsOutOfRange(target->ReadAt(UINT64_MAX, buffer).status()));
  auto memory = io::SharedMemory::Create(4096);
  ASSERT_TRUE(memory.ok());
  memory->bytes()[0] = 'x';
  auto moved = std::move(*memory);
  EXPECT_EQ(moved.bytes()[0], 'x');
  EXPECT_TRUE(memory->bytes().empty());
}

TEST(SearchFiles, HierarchicalIgnoreHiddenGlobAndChangedFile) {
  TempDirectory temp;
  temp.Write(".gitignore", "*.log\n!important.log\nignored/\n/root.txt\n");
  temp.Write("ok.cc", "needle\n");
  temp.Write("debug.log", "needle\n");
  temp.Write("important.log", "needle\n");
  temp.Write("ignored/file.cc", "needle\n");
  temp.Write(".hidden", "needle\n");
  temp.Write("root.txt", "needle\n");
  temp.Write("sub/root.txt", "needle\n");
  temp.Write("sub/.gitignore", "*.tmp\n");
  temp.Write("sub/x.tmp", "needle\n");
  auto query =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  std::vector<std::string> paths;
  auto result = search::SearchFiles(
      temp.path.string(), *query,
      [&](const search::TreeMatch& match) -> absl::StatusOr<bool> {
        paths.emplace_back(match.relative_path);
        return true;
      });
  EXPECT_TRUE(result.complete()) << result.status;
  std::sort(paths.begin(), paths.end());
  EXPECT_EQ(paths, (std::vector<std::string>{"important.log", "ok.cc",
                                             "sub/root.txt"}));
  search::FilesystemOptions options;
  options.include = {"**/*.cc"};
  EXPECT_EQ(
      search::SearchFiles(temp.path.string(), *query, {}, options).matches, 1);
  auto provider = search::NativeTree((temp.path / "ok.cc").string());
  ASSERT_TRUE(provider.ok());
  auto root = (*provider)->Root();
  ASSERT_TRUE(root.ok());
  auto content = (*provider)->OpenContent(*root);
  ASSERT_TRUE(content.ok());
  std::array<char, 3> buffer{};
  ASSERT_EQ(*(*content)->Read(buffer), 3);
  std::filesystem::resize_file(temp.path / "ok.cc", 0);
  EXPECT_TRUE(absl::IsAborted((*content)->Read(buffer).status()));
}

TEST(SearchFiles, ParallelSubtreesShareRulesAndDrainBoundedQueues) {
  TempDirectory temp;
  temp.Write(".gitignore", "*.log\nignored/\n");
  temp.Write("root.cc", "needle\n");
  temp.Write("ignored/.gitignore", "!keep.cc\n");
  temp.Write("ignored/keep.cc", "needle\n");
  for (int directory = 0; directory < 8; ++directory) {
    const auto prefix = "directory" + std::to_string(directory) + "/";
    temp.Write(prefix + ".gitignore", "!keep.log\n*.tmp\n");
    temp.Write(prefix + "keep.log", "needle\n");
    temp.Write(prefix + "skip.log", "needle\n");
    temp.Write(prefix + "skip.tmp", "needle\n");
    temp.Write(prefix + ".hidden", "needle\n");
    temp.Write(prefix + "child/.gitignore", "*.omit\n");
    temp.Write(prefix + "child/skip.omit", "needle\n");
    for (int file = 0; file < 8; ++file) {
      temp.Write(prefix + "child/file" + std::to_string(file) + ".cc",
                 "needle\n");
    }
  }
  auto query =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  auto pool = BlockingPool::Create(size_t{4});
  ASSERT_TRUE(pool.ok());
  for (size_t depth : {size_t{1}, size_t{2}, size_t{64}}) {
    std::vector<std::string> expected;
    search::FilesystemOptions serial;
    serial.execution.max_depth = depth;
    auto reference = search::SearchFiles(
        temp.path.string(), *query,
        [&](const search::TreeMatch& hit) -> absl::StatusOr<bool> {
          expected.emplace_back(hit.relative_path);
          return true;
        },
        serial);
    ASSERT_TRUE(reference.status.ok());
    std::sort(expected.begin(), expected.end());
    for (size_t pending : {size_t{1}, size_t{2}, size_t{32}}) {
      auto parallel = serial;
      parallel.execution.pool = &*pool;
      parallel.execution.ordering = search::Ordering::kUnordered;
      parallel.execution.max_pending_sources = pending;
      std::vector<std::string> actual;
      auto result = search::SearchFiles(
          temp.path.string(), *query,
          [&](const search::TreeMatch& hit) -> absl::StatusOr<bool> {
            actual.emplace_back(hit.relative_path);
            return true;
          },
          parallel);
      EXPECT_TRUE(result.status.ok()) << result.status;
      std::sort(actual.begin(), actual.end());
      EXPECT_EQ(actual, expected);
      EXPECT_EQ(result.matches, reference.matches);
      EXPECT_EQ(result.issues, reference.issues);
      EXPECT_EQ(result.discovered, reference.discovered);
      EXPECT_EQ(result.complete(), reference.complete());
    }
  }
  search::FilesystemOptions limited;
  limited.execution.pool = &*pool;
  limited.execution.ordering = search::Ordering::kUnordered;
  limited.execution.max_pending_sources = 1;
  limited.execution.scan.max_matches = 3;
  auto result = search::SearchFiles(temp.path.string(), *query, {}, limited);
  EXPECT_TRUE(result.status.ok()) << result.status;
  EXPECT_EQ(result.matches, 3);
  EXPECT_EQ(result.stop, search::StopReason::kResultLimit);
  limited.execution.scan.max_matches = 1000;
  size_t emitted = 0;
  result = search::SearchFiles(
      temp.path.string(), *query,
      [&](const search::TreeMatch&) -> absl::StatusOr<bool> {
        ++emitted;
        return false;
      },
      limited);
  EXPECT_EQ(emitted, 1);
  EXPECT_EQ(result.stop, search::StopReason::kVisitor);
  thread::PermanentEvent cancelled;
  limited.execution.scan.control.cancel = &cancelled;
  result = search::SearchFiles(
      temp.path.string(), *query,
      [&](const search::TreeMatch&) -> absl::StatusOr<bool> {
        if (!cancelled.HasBeenNotified()) {
          cancelled.Notify();
        }
        return true;
      },
      limited);
  EXPECT_TRUE(absl::IsCancelled(result.status)) << result.status;
  limited.execution.scan.control.cancel = nullptr;
  limited.execution.max_sources = 3;
  result = search::SearchFiles(temp.path.string(), *query, {}, limited);
  EXPECT_TRUE(absl::IsResourceExhausted(result.status));
  EXPECT_LE(result.discovered, 3);
}

TEST(IoBytes, ScalarSelectedDifferentialUnalignedAndTails) {
  std::mt19937 random(77);
  std::string data(65536 + 64, '\0');
  for (auto& byte : data) {
    byte = static_cast<char>(random() % 256);
  }
  for (size_t skip = 0; skip < 64; ++skip) {
    for (size_t length = 0; length < 256; ++length) {
      const std::string_view bytes(data.data() + skip, length);
      const char needle = static_cast<char>(length % 256);
      EXPECT_EQ(io::CountByte(bytes, needle),
                io::CountByte(bytes, needle, io::ByteBackend::kScalar));
    }
  }
  for (char byte : {'\0', '\n', 'x'}) {
    EXPECT_EQ(io::CountByte(data, byte),
              io::CountByte(data, byte, io::ByteBackend::kScalar));
  }
}

#if defined(__unix__) || defined(__APPLE__)
TEST(IoBytes, ProtectedPageTails) {
  const long native_page = ::sysconf(_SC_PAGESIZE);
  ASSERT_GT(native_page, 0);
  const size_t page = static_cast<size_t>(native_page);
  void* address =
      ::mmap(nullptr, page * 3, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(address, MAP_FAILED);
  auto owner = std::unique_ptr<void, std::function<void(void*)>>(
      address, [page](void* memory) { ::munmap(memory, page * 3); });
  char* middle = static_cast<char*>(address) + page;
  ASSERT_EQ(::mprotect(middle, page, PROT_READ | PROT_WRITE), 0);
  for (size_t i = 0; i < page; ++i) {
    middle[i] = static_cast<char>(i % 127);
  }
  for (size_t length = 0; length < 1024; ++length) {
    const std::string_view bytes(middle + page - length, length);
    EXPECT_EQ(io::CountByte(bytes, 'a'),
              io::CountByte(bytes, 'a', io::ByteBackend::kScalar));
    for (const auto needles :
         {std::string_view("z"), std::string_view("xy"),
          std::string_view("xyz"), std::string_view("wxyz")}) {
      EXPECT_EQ(io::FindAnyByte(bytes, needles), bytes.find_first_of(needles));
    }
    const auto original = std::string(bytes);
    auto writable = io::MutableBytes(middle + page - length, length);
    io::XorMask(writable, {'a', 'b', 'c', 'd'}, length);
    io::XorMask(writable, {'a', 'b', 'c', 'd'}, length);
    EXPECT_EQ(std::string_view(writable.data(), writable.size()), original);
    for (size_t distance : {size_t{0}, size_t{1}, size_t{17}}) {
      size_t reference = std::string_view::npos;
      for (size_t i = 0; distance < bytes.size() && i < bytes.size() - distance;
           ++i) {
        if (bytes[i] == 'a' && bytes[i + distance] == 'b') {
          reference = i;
          break;
        }
      }
      EXPECT_EQ(io::FindBytePair(bytes, 'a', 'b', distance), reference);
    }
    EXPECT_EQ(io::CountUtf8Codepoints(bytes),
              io::CountUtf8Codepoints(bytes, io::ByteBackend::kScalar));
    EXPECT_EQ(io::IsAsciiNoTabs(bytes),
              io::IsAsciiNoTabs(bytes, io::ByteBackend::kScalar));
    EXPECT_EQ(io::CommonPrefixLength(bytes, bytes), length);
    EXPECT_EQ(io::CommonSuffixLength(bytes, bytes), length);
  }
}

TEST(SearchFiles, SymlinksStayOutsideTraversal) {
  TempDirectory root, outside;
  root.Write("real.txt", "needle\n");
  outside.Write("private.txt", "needle\n");
  std::filesystem::create_directory_symlink(outside.path, root.path / "linked");
  std::filesystem::create_symlink(outside.path / "private.txt",
                                  root.path / "link.txt");
  auto query =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  EXPECT_EQ(search::SearchFiles(root.path.string(), *query).matches, 1);
  auto provider = search::NativeTree(root.path.string());
  ASSERT_TRUE(provider.ok());
  search::TreeEntry malicious{
      "linked/private.txt", "private.txt", search::EntryKind::kFile, {}, {}};
  EXPECT_FALSE((*provider)->OpenContent(malicious).ok());
  malicious.identity = "../private.txt";
  EXPECT_FALSE((*provider)->OpenContent(malicious).ok());
}
#endif

TEST(SearchQuery, PrefixPrefilterDifferentialRecordsAndCaptures) {
  std::mt19937 random(918);
  const std::array<std::string, 11> patterns{
      "needle",           "needle.*",   "needle.{0,4}x", "needle(foo|bar)",
      "(needle)([a-z]*)", "nee(d|f)le", "needle?",       "(?s)needle.*",
      "needle\\B",        "^needle$",   "needle|"};
  std::string text;
  for (unsigned i = 0; i < 1000; ++i) {
    text += random() % 5 == 0 ? "needlefoo needlex needle\n"
                              : "ordinary words and digits 123\n";
  }
  for (const auto& pattern : patterns) {
    auto accelerated = search::Query::Compile(pattern);
    ASSERT_TRUE(accelerated.ok());
    auto direct = search::Query::Compile(pattern, {.literal_prefilter = false});
    ASSERT_TRUE(direct.ok());
    std::vector<search::Range> first, second;
    auto a =
        search::Scan(text, *accelerated,
                     [&](const search::Event& event) -> absl::StatusOr<bool> {
                       first.push_back(event.match.range);
                       return true;
                     },
                     {.captures = true});
    auto b =
        search::Scan(text, *direct,
                     [&](const search::Event& event) -> absl::StatusOr<bool> {
                       second.push_back(event.match.range);
                       return true;
                     },
                     {.captures = true});
    EXPECT_TRUE(a.complete()) << pattern << ": " << a.status;
    EXPECT_TRUE(b.complete());
    EXPECT_EQ(first, second) << pattern;
    for (size_t chunk : {size_t{1}, size_t{17}, size_t{1024}}) {
      ShortSource source(text, chunk);
      auto streamed = search::Scan(
          source, *accelerated, {},
          {.mode = search::ResultMode::kCount, .buffer_bytes = 4096});
      EXPECT_EQ(streamed.matches, a.matches) << pattern;
    }
  }
}

class FailingTree final : public search::TreeProvider {
 public:
  search::MemoryTree memory;

  absl::StatusOr<search::TreeEntry> Root() override { return memory.Root(); }

  absl::StatusOr<std::unique_ptr<search::TreeCursor>> Children(
      const search::TreeEntry& entry) override {
    return memory.Children(entry);
  }

  absl::StatusOr<std::unique_ptr<io::Source>> OpenContent(
      const search::TreeEntry& entry) override {
    if (entry.identity == "bad") {
      return absl::UnavailableError("injected tree source failure");
    }
    return memory.OpenContent(entry);
  }
};

TEST(SearchTree, IncompleteSourcesPreserveOtherResultsAndIssueBoundary) {
  FailingTree tree;
  ASSERT_TRUE(tree.memory
                  .AddFile("root", "bad", "bad",
                           std::make_shared<const std::string>("needle"))
                  .ok());
  ASSERT_TRUE(tree.memory
                  .AddFile("root", "good", "good",
                           std::make_shared<const std::string>("needle"))
                  .ok());
  auto query = search::Query::Compile("needle");
  ASSERT_TRUE(query.ok());
  unsigned issues = 0;
  auto result = search::SearchTree(
      tree, *query, {}, {}, {}, [&](const search::Issue& issue) {
        ++issues;
        EXPECT_TRUE(absl::IsUnavailable(issue.status));
        return absl::OkStatus();
      });
  EXPECT_EQ(result.matches, 1);
  EXPECT_EQ(issues, 1);
  EXPECT_TRUE(result.incomplete);
  EXPECT_FALSE(result.complete());
  auto raised = search::SearchTree(tree, *query, {}, {}, {},
                                   [](const search::Issue&) -> absl::Status {
                                     throw std::runtime_error("issue callback");
                                   });
  EXPECT_TRUE(absl::IsUnknown(raised.status));
}
#if defined(__unix__) || defined(__APPLE__)
TEST(IoDescriptor, SequentialPipeOwnershipAndEof) {
  int descriptors[2]{};
  ASSERT_EQ(::pipe(descriptors), 0);
  auto input = io::DescriptorStream::Adopt(descriptors[0]);
  {
    auto output = io::DescriptorStream::Adopt(descriptors[1]);
    ASSERT_TRUE(io::WriteAll(output, "a\nb\n").ok());
  }
  unsigned records = 0;
  auto result =
      io::ForEachRecord(input, [&](const io::Record&) -> absl::StatusOr<bool> {
        ++records;
        return true;
      });
  EXPECT_TRUE(result.eof);
  EXPECT_TRUE(result.status.ok());
  EXPECT_EQ(records, 2);
}
#endif

TEST(SearchGlob, ClassesExcludeSeparators) {
  auto negated = search::Glob::Compile("f[!a]o");
  ASSERT_TRUE(negated.ok());
  EXPECT_TRUE(negated->Matches("fbo"));
  EXPECT_FALSE(negated->Matches("f/o"));
  auto range = search::Glob::Compile("f[.-0]o");
  ASSERT_TRUE(range.ok());
  EXPECT_TRUE(range->Matches("f.o"));
  EXPECT_TRUE(range->Matches("f0o"));
  EXPECT_FALSE(range->Matches("f/o"));
}

TEST(SearchFiles, ExplicitHiddenFileAndZeroLimit) {
  TempDirectory temp;
  temp.Write(".hidden", "needle\n");
  auto query = search::Query::Compile("needle");
  ASSERT_TRUE(query.ok());
  std::string path;
  auto result = search::SearchFiles(
      (temp.path / ".hidden").string(), *query,
      [&](const search::TreeMatch& match) -> absl::StatusOr<bool> {
        path = match.relative_path;
        return true;
      });
  EXPECT_TRUE(result.complete()) << result.status;
  EXPECT_EQ(result.matches, 1);
  EXPECT_EQ(path, ".hidden");
  search::FilesystemOptions options;
  options.execution.scan.max_matches = 0;
  auto empty = search::SearchFiles(temp.path.string(), *query, {}, options);
  EXPECT_EQ(empty.stop, search::StopReason::kResultLimit);
  EXPECT_EQ(empty.discovered, 0);
}

TEST(IoBufferBuilder, PreallocatePostallocateZeroCopyAndReadAllBuffer) {
  std::string expected;
  expected.reserve(200000);
  for (size_t i = 0; i < 200000; ++i) {
    expected.push_back(static_cast<char>('a' + (i % 26)));
  }

  io::BufferBuilder builder({.slab_bytes = 16 * 1024});
  size_t pos = 0;
  size_t step = 333;
  while (pos < expected.size()) {
    const size_t take = std::min(step, expected.size() - pos);
    auto span = builder.Preallocate(take, take * 2);
    ASSERT_TRUE(span.ok()) << span.status();
    ASSERT_GE(span->size(), take);
    std::memcpy(span->data(), expected.data() + pos, take);
    ASSERT_TRUE(builder.Postallocate(take).ok());
    pos += take;
    step = (step * 7 + 13) % 8192 + 1;
  }
  EXPECT_TRUE(absl::IsOutOfRange(builder.Postallocate(1)));
  const io::Buffer built = builder.Finish();
  EXPECT_TRUE(builder.empty());
  EXPECT_EQ(built.size(), expected.size());
  EXPECT_EQ(std::string(built), expected);

  // BufferSliceOrCopy returns zero-copy pointer into single Cord chunk, and
  // falls back to scratch only when crossing a chunk boundary.
  std::string scratch;
  auto view = io::SegmentedViewFromBuffer(built);
  ASSERT_TRUE(view.ok());
  EXPECT_EQ(view->size(), expected.size());
  ASSERT_GT(view->segments().size(), 1U);
  const size_t first_chunk_len = view->segments().front().size();
  auto in_chunk = io::BufferSliceOrCopy(built, 10, 100, &scratch);
  ASSERT_TRUE(in_chunk.ok());
  EXPECT_EQ(*in_chunk, expected.substr(10, 100));
  EXPECT_TRUE(scratch.empty());  // zero-copy!
  auto across =
      io::BufferSliceOrCopy(built, first_chunk_len - 12, 30, &scratch);
  ASSERT_TRUE(across.ok());
  EXPECT_EQ(*across, expected.substr(first_chunk_len - 12, 30));
  EXPECT_EQ(scratch.size(), 30U);

  // ReadAllBuffer streaming matches ReadAll with byte limits enforced.
  size_t cursor = 0;
  auto streamed = io::ReadAllBuffer(
      [&](std::span<char> dst) -> absl::StatusOr<size_t> {
        const size_t n = std::min<size_t>(
            {dst.size(), expected.size() - cursor, size_t{4099}});
        if (n > 0) {
          std::memcpy(dst.data(), expected.data() + cursor, n);
          cursor += n;
        }
        return n;
      },
      {.max_bytes = expected.size(), .block_bytes = 16 * 1024});
  ASSERT_TRUE(streamed.ok()) << streamed.status();
  EXPECT_EQ(std::string(*streamed), expected);

  cursor = 0;
  auto too_large = io::ReadAllBuffer(
      [&](std::span<char> dst) -> absl::StatusOr<size_t> {
        const size_t n = std::min<size_t>(dst.size(), expected.size() - cursor);
        if (n > 0) {
          std::memcpy(dst.data(), expected.data() + cursor, n);
          cursor += n;
        }
        return n;
      },
      {.max_bytes = 1000, .block_bytes = 4096});
  EXPECT_TRUE(absl::IsResourceExhausted(too_large.status()));
}

TEST(IoBufferExternal, ZeroCopyOwnershipRetainsBackingUntilCordDestroyed) {
  auto released = std::make_shared<std::atomic<bool>>(false);

  struct Tracker {
    std::shared_ptr<std::atomic<bool>> flag;
    std::unique_ptr<char[]> mem;

    Tracker(std::shared_ptr<std::atomic<bool>> f, std::unique_ptr<char[]> m)
        : flag(std::move(f)), mem(std::move(m)) {}

    Tracker(Tracker&&) noexcept = default;

    ~Tracker() {
      if (flag) {
        flag->store(true);
      }
    }
  };

  auto mem = std::make_unique_for_overwrite<char[]>(128);
  std::memset(mem.get(), 'Z', 128);
  const char* raw_ptr = mem.get();
  {
    io::Buffer buf = io::BufferFromExternal(io::Bytes(raw_ptr, 128),
                                            Tracker{released, std::move(mem)});
    ASSERT_EQ(buf.size(), 128U);
    auto flat = buf.TryFlat();
    ASSERT_TRUE(flat.has_value());
    EXPECT_EQ(flat->data(), raw_ptr);  // zero-copy!
    EXPECT_FALSE(released->load());
  }
  EXPECT_TRUE(released->load());
}

TEST(IoBytesSimd, DifferentialUtf8AsciiPrefixSuffixAndLongLine) {
  std::mt19937 rng(2026);
  std::string utf8_mix;
  for (int i = 0; i < 4000; ++i) {
    utf8_mix += "abc";
    utf8_mix += "\xD0\x9F\xD1\x80";  // 2 Cyrillic 2-byte chars
    utf8_mix += "\xE2\x82\xAC";      // 3-byte Euro
    utf8_mix += "\xF0\x9F\x9A\x80";  // 4-byte Rocket
  }
  for (size_t skip = 0; skip < 33; ++skip) {
    for (size_t len :
         {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{31}, size_t{63},
          size_t{64}, size_t{127}, size_t{128}, size_t{513}, size_t{2048}}) {
      const io::Bytes view(utf8_mix.data() + skip, len);
      EXPECT_EQ(io::CountUtf8Codepoints(view, io::ByteBackend::kAuto),
                io::CountUtf8Codepoints(view, io::ByteBackend::kScalar));
      EXPECT_EQ(io::IsAsciiNoTabs(view, io::ByteBackend::kAuto),
                io::IsAsciiNoTabs(view, io::ByteBackend::kScalar));
    }
  }
  std::string ascii(4096, 'x');
  EXPECT_TRUE(io::IsAsciiNoTabs(ascii, io::ByteBackend::kAuto));
  EXPECT_TRUE(io::IsAsciiNoTabs(ascii, io::ByteBackend::kScalar));
  for (size_t pos :
       {size_t{0}, size_t{7}, size_t{15}, size_t{64}, size_t{4095}}) {
    ascii[pos] = '\t';
    EXPECT_FALSE(io::IsAsciiNoTabs(ascii, io::ByteBackend::kAuto));
    EXPECT_FALSE(io::IsAsciiNoTabs(ascii, io::ByteBackend::kScalar));
    ascii[pos] = static_cast<char>(0x80);
    EXPECT_FALSE(io::IsAsciiNoTabs(ascii, io::ByteBackend::kAuto));
    EXPECT_FALSE(io::IsAsciiNoTabs(ascii, io::ByteBackend::kScalar));
    ascii[pos] = 'x';
  }
  std::string a(2048, 'k');
  std::string b = a;
  for (size_t mismatch :
       {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{63}, size_t{64},
        size_t{127}, size_t{128}, size_t{1023}, size_t{2047}}) {
    b[mismatch] = 'm';
    EXPECT_EQ(io::CommonPrefixLength(a, b, io::ByteBackend::kAuto), mismatch);
    EXPECT_EQ(io::CommonPrefixLength(a, b, io::ByteBackend::kScalar), mismatch);
    EXPECT_EQ(io::CommonSuffixLength(a, b, io::ByteBackend::kAuto),
              a.size() - 1 - mismatch);
    EXPECT_EQ(io::CommonSuffixLength(a, b, io::ByteBackend::kScalar),
              a.size() - 1 - mismatch);
    b[mismatch] = 'k';
  }
  io::Buffer chunked;
  chunked.Append(std::string(500, 'a'));
  chunked.Append(std::string(600, 'b'));
  EXPECT_TRUE(io::HasLineLongerThan(chunked, 1000));
  EXPECT_FALSE(io::HasLineLongerThan(chunked, 1100));
  chunked.Append("\n");
  chunked.Append(std::string(200, 'c'));
  EXPECT_TRUE(io::HasLineLongerThan(chunked, 1000));
  EXPECT_FALSE(io::HasLineLongerThan(chunked, 1100));
}

TEST(IoMonotonicArena, AlignmentGrowthBudgetAndReset) {
  io::MonotonicArena arena({.initial_slab_bytes = 512,
                            .max_slab_bytes = 4096,
                            .max_total_bytes = 8192});

  struct alignas(32) AlignedRecord {
    std::uint64_t a;
    std::uint64_t b;
  };

  for (int i = 0; i < 40; ++i) {
    auto rec = arena.Create<AlignedRecord>(AlignedRecord{
        static_cast<std::uint64_t>(i), static_cast<std::uint64_t>(i * 2)});
    ASSERT_TRUE(rec.ok()) << rec.status();
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(*rec) % 32U, 0U);
    EXPECT_EQ((*rec)->b, static_cast<std::uint64_t>(i * 2));
  }
  auto arr = arena.AllocateArray<std::uint32_t>(100);
  ASSERT_TRUE(arr.ok());
  EXPECT_EQ(arr->size(), 100U);
  EXPECT_GT(arena.used_bytes(), 0U);
  EXPECT_TRUE(absl::IsResourceExhausted(arena.Allocate(16384).status()));
  arena.Reset();
  EXPECT_EQ(arena.used_bytes(), 0U);
  EXPECT_EQ(arena.slab_count(), 1U);
  arena.Release();
  EXPECT_EQ(arena.allocated_bytes(), 0U);
  EXPECT_EQ(arena.slab_count(), 0U);
}

TEST(IoBufferSliceOrCopy, ShortSlicesInMultiChunkBufferDoNotDangle) {
  io::BufferBuilder builder({.slab_bytes = 4096});
  std::string expected;
  for (int i = 0; i < 200; ++i) {
    const std::string block = "    {\n      \"id\": \"item." +
                              std::to_string(i) +
                              "\",\n      \"v\": 1\n      }\n    },\n";
    builder.Append(block);
    expected.append(block);
  }
  const io::Buffer buffer = builder.Finish();
  ASSERT_FALSE(buffer.TryFlat().has_value());

  // Repeatedly take slices of length 1..32 (including <= 15 bytes, which
  // absl::Cord::Subcord would inline on the stack) and clobber the stack
  // between taking the slice and inspecting its contents.
  auto clobber_stack = []() __attribute__((noinline)) {
    volatile char junk[256];
    for (size_t i = 0; i < sizeof(junk); ++i) {
      junk[i] = static_cast<char>(0xA5);
    }
    return junk[0];
  };

  std::string scratch;
  for (size_t len = 1; len <= 32; ++len) {
    for (size_t offset = 0; offset + len <= expected.size(); offset += 97) {
      auto slice = io::BufferSliceOrCopy(buffer, offset, len, &scratch);
      ASSERT_TRUE(slice.ok()) << slice.status();
      (void)clobber_stack();
      EXPECT_EQ(*slice, std::string_view(expected).substr(offset, len))
          << "offset=" << offset << " len=" << len;
    }
  }
}
}  // namespace
}  // namespace a11
