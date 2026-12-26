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
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numeric>
#include <random>

#include <gtest/gtest.h>

#if defined(A11_TEST_HIGHWAY)
#include <hwy/targets.h>
#endif
#include "a11/io/atomic_file.h"
#include "a11/io/batch.h"
#include "a11/io/bytes.h"
#include "a11/io/cache.h"
#include "a11/io/native_transfer.h"
#include "a11/io/read_all.h"
#include "a11/io/read_buffer.h"
#include "a11/io/record_buffer.h"
#include "thread/fiber.h"
#include "thread/select.h"
#if defined(__unix__) || defined(__APPLE__)
#include <sys/socket.h>
#include <unistd.h>
#endif
#include "a11/search/index.h"
#include "a11/search/indexing.h"
#include "a11/search/keys.h"
#include "a11/search/scan.h"

namespace a11 {
namespace {
class SerializedSink final : public io::Sink {
 public:
  std::string bytes;

  absl::StatusOr<size_t> Write(io::Bytes input) override {
    const size_t n = std::min<size_t>(7, input.size());
    bytes.append(input.substr(0, n));
    return n;
  }
};

TEST(IoReadAll, ShortReadsHintsBoundsAndFailures) {
  const std::string input("one\0two\nthree", 13);
  for (size_t hint : {size_t{0}, size_t{3}, size_t{13}, size_t{40}}) {
    for (size_t step = 1; step < 17; ++step) {
      size_t offset = 0;
      auto read = [&](std::span<char> bytes) -> absl::StatusOr<size_t> {
        const auto n = std::min({bytes.size(), step, input.size() - offset});
        std::memcpy(bytes.data(), input.data() + offset, n);
        offset += n;
        return n;
      };
      auto result = io::ReadAll(
          read, {.max_bytes = 13, .expected_bytes = hint, .block_bytes = 7});
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ(*result, input);
      offset = 0;
      result = io::ReadAll(
          read, {.max_bytes = 12, .expected_bytes = hint, .block_bytes = 7});
      EXPECT_TRUE(absl::IsResourceExhausted(result.status()));
      EXPECT_EQ(offset, 13);
    }
  }
  EXPECT_TRUE(
      io::ReadAll([](std::span<char>) -> absl::StatusOr<size_t> { return 0; },
                  {.max_bytes = 0})
          .ok());
  auto failed = io::ReadAll([](std::span<char>) -> absl::StatusOr<size_t> {
    return absl::UnavailableError("source missing");
  });
  EXPECT_TRUE(absl::IsUnavailable(failed.status()));
  auto overread =
      io::ReadAll([](std::span<char> bytes) -> absl::StatusOr<size_t> {
        return bytes.size() + 1;
      });
  EXPECT_TRUE(absl::IsDataLoss(overread.status()));
}

TEST(IoReadBuffer, PrepareCommitReuseMoveAndRelease) {
  io::ReadBuffer buffer;
  auto writable = buffer.Prepare(16);
  std::memcpy(writable.data(), "sample", 6);
  ASSERT_TRUE(buffer.Commit(6).ok());
  EXPECT_EQ(buffer.bytes(), "sample");
  EXPECT_FALSE(buffer.Commit(17).ok());
  auto moved = std::move(buffer);
  EXPECT_EQ(buffer.capacity(), 0);
  EXPECT_TRUE(buffer.bytes().empty());
  EXPECT_EQ(moved.bytes(), "sample");
  const auto* allocation = moved.Prepare(4).data();
  EXPECT_EQ(allocation, writable.data());
  EXPECT_EQ(moved.capacity(), 16);
  EXPECT_TRUE(moved.bytes().empty());
  moved.Release();
  EXPECT_EQ(moved.capacity(), 0);
}

TEST(IoByteHelpers, AnyByteScalarAndSelectedAgreeOnArbitraryViews) {
  std::mt19937 random(1941);
  std::string storage(8192, '\0');
  for (auto& byte : storage) {
    byte = static_cast<char>(random());
  }
  for (size_t repeat = 0; repeat < 2000; ++repeat) {
    const auto start = static_cast<size_t>(random() % 64);
    const auto length =
        static_cast<size_t>(random() % (storage.size() - start));
    const std::string_view bytes(storage.data() + start, length);
    std::string needles;
    for (size_t n = random() % 9; n != 0; --n) {
      needles += static_cast<char>(random());
    }
    const auto expected = bytes.find_first_of(needles);
    EXPECT_EQ(io::FindAnyByte(bytes, needles), expected);
    EXPECT_EQ(io::FindAnyByte(bytes, needles, io::ByteBackend::kScalar),
              expected);
  }
}

TEST(IoByteHelpers, MaskOffsetsSegmentationAndAliases) {
  std::mt19937 random(772);
  const std::array<char, 4> key{'a', '\0', static_cast<char>(255), 'x'};
  for (size_t size = 0; size < 2048; ++size) {
    std::string initial(size + 3, 'z');
    for (char& c : initial) {
      c = static_cast<char>(random());
    }
    std::string expected = initial;
    for (size_t i = 1; i < size + 1; ++i) {
      expected[i] =
          static_cast<char>(static_cast<unsigned char>(expected[i]) ^
                            static_cast<unsigned char>(key[(i + 1) & 3U]));
    }
    auto bytes = initial;
    io::XorMask(io::MutableBytes(bytes.data() + 1, size), key, 2);
    EXPECT_EQ(bytes, expected);
    bytes = initial;
    size_t at = 0;
    while (at < size) {
      const size_t count = std::min<size_t>(size - at, 1 + random() % 27);
      io::XorMask(io::MutableBytes(bytes.data() + 1 + at, count), key, at + 2);
      at += count;
    }
    EXPECT_EQ(bytes, expected);
  }
  std::string bytes(500, 'a');
  bytes[100] = 'b';
  const auto original = bytes;
  ASSERT_TRUE(io::AppendPrefixed(bytes, std::string_view(bytes).substr(90, 20),
                                 std::string_view(bytes).substr(100, 300)));
  EXPECT_EQ(bytes,
            original + original.substr(90, 20) + original.substr(100, 300));
  EXPECT_TRUE(io::IsAscii(bytes));
  bytes.back() = static_cast<char>(128);
  EXPECT_FALSE(io::IsAscii(bytes));
}

TEST(IoByteHelpers, PrintableAsciiChecksEveryLaneAndExactTail) {
  for (size_t offset = 0; offset < 16; ++offset) {
    for (size_t length = 0; length < 32; ++length) {
      std::string storage(offset + length, '~');
      const auto view = std::string_view(storage).substr(offset, length);
      EXPECT_TRUE(io::IsPrintableAscii(view));
      for (size_t at = 0; at < length; ++at) {
        for (unsigned value = 0; value < 256; ++value) {
          storage[offset + at] = static_cast<char>(value);
          EXPECT_EQ(io::IsPrintableAscii(view), value >= 32 && value <= 126);
        }
        storage[offset + at] = '~';
      }
    }
  }
}

#if defined(A11_TEST_HIGHWAY)
TEST(IoByteHelpers, HighwayScalarTargetPreservesRepeatingMask) {
  hwy::SetSupportedTargetsForTest(HWY_SCALAR);
  std::string bytes(4099, 'x');
  io::XorMask(io::MutableBytes(bytes.data(), bytes.size()),
              {'a', 'b', 'c', 'd'});
  hwy::SetSupportedTargetsForTest(0);
  for (size_t i = 0; i < bytes.size(); ++i) {
    EXPECT_EQ(bytes[i], static_cast<char>('x' ^ ('a' + (i & 3U))));
  }
}
#endif

TEST(IoRecordBuffer, ArbitrarySegmentationLimitsAndBackpressure) {
  const std::string input = "one\n\nthree\nfour";
  for (size_t split = 0; split <= input.size(); ++split) {
    io::RecordBuffer framer(5);
    std::vector<std::string> lines;
    auto emit = [&](std::string_view line) {
      lines.emplace_back(line);
      return absl::OkStatus();
    };
    ASSERT_TRUE(
        framer.Feed(std::string_view(input).substr(0, split), emit).ok());
    ASSERT_TRUE(framer.Feed(std::string_view(input).substr(split), emit).ok());
    ASSERT_TRUE(framer.Flush(emit).ok());
    EXPECT_EQ(lines, (std::vector<std::string>{"one", "", "three", "four"}));
  }
  io::RecordBuffer bounded(3);
  auto discard = [](std::string_view) {
    return absl::OkStatus();
  };
  EXPECT_TRUE(absl::IsResourceExhausted(bounded.Feed("four\n", discard)));
  EXPECT_TRUE(absl::IsFailedPrecondition(bounded.Feed("x\n", discard)));
  bounded.Reset(true);
  EXPECT_TRUE(bounded.Feed("yes\n", discard).ok());
  auto reject = [](std::string_view) {
    return absl::UnavailableError("slow sink failed");
  };
  EXPECT_TRUE(absl::IsUnavailable(bounded.Feed("x\n", reject)));
}

TEST(IoRecordBuffer, ExplicitResetReleasesLargeRetainedCapacity) {
  io::RecordBuffer records;
  ASSERT_TRUE(records
                  .Feed(std::string(1024 * 1024, 'x'),
                        [](std::string_view) { return absl::OkStatus(); })
                  .ok());
  EXPECT_GE(records.retained_capacity(), 1024 * 1024);
  records.Reset(true);
  EXPECT_EQ(records.pending_bytes(), 0);
  EXPECT_LE(records.retained_capacity(), std::string{}.capacity());
}

TEST(SearchPersistence, RoundtripBoundsAndCorruption) {
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  for (auto id :
       {0ULL, 12ULL, std::numeric_limits<unsigned long long>::max()}) {
    ASSERT_TRUE(builder.Begin(id, "revision").ok());
    ASSERT_TRUE(builder.Append("needle and binary\0bytes").ok());
    ASSERT_TRUE(builder.Commit().ok());
  }
  auto snapshot = builder.Finish();
  ASSERT_TRUE(snapshot.ok());
  SerializedSink output;
  ASSERT_TRUE(snapshot->Write(output).ok());
  io::MemorySource input(output.bytes);
  auto copy = search::TrigramSnapshot::Read(input);
  ASSERT_TRUE(copy.ok()) << copy.status();
  EXPECT_EQ(copy->generation(), snapshot->generation());
  EXPECT_EQ(copy->posting_entries(), snapshot->posting_entries());
  EXPECT_EQ(copy->documents(), 3);
  auto selected = copy->Select("absent");
  EXPECT_FALSE(selected.MayContain(12, "revision"));
  EXPECT_TRUE(selected.MayContain(12, "new revision"));
  for (size_t n = 0; n < output.bytes.size(); ++n) {
    io::MemorySource truncated(std::string_view(output.bytes).substr(0, n));
    EXPECT_FALSE(search::TrigramSnapshot::Read(truncated).ok()) << n;
    std::string corrupt = output.bytes;
    corrupt[n] ^= 1;
    io::MemorySource changed(corrupt);
    EXPECT_FALSE(search::TrigramSnapshot::Read(changed).ok()) << n;
  }
  auto extra = output.bytes + "trailing";
  io::MemorySource trailing(extra);
  EXPECT_FALSE(search::TrigramSnapshot::Read(trailing).ok());
  io::MemorySource limited(output.bytes);
  EXPECT_FALSE(
      search::TrigramSnapshot::Read(limited, {.max_documents = 1}).ok());
  io::MemorySource byte_limited(output.bytes);
  EXPECT_FALSE(
      search::TrigramSnapshot::Read(byte_limited, {.max_bytes = 10}).ok());
  thread::PermanentEvent cancel;
  cancel.Notify();
  SerializedSink cancelled;
  EXPECT_TRUE(
      absl::IsCancelled(snapshot->Write(cancelled, {.cancel = &cancel})));
}

TEST(IoFile, ClosedOperationsReturnStatuses) {
  io::File closed;
  std::array<char, 8> bytes{};
  const std::array<io::MutableBytes, 1> destinations{io::MutableBytes(bytes)};
  const std::array<io::Bytes, 1> sources{"x"};
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.Stat().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.Sync()));
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.Read(bytes).status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.ReadAt(0, bytes).status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.Write("x").status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.WriteAt(0, "x").status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.ReadV(destinations).status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(closed.WriteV(sources).status()));
  EXPECT_TRUE(closed.Close().ok());
}

TEST(IoAtomicFile, ReplaceAndAbandon) {
  auto directory = std::filesystem::temp_directory_path() /
                   ("a11-atomic-" + std::to_string(std::random_device{}()));
  ASSERT_TRUE(std::filesystem::create_directory(directory));
  const auto path = (directory / "index").string();
  {
    std::ofstream original(path);
    original << "old";
  }
  {
    auto temporary = io::AtomicFile::Create(path);
    ASSERT_TRUE(temporary.ok());
    ASSERT_TRUE(io::WriteAll(*temporary, "abandoned").ok());
  }
  {
    std::ifstream file(path);
    std::string value;
    file >> value;
    EXPECT_EQ(value, "old");
  }
  {
    auto temporary = io::AtomicFile::Create(path);
    ASSERT_TRUE(temporary.ok());
    ASSERT_TRUE(io::WriteAll(*temporary, "replacement").ok());
    ASSERT_TRUE(temporary->Commit().ok());
    EXPECT_FALSE(temporary->Commit().ok());
  }
  {
    std::ifstream file(path);
    std::string value;
    file >> value;
    EXPECT_EQ(value, "replacement");
  }
  std::vector<std::string> names;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    names.push_back(entry.path().filename().string());
  }
  EXPECT_EQ(names, (std::vector<std::string>{"index"}));
  std::filesystem::remove_all(directory);
}

TEST(IoBatch, BoundedPortableNativeAndCancellation) {
  auto directory = std::filesystem::temp_directory_path() /
                   ("a11-batch-" + std::to_string(std::random_device{}()));
  ASSERT_TRUE(std::filesystem::create_directory(directory));
  const auto path = (directory / "file").string();
  {
    std::ofstream output(path);
    output << std::string(8192, 'x');
  }
  auto file = io::File::Open(path, io::OpenMode::kReadWrite);
  ASSERT_TRUE(file.ok());
  std::vector<std::string> buffers(100, std::string(80, ' '));
  std::vector<io::FileRequest> requests;
  for (size_t i = 0; i < buffers.size(); ++i) {
    requests.push_back(
        {&*file, i * 80,
         io::MutableBytes(buffers[i].data(), buffers[i].size())});
  }
  auto pool = BlockingPool::Create(size_t{3});
  ASSERT_TRUE(pool.ok());
  for (auto backend : {io::BatchBackend::kPortable, io::BatchBackend::kAuto}) {
    std::vector<size_t> observed;
    auto result = io::ExecuteFileBatch(
        requests,
        [&](const io::FileCompletion& event) {
          EXPECT_TRUE(event.status.ok()) << event.status;
          EXPECT_EQ(event.bytes, 80);
          observed.push_back(event.request);
          return absl::OkStatus();
        },
        {.max_inflight = 3, .backend = backend, .pool = &*pool});
    ASSERT_TRUE(result.status.ok()) << result.status;
    EXPECT_EQ(result.completed, requests.size());
    EXPECT_EQ(result.failed, 0);
    std::sort(observed.begin(), observed.end());
    for (size_t i = 0; i < buffers.size(); ++i) {
      EXPECT_EQ(observed[i], i);
      EXPECT_EQ(buffers[i], std::string(80, 'x'));
    }
    thread::PermanentEvent cancel;
    size_t callbacks = 0;
    auto cancelled = io::ExecuteFileBatch(requests,
                                          [&](const io::FileCompletion&) {
                                            if (++callbacks == 1) {
                                              cancel.Notify();
                                            }
                                            return absl::OkStatus();
                                          },
                                          {.control = {.cancel = &cancel},
                                           .max_inflight = 3,
                                           .backend = backend,
                                           .pool = &*pool});
    EXPECT_TRUE(absl::IsCancelled(cancelled.status));
    EXPECT_EQ(callbacks, cancelled.completed);
    EXPECT_EQ(cancelled.submitted, cancelled.completed);
    EXPECT_LE(cancelled.submitted, 3);
  }
  auto invalid = requests;
  invalid.front().offset = std::numeric_limits<io::Offset>::max();
  EXPECT_FALSE(io::ExecuteFileBatch(invalid).status.ok());
  file->Close().IgnoreError();
  std::filesystem::remove_all(directory);
}

TEST(IoBatch, FiberYieldsAndDrainsOnCancellation) {
  auto pool = BlockingPool::Create(size_t{1});
  ASSERT_TRUE(pool.ok());
  thread::PermanentEvent entered, release, finished;
  ASSERT_TRUE(pool->TryPost([&] {
                    entered.Notify();
                    thread::Select({release.OnEvent()});
                  })
                  .ok());
  thread::Select({entered.OnEvent()});
  io::BatchResult result;
  auto fiber = thread::NewTree({.name = "file-batch-wait"}, [&] {
    result = io::ExecuteFileBatch({}, {}, {.pool = &*pool});
    finished.Notify();
  });
  auto peer = thread::NewTree({}, [&] { release.Notify(); });
  peer->Join();
  fiber->Join();
  EXPECT_TRUE(result.status.ok());
  EXPECT_TRUE(finished.HasBeenNotified());
}

TEST(IoCache, RetentionEvictionAndInvalidation) {
  const std::string contents = "abcdefghijklmnop";
  io::MemorySource source(contents);
  auto cache = io::RangeCache::Create(
      source, io::RangeCacheOptions{.page_bytes = 4, .pages = 2});
  ASSERT_TRUE(cache.ok());
  auto retained = cache->Window(1);
  ASSERT_TRUE(retained.ok());
  EXPECT_EQ(std::string(*retained), "bcd");
  char bytes[10]{};
  EXPECT_EQ(*cache->ReadAt(3, bytes), 10);
  EXPECT_EQ(std::string_view(bytes, 10), "defghijklm");
  EXPECT_GT(cache->statistics().misses, 2);
  cache->Invalidate();
  EXPECT_EQ(std::string(*retained), "bcd");
  EXPECT_EQ(*cache->ReadAt(16, bytes), 0);
  EXPECT_FALSE(
      cache->ReadAt(std::numeric_limits<io::Offset>::max(), bytes).ok());
}

TEST(SearchLiteral, LongRecordStreamingAndChunkBoundaries) {
  std::string pattern(300, 'x');
  pattern.back() = 'z';
  std::string text(17000000, 'x');
  text += "z\nneedle\n";
  auto query =
      search::Query::Compile(pattern, {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  io::MemorySource source(text);
  auto result = search::Scan(source, *query, {},
                             {.mode = search::ResultMode::kCount,
                              .buffer_bytes = 37,
                              .max_record_bytes = 8});
  ASSERT_TRUE(result.complete()) << result.status;
  EXPECT_EQ(result.matches, 1);
  const std::string segmented = "xneedle\nneedleneedle\n";
  auto short_query =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(short_query.ok());
  for (size_t size = 1; size < 12; ++size) {
    io::MemorySource input(segmented);
    std::vector<io::Offset> lines;
    auto streamed =
        search::Scan(input, *short_query,
                     [&](const search::Event& event) -> absl::StatusOr<bool> {
                       lines.push_back(*event.line);
                       return true;
                     },
                     {.buffer_bytes = size, .max_record_bytes = 1});
    EXPECT_TRUE(streamed.complete()) << streamed.status;
    EXPECT_EQ(lines, (std::vector<io::Offset>{1, 2, 2}));
  }
}

TEST(SearchLiteral, AdaptiveLongNeedlesAndChangingReadSizes) {
  std::mt19937 random(143);
  for (size_t attempt = 0; attempt < 64; ++attempt) {
    std::string text(16384, 'a');
    for (auto& byte : text) {
      byte = static_cast<char>('a' + random() % 4);
    }
    const auto length = static_cast<size_t>(33 + random() % 4064);
    const auto pattern = text.substr(5000, length);
    search::Literal matcher(pattern);
    for (size_t start : {size_t{0}, size_t{67}, size_t{12000}, size_t{17000}}) {
      const auto expected = text.find(pattern, start);
      const auto actual = matcher.Find(text, start);
      ASSERT_EQ(actual.has_value(), expected != std::string::npos);
      if (actual) {
        EXPECT_EQ(actual->offset, expected);
      }
    }
  }
  std::string dense(131072, 'z'), difficult(3072, 'z');
  difficult[difficult.size() / 2] = 'a';
  dense.replace(100000, difficult.size(), difficult);
  const auto dense_match = search::Literal(difficult).Find(dense);
  ASSERT_TRUE(dense_match.has_value());
  EXPECT_EQ(dense_match->offset, dense.find(difficult));

  class ChangingSource final : public io::Source {
   public:
    explicit ChangingSource(const std::string& bytes) : bytes_(bytes) {}

    absl::StatusOr<size_t> Read(io::MutableBytes destination) override {
      const auto size = std::min({destination.size(), bytes_.size() - at_,
                                  at_ == 0 ? size_t{65536} : size_t{17}});
      if (size != 0) {
        std::memcpy(destination.data(), bytes_.data() + at_, size);
        at_ += size;
      }
      return size;
    }

   private:
    const std::string& bytes_;
    size_t at_ = 0;
  };

  std::string needle(300, 'a');
  needle.back() = 'b';
  const std::string input = std::string(65500, 'x') + needle + '\n' + needle;
  ChangingSource source(input);
  auto query =
      search::Query::Compile(needle, {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  std::vector<search::Range> found;
  std::vector<io::Offset> lines;
  const auto result = search::Scan(
      source, *query, [&](const search::Event& event) -> absl::StatusOr<bool> {
        found.push_back(event.match.range);
        lines.push_back(*event.line);
        return true;
      });
  ASSERT_TRUE(result.complete()) << result.status;
  EXPECT_EQ(found, (std::vector<search::Range>{{65500, 300}, {65801, 300}}));
  EXPECT_EQ(lines, (std::vector<io::Offset>{1, 2}));
}

TEST(SearchWorkerScratch, FileBoundariesAndFailedRecordsRemainIndependent) {
  search::MemoryTree tree;
  ASSERT_TRUE(
      tree.AddFile("root", "a", "a", std::make_shared<const std::string>("nee"))
          .ok());
  ASSERT_TRUE(
      tree.AddFile("root", "b", "b", std::make_shared<const std::string>("dle"))
          .ok());
  ASSERT_TRUE(tree.AddFile("root", "c", "c",
                           std::make_shared<const std::string>("needle"))
                  .ok());
  auto pool = BlockingPool::Create(size_t{2});
  ASSERT_TRUE(pool.ok());
  for (bool parallel : {false, true}) {
    for (auto kind :
         {search::PatternKind::kLiteral, search::PatternKind::kRegex}) {
      auto query = search::Query::Compile("needle", {.kind = kind});
      ASSERT_TRUE(query.ok());
      search::TreeOptions options;
      options.scan.mode = search::ResultMode::kCount;
      options.scan.buffer_bytes = 4;
      if (parallel) {
        options.pool = &*pool;
        options.ordering = search::Ordering::kUnordered;
      }
      for (int repeat = 0; repeat < 3; ++repeat) {
        const auto result = search::SearchTree(tree, *query, {}, options);
        EXPECT_TRUE(result.complete()) << result.status;
        EXPECT_EQ(result.matches, 1);
      }
    }
  }
  search::MemoryTree failures;
  ASSERT_TRUE(failures
                  .AddFile("root", "long", "long",
                           std::make_shared<const std::string>(32, 'x'))
                  .ok());
  ASSERT_TRUE(failures
                  .AddFile("root", "hit", "hit",
                           std::make_shared<const std::string>("needle"))
                  .ok());
  auto regex = search::Query::Compile("needle");
  ASSERT_TRUE(regex.ok());
  search::TreeOptions bounded;
  bounded.scan.mode = search::ResultMode::kCount;
  bounded.scan.buffer_bytes = 4;
  bounded.scan.max_record_bytes = 8;
  const auto result = search::SearchTree(failures, *regex, {}, bounded);
  EXPECT_TRUE(result.status.ok());
  EXPECT_TRUE(result.incomplete);
  EXPECT_EQ(result.issues, 1);
  EXPECT_EQ(result.matches, 1);
}

TEST(SearchRegexPrefilter, RequiredAlternativesUnicodeAndContextDifferential) {
  const std::vector<std::string> patterns{".*needle[0-9]+",
                                          "(?:alpha|gamma).*needle[0-9]+",
                                          "(?:alpha.*needle|gamma.*suffix)",
                                          "(?:alpha.*needle|gamma.*suffix)?",
                                          "^.*needle$",
                                          "(?i:alpha).*needle",
                                          "(?i:k).*needle",
                                          "(?i:s).*needle",
                                          "(?i:\\x{3a3}).*needle",
                                          "(?i:kabc).*x",
                                          "(?i:sabc).*x",
                                          "(?i:\\x{3a3}abc).*x",
                                          "\\b.*needle\\b",
                                          "(?:alpha.*needle|.)",
                                          "[^x]*needle.*suffix"};
  std::string input = "noise\nalpha--needle123--suffix\ngamma suffix\n";
  input += "ALPHA needle\nK needle\nk needle\n\xe2\x84\xaa needle\n";
  input += "S needle\n\xc5\xbf needle\n\xce\xa3 needle\n";
  input += "\xcf\x83 needle\n\xcf\x82 needle\n";
  input +=
      "Kabc--x\n\xe2\x84\xaa"
      "abc--x\n";
  input +=
      "Sabc--x\n\xc5\xbf"
      "abc--x\n";
  input +=
      "\xce\xa3"
      "abc--x\n\xcf\x83"
      "abc--x\n\xcf\x82"
      "abc--x\n";
  input.append("bad\xff\0needle\n", 12);
  for (auto encoding : {search::Encoding::kUtf8, search::Encoding::kBytes}) {
    for (const auto& pattern : patterns) {
      if (encoding == search::Encoding::kBytes &&
          pattern.find("3a3") != std::string::npos) {
        continue;
      }
      auto direct = search::Query::Compile(
          pattern, {.encoding = encoding, .literal_prefilter = false});
      auto filtered = search::Query::Compile(
          pattern, {.encoding = encoding, .literal_prefilter = true});
      ASSERT_TRUE(direct.ok()) << pattern;
      ASSERT_TRUE(filtered.ok()) << pattern;
      using Row =
          std::pair<search::Range, std::vector<std::optional<search::Range>>>;
      std::vector<Row> reference;
      auto collect = [&](const search::Event& event) -> absl::StatusOr<bool> {
        reference.push_back({event.match.range, event.match.captures});
        return true;
      };
      search::ScanOptions options;
      options.binary = search::BinaryMode::kSearch;
      options.captures = true;
      auto expected = search::Scan(input, *direct, collect, options);
      ASSERT_TRUE(expected.complete()) << expected.status;
      for (size_t chunk : {size_t{1}, size_t{3}, size_t{31}, size_t{65536}}) {
        std::vector<Row> rows;
        io::MemorySource source(input);
        options.buffer_bytes = chunk;
        const auto actual = search::Scan(
            source, *filtered,
            [&](const search::Event& event) -> absl::StatusOr<bool> {
              rows.push_back({event.match.range, event.match.captures});
              return true;
            },
            options);
        EXPECT_TRUE(actual.complete()) << actual.status;
        EXPECT_EQ(rows, reference) << pattern << ": " << chunk;
        EXPECT_EQ(actual.matches, expected.matches);
      }
    }
  }
}

TEST(SearchMultipleLiterals, PreparedByteFiltersPreserveOrderedMatches) {
  const std::vector<std::vector<std::string>> sets{
      {"atlas1000", "bravo1001", "cider1002", "delta1003"},
      {"ab", "a", "b"},
      {"a", "ab", "b"},
      {"", "ab"},
      {"\xce\xa3x", "\xcf\x83y"},
      {"a\nb", "bravo"},
      {std::string("n\0x", 3), "other"}};
  std::string input = "noise atlas1000 bravo1001 cider1002 delta1003\nabab\n";
  input += "\xce\xa3x \xcf\x83y\na\nb\nbravo\n";
  input.append("n\0x other\n", 10);
  for (const auto& patterns : sets) {
    for (auto mode :
         {search::CaseMode::kSensitive, search::CaseMode::kInsensitive}) {
      auto direct = search::Query::Compile(
          patterns, {.kind = search::PatternKind::kLiteral,
                     .case_mode = mode,
                     .literal_prefilter = false});
      auto prepared = search::Query::Compile(
          patterns, {.kind = search::PatternKind::kLiteral,
                     .case_mode = mode,
                     .literal_prefilter = true});
      ASSERT_TRUE(direct.ok());
      ASSERT_TRUE(prepared.ok());
      std::vector<search::Range> expected;
      search::ScanOptions options;
      options.binary = search::BinaryMode::kSearch;
      auto reference = search::Scan(
          input, *direct,
          [&](const search::Event& event) -> absl::StatusOr<bool> {
            expected.push_back(event.match.range);
            return true;
          },
          options);
      ASSERT_TRUE(reference.complete()) << reference.status;
      for (size_t chunk : {size_t{1}, size_t{17}, size_t{65536}}) {
        std::vector<search::Range> actual;
        io::MemorySource source(input);
        options.buffer_bytes = chunk;
        auto result = search::Scan(
            source, *prepared,
            [&](const search::Event& event) -> absl::StatusOr<bool> {
              actual.push_back(event.match.range);
              return true;
            },
            options);
        EXPECT_TRUE(result.complete()) << result.status;
        EXPECT_EQ(actual, expected);
      }
    }
  }
}

#if defined(__unix__) || defined(__APPLE__)
TEST(IoTransfer, CloneSocketTransferAndBrokenPipe) {
  auto directory =
      std::filesystem::temp_directory_path() /
      ("a11-native-transfer-" + std::to_string(std::random_device{}()));
  ASSERT_TRUE(std::filesystem::create_directory(directory));
  const auto source = (directory / "source").string(),
             destination = (directory / "target").string();
  {
    std::ofstream file(source);
    file << "abcdefghij";
  }
  ASSERT_TRUE(io::CopyNewFile(source, destination).ok());
  EXPECT_TRUE(absl::IsAlreadyExists(io::CopyNewFile(source, destination)));
  auto file = io::File::Open(destination);
  ASSERT_TRUE(file.ok());
  int pair[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
  auto sent =
      io::SendFileToSocket(*file, 2, static_cast<std::uintptr_t>(pair[0]), 5);
  ASSERT_TRUE(sent.status.ok()) << sent.status;
  EXPECT_EQ(sent.bytes_written, 5);
  char bytes[5];
  ASSERT_EQ(::read(pair[1], bytes, 5), 5);
  EXPECT_EQ(std::string_view(bytes, 5), "cdefg");
  ::close(pair[1]);
  auto broken =
      io::SendFileToSocket(*file, 0, static_cast<std::uintptr_t>(pair[0]), 5);
  EXPECT_FALSE(broken.status.ok());
  ::close(pair[0]);
  int pipe[2];
  ASSERT_EQ(::pipe(pipe), 0);
  ::close(pipe[0]);
  auto writer = io::DescriptorStream::Adopt(pipe[1]);
  EXPECT_FALSE(writer.Write("broken").ok());
  file->Close().IgnoreError();
  std::filesystem::remove_all(directory);
}
#endif

TEST(IoMemory, ExportImportLifetimeAndAliases) {
  auto original = io::SharedMemory::Create(4096);
  ASSERT_TRUE(original.ok()) << original.status();
  original->bytes()[123] = 'x';
  auto exported = original->Export();
  ASSERT_TRUE(exported.ok()) << exported.status();
  auto duplicate = exported->Duplicate();
  ASSERT_TRUE(duplicate.ok());
  auto imported = io::SharedMemory::Import(std::move(*exported));
  ASSERT_TRUE(imported.ok()) << imported.status();
  EXPECT_EQ(imported->bytes()[123], 'x');
  imported->bytes()[123] = 'y';
  EXPECT_EQ(original->bytes()[123], 'y');
  original = io::SharedMemory{};
  EXPECT_EQ(imported->bytes()[123], 'y');
  auto second = io::SharedMemory::Import(std::move(*duplicate));
  ASSERT_TRUE(second.ok());
  EXPECT_EQ(second->bytes()[123], 'y');
}

TEST(IoControl, ParentsAndCycles) {
  thread::PermanentEvent stop;
  io::Control parent{.cancel = &stop};
  io::Control child{.parent = &parent};
  ASSERT_TRUE(child.Check().ok());
  stop.Notify();
  EXPECT_TRUE(absl::IsCancelled(child.Check()));
  io::Control expired{.deadline = absl::InfinitePast()};
  io::Control deadline{.parent = &expired};
  EXPECT_TRUE(absl::IsDeadlineExceeded(deadline.Check()));
  io::Control cycle;
  cycle.parent = &cycle;
  EXPECT_TRUE(absl::IsInvalidArgument(cycle.Check()));
}

TEST(SearchContext, OverlappingGroupsAndRetentionBounds) {
  auto query =
      search::Query::Compile("hit", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  std::vector<std::string> lines;
  std::vector<bool> matched, groups;
  search::ScanOptions options;
  options.buffer_bytes = 3;
  options.context.before = 1;
  options.context.after = 2;
  options.context.visit =
      [&](const search::ContextLine& line) -> absl::StatusOr<bool> {
    lines.emplace_back(line.record.bytes);
    matched.push_back(line.matched);
    groups.push_back(line.group_start);
    return true;
  };
  const std::string text =
      "before\nhit\nshared\nhit "
      "again\nafter1\nafter2\nskip\nskip2\nbefore2\nhit last\n";
  io::MemorySource source(text);
  auto result = search::Scan(source, *query, {}, options);
  EXPECT_TRUE(result.complete()) << result.status;
  EXPECT_EQ(result.matches, 3);
  EXPECT_EQ(lines, (std::vector<std::string>{"before", "hit", "shared",
                                             "hit again", "after1", "after2",
                                             "before2", "hit last"}));
  EXPECT_EQ(matched, (std::vector<bool>{false, true, false, true, false, false,
                                        false, true}));
  EXPECT_EQ(groups, (std::vector<bool>{true, false, false, false, false, false,
                                       true, false}));
  EXPECT_EQ(result.context_lines_emitted, 8);
  lines.clear();
  options.mode = search::ResultMode::kCount;
  io::MemorySource counted(text);
  EXPECT_EQ(search::Scan(counted, *query, {}, options).matches, 3);
  EXPECT_TRUE(lines.empty());
  options.mode = search::ResultMode::kMatches;
  options.context.max_retained_bytes = 2;
  io::MemorySource bounded(text);
  EXPECT_TRUE(absl::IsResourceExhausted(
      search::Scan(bounded, *query, {}, options).status));
}

TEST(SearchGlob, NamedPosixClasses) {
  auto glob =
      search::Glob::Compile("**/file[[:digit:]][[:upper:]].[[:lower:]]");
  ASSERT_TRUE(glob.ok()) << glob.status();
  EXPECT_TRUE(glob->Matches("sub/file7A.c"));
  EXPECT_FALSE(glob->Matches("sub/fileaA.c"));
  auto punctuation = search::Glob::Compile("[[:punct:]]");
  ASSERT_TRUE(punctuation.ok());
  EXPECT_TRUE(punctuation->Matches("-"));
  EXPECT_FALSE(punctuation->Matches("/"));
  EXPECT_FALSE(search::Glob::Compile("[[:bogus:]]").ok());
}

TEST(SearchIndexPrefab, ByteStreamsTransactionsAndObservedCoverage) {
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  auto first =
      search::IndexSource(std::string_view("prefix needle"), builder,
                          {7, "v1", search::IndexCoverage::kImmutable});
  ASSERT_TRUE(first.complete()) << first.status;
  io::MemorySource replacement("absent");
  search::IndexSourceOptions limited;
  limited.input.max_bytes = 3;
  auto partial = search::IndexSource(
      replacement, builder, {7, "v2", search::IndexCoverage::kImmutable},
      limited);
  EXPECT_EQ(partial.stop, search::StopReason::kByteBudget);
  EXPECT_FALSE(partial.indexed);
  auto before = builder.Finish();
  ASSERT_TRUE(before.ok());
  EXPECT_TRUE(before->Select("needle").MayContain(7, "v1"));
  EXPECT_FALSE(before->Select("absent").MayContain(7, "v1"));
  io::MemorySource observed("other content");
  search::IndexSourceOptions chunks;
  chunks.input.buffer_bytes = 1;
  ASSERT_TRUE(search::IndexSource(observed, builder,
                                  {7, "", search::IndexCoverage::kObserved},
                                  chunks)
                  .complete());
  auto after = builder.Finish();
  ASSERT_TRUE(after.ok());
  EXPECT_EQ(after->coverage(7), search::IndexCoverage::kObserved);
  EXPECT_TRUE(after->Select("needle").MayContain(7, "v1"));
  SerializedSink serialized;
  ASSERT_TRUE(after->Write(serialized).ok());
  io::MemorySource input(serialized.bytes);
  auto loaded = search::TrigramSnapshot::Read(input);
  ASSERT_TRUE(loaded.ok()) << loaded.status();
  EXPECT_EQ(loaded->coverage(7), search::IndexCoverage::kObserved);
  EXPECT_TRUE(loaded->Select("absent").MayContain(7, ""));
}

TEST(SearchIndexPrefab, ParallelTreesUpdatesRemovalAndBudgets) {
  search::MemoryTree tree;
  ASSERT_TRUE(tree.AddFile("root", "one", "one",
                           std::make_shared<const std::string>("needle alpha"),
                           10, "v1")
                  .ok());
  ASSERT_TRUE(tree.AddFile("root", "two", "two",
                           std::make_shared<const std::string>("ordinary"), 20,
                           "v1")
                  .ok());
  ASSERT_TRUE(tree.AddFile("root", "three", "three",
                           std::make_shared<const std::string>("needle beta"),
                           30, "v1")
                  .ok());
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  ASSERT_TRUE(
      search::IndexSource(std::string_view("stale"), builder,
                          {99, "old", search::IndexCoverage::kImmutable})
          .complete());
  const std::vector<search::DocumentId> previous{99};
  auto pool = BlockingPool::Create(size_t{2});
  ASSERT_TRUE(pool.ok());
  search::IndexTreeOptions options;
  options.pool = &*pool;
  options.max_pending_sources = 1;
  options.input.buffer_bytes = 2;
  options.previous_documents = previous;
  std::vector<search::DocumentId> finished;
  options.completed = [&](const search::IndexedEntry& entry) {
    finished.push_back(entry.document.id);
    return absl::OkStatus();
  };
  auto indexed = search::IndexTree(tree, builder, options);
  ASSERT_TRUE(indexed.complete()) << indexed.status;
  EXPECT_EQ(indexed.progress.indexed, 3);
  EXPECT_EQ(indexed.progress.completed, 3);
  EXPECT_EQ(finished.size(), 3);
  auto snapshot = builder.Finish();
  ASSERT_TRUE(snapshot.ok());
  EXPECT_EQ(snapshot->document_ids(),
            (std::vector<search::DocumentId>{10, 20, 30}));
  EXPECT_FALSE(snapshot->Select("needle").MayContain(20, "v1"));
  auto reused_result = search::TrigramBuilder::Create(*snapshot);
  ASSERT_TRUE(reused_result.ok()) << reused_result.status();
  auto& reused = *reused_result;
  options.completed = {};
  options.max_total_bytes = 0;
  const auto repeated = search::IndexTree(tree, reused, options);
  EXPECT_TRUE(repeated.complete()) << repeated.status;
  EXPECT_EQ(repeated.progress.reused, 3);
  EXPECT_EQ(repeated.progress.indexed, 0);
  EXPECT_EQ(repeated.progress.bytes_read, 0);
  auto bounded_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(bounded_result.ok()) << bounded_result.status();
  auto& bounded = *bounded_result;
  options.completed = {};
  options.max_total_bytes = 5;
  auto partial = search::IndexTree(tree, bounded, options);
  EXPECT_FALSE(partial.complete());
  EXPECT_EQ(partial.stop, search::StopReason::kByteBudget);
  EXPECT_LE(partial.progress.bytes_read, 5);
  pool->WaitIdle();
}

TEST(SearchIndexPrefab, NativeFilesShareIgnorePolicy) {
  auto directory =
      std::filesystem::temp_directory_path() /
      ("a11-index-files-" + std::to_string(std::random_device{}()));
  ASSERT_TRUE(std::filesystem::create_directory(directory));
  {
    std::ofstream file(directory / ".gitignore");
    file << "*.tmp\n";
  }
  {
    std::ofstream file(directory / "keep.txt");
    file << "needle";
  }
  {
    std::ofstream file(directory / "skip.tmp");
    file << "needle";
  }
  {
    std::ofstream file(directory / ".hidden");
    file << "needle";
  }
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  auto indexed = search::IndexFiles(directory.string(), builder);
  ASSERT_TRUE(indexed.complete()) << indexed.status;
  EXPECT_EQ(indexed.progress.indexed, 1);
  auto snapshot = builder.Finish();
  ASSERT_TRUE(snapshot.ok());
  ASSERT_EQ(snapshot->documents(), 1);
  EXPECT_EQ(snapshot->coverage(0), search::IndexCoverage::kObserved);
  EXPECT_TRUE(snapshot->Select("absent").MayContain(0, "any revision"));
  auto file_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(file_result.ok()) << file_result.status();
  auto& file = *file_result;
  auto single = search::IndexFile((directory / "keep.txt").string(), 42, file);
  EXPECT_TRUE(single.complete()) << single.status;
  std::filesystem::remove_all(directory);
}

TEST(SearchKeys, ProjectionsRangesAndFuzzy) {
  struct Item {
    std::uint64_t id;
    std::string name;
  };

  const std::vector<Item> objects{
      {4, "alpha"}, {2, "alpine"}, {9, "beta"}, {7, "alpha"}};
  auto keys = search::SortedIndex<std::string>::Project<Item>(
      objects, [](const Item& object) { return object.name; },
      [](const Item& object) { return object.id; });
  ASSERT_TRUE(keys.ok());
  EXPECT_EQ(keys->Equal("alpha").size(), 2);
  EXPECT_EQ(keys->Prefix("al").size(), 3);
  EXPECT_EQ(keys->Range("alpha", "beta").size(), 3);
  EXPECT_TRUE(keys->Range("beta", "alpha").empty());
  auto fuzzy = search::FuzzyLookup(*keys, "alpa",
                                   {.mode = search::FuzzyMode::kEditDistance,
                                    .max_distance = 1,
                                    .max_results = 2});
  ASSERT_TRUE(fuzzy.ok());
  ASSERT_EQ(fuzzy->size(), 2);
  EXPECT_EQ((*fuzzy)[0].id, 4);
  EXPECT_EQ((*fuzzy)[1].id, 7);
}

TEST(SearchIndexBudget, RollbackStorageWorkspaceAndPersistentLimits) {
  auto original_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(original_result.ok()) << original_result.status();
  auto& original = *original_result;
  ASSERT_TRUE(original.Begin(3, "v1").ok());
  ASSERT_TRUE(original.Append("needle").ok());
  ASSERT_TRUE(original.Commit().ok());
  auto base = original.Finish();
  ASSERT_TRUE(base.ok());
  auto rejected = search::TrigramBuilder::Create(
      *base, search::IndexLimits{.max_memory_bytes = 512});
  EXPECT_FALSE(rejected.ok());
  EXPECT_EQ(search::IndexBudgetFailure(rejected.status()),
            search::IndexBudgetKind::kMemory);
  search::IndexWorkBudget no_copy_work(0);
  auto unprepared = search::TrigramBuilder::Create(
      *base, search::IndexLimits{.work = &no_copy_work});
  EXPECT_FALSE(unprepared.ok());
  EXPECT_EQ(search::IndexBudgetFailure(unprepared.status()),
            search::IndexBudgetKind::kWork);
  EXPECT_EQ(no_copy_work.usage().consumed, 0);
  auto bounded_result = search::TrigramBuilder::Create(
      *base, search::IndexLimits{.max_memory_bytes = base->memory_bytes()});
  ASSERT_TRUE(bounded_result.ok()) << bounded_result.status();
  auto& bounded = *bounded_result;
  ASSERT_TRUE(bounded.Begin(3, "v2").ok());
  ASSERT_TRUE(bounded.Append("many different trigrams and needle").ok());
  EXPECT_EQ(search::IndexBudgetFailure(bounded.Commit()),
            search::IndexBudgetKind::kMemory);
  bounded.Abort();
  auto unchanged = bounded.Finish();
  ASSERT_TRUE(unchanged.ok());
  EXPECT_EQ(unchanged->memory_bytes(), base->memory_bytes());
  EXPECT_TRUE(unchanged->Select("needle").MayContain(3, "v1"));
  auto workspace_result = search::TrigramBuilder::Create(
      search::IndexLimits{.max_workspace_bytes = 1088});
  ASSERT_TRUE(workspace_result.ok()) << workspace_result.status();
  auto& workspace = *workspace_result;
  auto failed = search::IndexSource(std::string_view("abcd"), workspace,
                                    {5, {}, search::IndexCoverage::kObserved});
  EXPECT_EQ(failed.stop, search::StopReason::kMemoryBudget);
  EXPECT_FALSE(workspace.transaction_active());
  SerializedSink encoded;
  ASSERT_TRUE(base->Write(encoded).ok());
  io::MemorySource input(encoded.bytes);
  auto limited = search::TrigramSnapshot::Read(
      input, {.max_memory_bytes = base->memory_bytes() - 1});
  EXPECT_FALSE(limited.ok());
  EXPECT_EQ(search::IndexBudgetFailure(limited.status()),
            search::IndexBudgetKind::kMemory);
  io::MemorySource fresh(encoded.bytes);
  auto loaded = search::TrigramSnapshot::Read(fresh);
  ASSERT_TRUE(loaded.ok());
  auto update_result = search::TrigramBuilder::Create(*loaded);
  ASSERT_TRUE(update_result.ok()) << update_result.status();
  auto& update = *update_result;
  ASSERT_TRUE(update.Remove(3).ok());
  auto empty = update.Finish();
  ASSERT_TRUE(empty.ok());
  EXPECT_EQ(empty->memory_bytes(), 512);
}

TEST(SearchIndexBudget, ReplenishableStreamAndConservativeQueryFallback) {
  search::IndexWorkBudget work(2);
  io::MemorySource source("a needle across chunks");
  search::StreamIndexer stream(source,
                               {1, "v1", search::IndexCoverage::kImmutable},
                               {.input = {.buffer_bytes = 7}}, 1000, 64 * 1024);
  auto builder_result =
      search::TrigramBuilder::Create(search::IndexLimits{.work = &work});
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  auto result = stream.Step(builder, work);
  EXPECT_EQ(result.stop, search::StopReason::kWorkBudget);
  EXPECT_EQ(stream.observed_bytes(), 2);
  EXPECT_FALSE(builder.transaction_active());
  EXPECT_EQ(work.usage().remaining, 0);
  for (int i = 0; i < 1000 && !result.complete(); ++i) {
    ASSERT_TRUE(work.Grant(3).ok());
    result = stream.Step(builder, work);
    ASSERT_TRUE(result.complete() ||
                result.stop == search::StopReason::kWorkBudget)
        << result.status;
  }
  ASSERT_TRUE(result.complete()) << result.status;
  EXPECT_EQ(stream.observed_bytes(), 22);
  ASSERT_TRUE(work.Grant(1000).ok());
  auto snapshot = builder.Finish();
  ASSERT_TRUE(snapshot.ok());
  const auto consumed = work.usage().consumed;
  EXPECT_TRUE(stream.Step(builder, work).complete());
  EXPECT_EQ(work.usage().consumed, consumed);
  search::IndexWorkBudget none(0);
  auto selected = snapshot->Select("needle", {.work = &none});
  EXPECT_EQ(search::IndexBudgetFailure(selected.status()),
            search::IndexBudgetKind::kWork);
  search::MemoryTree tree;
  ASSERT_TRUE(tree.AddFile("root", "one", "one",
                           std::make_shared<const std::string>("needle"), 1,
                           "v1")
                  .ok());
  auto query =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  search::TreeOptions options;
  options.scan.mode = search::ResultMode::kCount;
  options.index = &*snapshot;
  options.index_options.work = &none;
  auto scanned = search::SearchTree(tree, *query, {}, options);
  EXPECT_TRUE(scanned.complete());
  EXPECT_EQ(scanned.matches, 1);
  EXPECT_EQ(scanned.strategy, search::Strategy::kLiteral);
}

TEST(SearchIndexBudget, TreeWorkersShareAllowanceAndStopWithoutPublication) {
  search::MemoryTree tree;
  ASSERT_TRUE(tree.AddFile("root", "one", "one",
                           std::make_shared<const std::string>("needle"), 1,
                           "v1")
                  .ok());
  search::IndexWorkBudget work(2);
  auto builder_result =
      search::TrigramBuilder::Create(search::IndexLimits{.work = &work});
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  auto pool = BlockingPool::Create(size_t{2});
  ASSERT_TRUE(pool.ok());
  search::IndexTreeOptions options;
  options.pool = &*pool;
  options.input.buffer_bytes = 2;
  auto result = search::IndexTree(tree, builder, options);
  EXPECT_EQ(result.stop, search::StopReason::kWorkBudget);
  EXPECT_EQ(result.progress.indexed, 0);
  EXPECT_EQ(work.usage().consumed, 2);
  ASSERT_TRUE(work.Grant(100).ok());
  options.max_worker_memory_bytes = 1025;
  result = search::IndexTree(tree, builder, options);
  EXPECT_EQ(result.stop, search::StopReason::kMemoryBudget);
  EXPECT_EQ(result.progress.indexed, 0);
  options.max_worker_memory_bytes = 65536;
  options.max_discovery_memory_bytes = 1023;
  result = search::IndexTree(tree, builder, options);
  EXPECT_EQ(result.stop, search::StopReason::kMemoryBudget);
  EXPECT_EQ(result.progress.discovered, 0);
}

TEST(SearchIndexBudget, ShuffledBulkPostingUpdatesPreserveSnapshots) {
  auto builder_result = search::TrigramBuilder::Create();
  ASSERT_TRUE(builder_result.ok()) << builder_result.status();
  auto& builder = *builder_result;
  std::vector<search::DocumentId> ids(200);
  std::iota(ids.begin(), ids.end(), 0);
  std::mt19937 random(414);
  std::shuffle(ids.begin(), ids.end(), random);
  for (auto id : ids) {
    ASSERT_TRUE(builder.Begin(id, "v1").ok());
    ASSERT_TRUE(builder.Append("common needle").ok());
    ASSERT_TRUE(builder.Commit().ok());
  }
  auto old = builder.Finish();
  ASSERT_TRUE(old.ok());
  for (auto id : ids) {
    if ((id & 1U) == 0) {
      ASSERT_TRUE(builder.Remove(id).ok());
    }
  }
  auto next = builder.Finish();
  ASSERT_TRUE(next.ok());
  auto before = old->Select("needle");
  auto after = next->Select("needle");
  EXPECT_EQ(before.indexed_candidates().size(), 200);
  EXPECT_EQ(after.indexed_candidates().size(), 100);
  EXPECT_TRUE(std::is_sorted(after.indexed_candidates().begin(),
                             after.indexed_candidates().end()));
}

TEST(SearchKeys, BandedDistanceAgainstReference) {
  std::mt19937 random(977);
  for (unsigned test = 0; test < 1000; ++test) {
    std::string a(random() % 20, 'a'), b(random() % 20, 'b');
    for (char& byte : a) {
      byte = static_cast<char>('a' + random() % 4);
    }
    for (char& byte : b) {
      byte = static_cast<char>('a' + random() % 4);
    }
    std::vector<unsigned> row(b.size() + 1), next(row);
    for (size_t j = 0; j < row.size(); ++j) {
      row[j] = static_cast<unsigned>(j);
    }
    for (size_t i = 1; i <= a.size(); ++i) {
      next[0] = static_cast<unsigned>(i);
      for (size_t j = 1; j <= b.size(); ++j) {
        next[j] = std::min(
            {row[j] + 1, next[j - 1] + 1, row[j - 1] + (a[i - 1] != b[j - 1])});
      }
      next.swap(row);
    }
    for (unsigned bound = 0; bound < 5; ++bound) {
      auto distance = search::EditDistance(a, b, bound);
      ASSERT_TRUE(distance.ok());
      EXPECT_EQ(distance->has_value(), row.back() <= bound) << a << " / " << b;
      if (*distance) {
        EXPECT_EQ(**distance, row.back());
      }
    }
  }
}
}  // namespace
}  // namespace a11
