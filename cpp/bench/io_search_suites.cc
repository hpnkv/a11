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

#include "bench/io_search_suites.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <absl/log/check.h>
#include <absl/time/clock.h>

#include "a11/io/batch.h"
#include "a11/io/buffer.h"
#include "a11/io/cache.h"
#include "a11/io/file.h"
#include "a11/io/navigation.h"
#if !defined(A11_BENCH_IO_ONLY)
#include "a11/search/indexing.h"
#include "a11/search/tree.h"
#endif

namespace a11::bench {
namespace {
std::atomic<std::uint64_t> observed{0};

class StringSink final : public io::Sink {
 public:
  std::string bytes;

  absl::StatusOr<size_t> Write(io::Bytes piece) override {
    bytes.append(piece);
    return piece.size();
  }
};

std::string Corpus() {
  std::string data;
  data.reserve(4 * 1024 * 1024);
  for (unsigned i = 0; i < 65536; ++i) {
    data += i % 1000 == 0 ? "the needle occurs in this record of application "
                            "logs and events!!\n"
                          : "application events contain ordinary characters "
                            "and numbers 01234\n";
  }
  return data;
}
}  // namespace

void IoSuite(Recorder& recorder, double scale) {
  const std::string data = Corpus();
  const auto iterations = Scaled(80, scale, 4);
  for (auto backend : {io::ByteBackend::kScalar, io::ByteBackend::kAuto}) {
    recorder.Add({.suite = "io",
                  .name = backend == io::ByteBackend::kAuto ? "count_selected"
                                                            : "count_scalar",
                  .metrics = Throughput(
                      [&](std::int64_t) {
                        observed.fetch_add(io::CountByte(data, '\n', backend),
                                           std::memory_order_relaxed);
                      },
                      iterations, 2, 1, static_cast<std::int64_t>(data.size())),
                  .params = {{"backend", std::string(io::ByteAcceleration())},
                             {"cache", "warm-memory"}}});
  }
  for (size_t size : {size_t{64}, size_t{65536}, data.size()}) {
    std::string masked(size, 'x');
    for (auto backend : {io::ByteBackend::kScalar, io::ByteBackend::kAuto}) {
      recorder.Add(
          {.suite = "io",
           .name = backend == io::ByteBackend::kAuto ? "mask_selected"
                                                     : "mask_portable",
           .metrics = Throughput(
               [&](std::int64_t) {
                 io::XorMask(io::MutableBytes(masked.data(), masked.size()),
                             {'a', 'b', 'c', 'd'}, 0, backend);
                 observed.fetch_add(static_cast<unsigned char>(masked[0]),
                                    std::memory_order_relaxed);
               },
               Scaled(size < 1000      ? 1000000
                      : size < 1000000 ? 30000
                                       : 3000,
                      scale),
               10, 1, static_cast<std::int64_t>(size)),
           .params = {{"bytes", std::to_string(size)}}});
    }
  }
  for (size_t segment_bytes : {size_t{17}, size_t{4096}}) {
    std::vector<io::Bytes> pieces;
    for (size_t at = 0; at < data.size(); at += segment_bytes) {
      pieces.emplace_back(data.data() + at,
                          std::min(segment_bytes, data.size() - at));
    }
    auto view = io::SegmentedView::Create(pieces);
    CHECK_OK(view.status());
    std::vector<char> buffer(65536);
    recorder.Add({.suite = "io",
                  .name = "segmented_source_read",
                  .metrics = Throughput(
                      [&](std::int64_t) {
                        io::SegmentSource source(*view);
                        io::Offset total = 0;
                        while (true) {
                          auto read = source.Read(buffer);
                          CHECK_OK(read.status());
                          if (!*read) {
                            break;
                          }
                          total += *read;
                        }
                        CHECK_EQ(total, data.size());
                        observed.fetch_add(total, std::memory_order_relaxed);
                      },
                      Scaled(30, scale, 5), 1, 1,
                      static_cast<std::int64_t>(data.size())),
                  .params = {{"segment_bytes", std::to_string(segment_bytes)},
                             {"buffer_bytes", "65536"},
                             {"cache", "warm-memory"}}});
  }
  absl::Cord cord(data);
  recorder.Add({.suite = "io",
                .name = "retained_slice",
                .metrics = Throughput(
                    [&](std::int64_t) {
                      auto slice = cord.Subcord(1000, 128);
                      observed.fetch_add(slice.size(),
                                         std::memory_order_relaxed);
                    },
                    Scaled(100000, scale), 100),
                .params = {}});
  std::vector<io::Bytes> parts;
  for (size_t at = 0; at < data.size(); at += 4096) {
    parts.emplace_back(data.data() + at,
                       std::min<size_t>(4096, data.size() - at));
  }
  auto segments = io::SegmentedView::Create(parts);
  CHECK_OK(segments.status());
  recorder.Add({.suite = "io",
                .name = "segment_traversal",
                .metrics = Throughput(
                    [&](std::int64_t) {
                      observed.fetch_add(io::CountByte(*segments, '\n'),
                                         std::memory_order_relaxed);
                    },
                    iterations, 2, 1, static_cast<std::int64_t>(data.size())),
                .params = {{"segment_bytes", "4096"}}});
  recorder.Add({.suite = "io",
                .name = "newline_index_build",
                .metrics = Throughput(
                    [&](std::int64_t) {
                      io::LineIndex index;
                      CHECK_OK(index.Append(data));
                      observed.fetch_add(index.newlines(),
                                         std::memory_order_relaxed);
                    },
                    iterations, 2, 1, static_cast<std::int64_t>(data.size())),
                .params = {}});
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("a11-io-bench-" + std::to_string(absl::ToUnixNanos(absl::Now())));
  std::filesystem::create_directory(directory);
  {
    auto source = io::File::Open((directory / "source").string(),
                                 io::OpenMode::kCreateExclusive);
    auto target = io::File::Open((directory / "target").string(),
                                 io::OpenMode::kCreateExclusive);
    CHECK_OK(source.status());
    CHECK_OK(target.status());
    CHECK_OK(io::WriteAll(*source, data));
    std::vector<char> buffer(64 * 1024);
    recorder.Add({.suite = "io",
                  .name = "positioned_read",
                  .metrics = Throughput(
                      [&](std::int64_t) {
                        io::Offset offset = 0;
                        while (offset < data.size()) {
                          auto n = source->ReadAt(offset, buffer);
                          CHECK_OK(n.status());
                          CHECK_NE(*n, 0);
                          offset += *n;
                        }
                        observed.fetch_add(offset, std::memory_order_relaxed);
                      },
                      iterations, 2, 1, static_cast<std::int64_t>(data.size())),
                  .params = {{"cache", "warm"}, {"buffer_bytes", "65536"}}});
    recorder.Add(
        {.suite = "io",
         .name = "map_and_count",
         .metrics = Throughput(
             [&](std::int64_t) {
               auto mapping = io::MapImmutableFile(*source, 0, data.size());
               CHECK_OK(mapping.status());
               size_t count = 0;
               for (const auto chunk : mapping->Chunks()) {
                 count += io::CountByte(
                     std::string_view(chunk.data(), chunk.size()), '\n');
               }
               observed.fetch_add(count, std::memory_order_relaxed);
             },
             iterations, 2, 1, static_cast<std::int64_t>(data.size())),
         .params = {{"cache", "warm"}}});
    recorder.Add({.suite = "io",
                  .name = "file_range_copy",
                  .metrics = Throughput(
                      [&](std::int64_t) {
                        auto result = io::CopyFileRange(*source, 0, *target, 0,
                                                        data.size());
                        CHECK_OK(result.status);
                        CHECK_EQ(result.bytes_written, data.size());
                        observed.fetch_add(result.bytes_written,
                                           std::memory_order_relaxed);
                      },
                      iterations, 2, 1, static_cast<std::int64_t>(data.size())),
                  .params = {{"cache", "warm-no-fsync"}}});
    std::vector<char> batch_storage(data.size());
    std::vector<io::FileRequest> requests;
    for (size_t offset = 0; offset < data.size(); offset += 65536) {
      requests.push_back(
          {&*source, offset,
           io::MutableBytes(batch_storage.data() + offset,
                            std::min<size_t>(65536, data.size() - offset))});
    }
    for (auto backend :
         {io::BatchBackend::kPortable, io::BatchBackend::kAuto}) {
      io::BatchOptions settings;
      settings.backend = backend;
      const auto probe = io::ExecuteFileBatch(requests, {}, settings);
      CHECK_OK(probe.status);
      recorder.Add({.suite = "io",
                    .name = "positioned_batch",
                    .metrics = Throughput(
                        [&](std::int64_t) {
                          const auto result =
                              io::ExecuteFileBatch(requests, {}, settings);
                          CHECK_OK(result.status);
                          CHECK_EQ(result.bytes, data.size());
                        },
                        Scaled(100, scale, 10), 2, 1,
                        static_cast<std::int64_t>(data.size())),
                    .params = {{"backend", std::string(probe.backend)},
                               {"selection", backend == io::BatchBackend::kAuto
                                                 ? "auto"
                                                 : "portable"},
                               {"ring_lifecycle", "included"},
                               {"cache", "warm"}}});
    }
    auto cache = io::RangeCache::Create(
        *source, io::RangeCacheOptions{.page_bytes = 65536, .pages = 2});
    CHECK_OK(cache.status());
    recorder.Add(
        {.suite = "io",
         .name = "cached_window",
         .metrics = Latency(
             [&](std::int64_t i) {
               auto window = cache->Window(static_cast<io::Offset>(i) % 65536);
               CHECK_OK(window.status());
               observed.fetch_add(window->size(), std::memory_order_relaxed);
             },
             Scaled(10000, scale), 10),
         .params = {{"cache", "warm-two-pages"}}});
    recorder.Add(
        {.suite = "io",
         .name = "vectored_read_open",
         .metrics = Throughput(
             [&](std::int64_t) {
               auto file = io::File::Open((directory / "source").string());
               CHECK_OK(file.status());
               std::array<std::array<char, 4096>, 16> storage{};
               std::array<io::MutableBytes, 16> spans{};
               for (size_t i = 0; i < spans.size(); ++i) {
                 spans[i] = storage[i];
               }
               io::Offset count = 0;
               while (count < data.size()) {
                 auto n = file->ReadV(spans);
                 CHECK_OK(n.status());
                 CHECK_NE(*n, 0);
                 count += *n;
               }
               observed.fetch_add(count, std::memory_order_relaxed);
             },
             iterations, 2, 1, static_cast<std::int64_t>(data.size())),
         .params = {
             {"cache", "warm"}, {"span_bytes", "4096"}, {"spans", "16"}}});
  }
  std::filesystem::remove_all(directory);
}

#if !defined(A11_BENCH_IO_ONLY)
void SearchSuite(Recorder& recorder, double scale) {
  const std::string data = Corpus();
  const auto iterations = Scaled(30, scale, 3);
  for (auto kind :
       {search::PatternKind::kLiteral, search::PatternKind::kRegex}) {
    for (const std::string pattern :
         {"needle", "absent-content", "application", "n.e.dle"}) {
      for (bool prefilter : {false, true}) {
        if (kind == search::PatternKind::kLiteral && prefilter) {
          continue;
        }
        auto query = search::Query::Compile(
            pattern, {.kind = kind, .literal_prefilter = prefilter});
        CHECK_OK(query.status());
        recorder.Add(
            {.suite = "search",
             .name = kind == search::PatternKind::kLiteral ? "literal_count"
                     : prefilter ? "regex_prefilter_count"
                                 : "re2_count",
             .metrics = Throughput(
                 [&](std::int64_t) {
                   auto result = search::Scan(
                       data, *query, {}, {.mode = search::ResultMode::kCount});
                   CHECK(result.complete());
                   observed.fetch_add(result.matches,
                                      std::memory_order_relaxed);
                 },
                 iterations, 1, 1, static_cast<std::int64_t>(data.size())),
             .params = {{"pattern", pattern},
                        {"bytes", std::to_string(data.size())},
                        {"cache", "warm-memory"}}});
      }
    }
  }
  auto builder_result = search::TrigramBuilder::Create();
  CHECK_OK(builder_result.status());
  auto& builder = *builder_result;
  const auto start = absl::Now();
  for (search::DocumentId id = 0; id < 1000; ++id) {
    CHECK_OK(builder.Begin(id, "v1"));
    CHECK_OK(builder.Append(id % 100 == 0 ? "document contains needle"
                                          : "ordinary document contents"));
    CHECK_OK(builder.Commit());
  }
  auto index = builder.Finish();
  CHECK_OK(index.status());
  recorder.Add(
      {.suite = "search",
       .name = "trigram_build",
       .metrics = {{"elapsed_s", absl::ToDoubleSeconds(absl::Now() - start)},
                   {"posting_entries",
                    static_cast<double>(index->posting_entries())},
                   {"documents", static_cast<double>(index->documents())}},
       .params = {}});
  recorder.Add({.suite = "search",
                .name = "trigram_select",
                .metrics = Latency(
                    [&](std::int64_t) {
                      auto candidates = index->Select("needle");
                      observed.fetch_add(candidates.indexed_candidates().size(),
                                         std::memory_order_relaxed);
                    },
                    Scaled(10000, scale), 10),
                .params = {{"documents", "1000"}}});
  StringSink serialized;
  CHECK_OK(index->Write(serialized));
  recorder.Add(
      {.suite = "search",
       .name = "trigram_persist",
       .metrics = Throughput(
           [&](std::int64_t) {
             StringSink sink;
             CHECK_OK(index->Write(sink));
             observed.fetch_add(sink.bytes.size(), std::memory_order_relaxed);
           },
           Scaled(50, scale, 5), 2, 1000,
           static_cast<std::int64_t>(serialized.bytes.size())),
       .params = {
           {"documents", "1000"},
           {"format", "v2-crc32c"},
           {"index_accounted_bytes", std::to_string(index->memory_bytes())},
           {"serialized_bytes", std::to_string(serialized.bytes.size())}}});
  recorder.Add({.suite = "search",
                .name = "trigram_load",
                .metrics = Throughput(
                    [&](std::int64_t) {
                      io::MemorySource source(serialized.bytes);
                      auto loaded = search::TrigramSnapshot::Read(source);
                      CHECK_OK(loaded.status());
                      CHECK_EQ(loaded->documents(), 1000);
                    },
                    Scaled(50, scale, 5), 2, 1000,
                    static_cast<std::int64_t>(serialized.bytes.size())),
                .params = {{"documents", "1000"}, {"format", "v2-crc32c"}}});
  search::MemoryTree tree;
  const auto content =
      std::make_shared<const std::string>("ordinary needle content");
  for (unsigned id = 0; id < 1000; ++id) {
    CHECK_OK(tree.AddFile("root", std::to_string(id), std::to_string(id),
                          content, 1000 - id, "v1"));
  }
  auto pool = BlockingPool::Create(size_t{4});
  CHECK_OK(pool.status());
  for (bool parallel : {false, true}) {
    recorder.Add(
        {.suite = "search",
         .name = "tree_index_prefab",
         .metrics = Throughput(
             [&](std::int64_t) {
               auto built_result = search::TrigramBuilder::Create();
               CHECK_OK(built_result.status());
               auto& built = *built_result;
               search::IndexTreeOptions options;
               options.pool = parallel ? &*pool : nullptr;
               auto result = search::IndexTree(tree, built, options);
               CHECK(result.complete()) << result.status;
               CHECK_EQ(result.progress.indexed, 1000);
               auto published = built.Finish();
               CHECK_OK(published.status());
             },
             Scaled(20, scale, 3), 1, 1000),
         .params = {{"workers", parallel ? "4" : "0"},
                    {"input_bytes_each", std::to_string(content->size())},
                    {"id_order", "descending"}}});
  }
  auto initial_result = search::TrigramBuilder::Create();
  CHECK_OK(initial_result.status());
  auto& initial = *initial_result;
  CHECK(search::IndexTree(tree, initial).complete());
  auto existing = initial.Finish();
  CHECK_OK(existing.status());
  recorder.Add(
      {.suite = "search",
       .name = "tree_index_unchanged",
       .metrics = Throughput(
           [&](std::int64_t) {
             auto update_result = search::TrigramBuilder::Create(*existing);
             CHECK_OK(update_result.status());
             auto& update = *update_result;
             auto result = search::IndexTree(tree, update);
             CHECK(result.complete()) << result.status;
             CHECK_EQ(result.progress.reused, 1000);
             CHECK_EQ(result.progress.bytes_read, 0);
           },
           Scaled(50, scale, 5), 1, 1000),
       .params = {{"documents", "1000"}, {"revision", "immutable-equal"}}});
  io::MemorySource incremental(data);
  search::StreamIndexer incremental_index(
      incremental, {1, "v1", search::IndexCoverage::kImmutable});
  auto incremental_builder_result = search::TrigramBuilder::Create();
  CHECK_OK(incremental_builder_result.status());
  auto& incremental_builder = *incremental_builder_result;
  search::IndexWorkBudget slices(0);
  recorder.Add(
      {.suite = "search",
       .name = "index_work_slice",
       .metrics = Latency(
           [&](std::int64_t) {
             CHECK_OK(slices.Grant(4096));
             auto result = incremental_index.Step(incremental_builder, slices);
             CHECK(result.stop == search::StopReason::kWorkBudget ||
                   result.complete())
                 << result.status;
           },
           128, 0),
       .params = {{"work_allowance", "4096"}, {"mode", "resumable-stream"}}});
  auto exists =
      search::Query::Compile("needle", {.kind = search::PatternKind::kLiteral});
  CHECK_OK(exists.status());
  recorder.Add({.suite = "search",
                .name = "first_result",
                .metrics = Latency(
                    [&](std::int64_t) {
                      auto result =
                          search::Scan(data, *exists, {},
                                       {.mode = search::ResultMode::kExists});
                      CHECK_EQ(result.matches, 1);
                    },
                    Scaled(10000, scale), 10),
                .params = {{"cache", "warm-memory"}}});
}

void SearchFilesSuite(Recorder& recorder, double scale) {
  const char* root = std::getenv("A11_BENCH_SEARCH_ROOT");
  if (root == nullptr) {
    return;
  }
  const char* pattern = std::getenv("A11_BENCH_SEARCH_PATTERN");
  auto query =
      search::Query::Compile(pattern == nullptr ? "needle" : pattern,
                             {.kind = search::PatternKind::kLiteral,
                              .case_mode = search::CaseMode::kSensitive,
                              .encoding = search::Encoding::kBytes,
                              .whole_word = false});
  CHECK_OK(query.status());
  auto run_with_options = [&](const search::FilesystemOptions& options,
                              size_t workers) {
    auto verification = search::SearchFiles(root, *query, {}, options);
    CHECK(verification.complete());
    recorder.Add(
        {.suite = "search_files",
         .name = "filesystem_count",
         .metrics = Throughput(
             [&](std::int64_t) {
               auto result = search::SearchFiles(root, *query, {}, options);
               CHECK(result.complete());
               CHECK_EQ(result.matches, verification.matches);
               observed.fetch_add(result.matches, std::memory_order_relaxed);
             },
             Scaled(10, scale, 2), 1, 1,
             static_cast<std::int64_t>(verification.bytes_read)),
         .params = {{"root", root},
                    {"workers", std::to_string(workers)},
                    {"matches", std::to_string(verification.matches)},
                    {"cache", "warm-after-verification"}}});
  };
  for (size_t workers : {size_t{0}, size_t{1}, size_t{4}}) {
    search::FilesystemOptions options;
    options.execution.scan.mode = search::ResultMode::kCount;
    if (workers == 0) {
      run_with_options(options, workers);
    } else {
      auto pool = a11::BlockingPool::Create(workers);
      CHECK_OK(pool.status());
      options.execution.pool = &*pool;
      options.execution.ordering = search::Ordering::kUnordered;
      run_with_options(options, workers);
    }
  }
}
#endif
}  // namespace a11::bench
