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

#include "bench/search_perf_suites.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <string>
#include <vector>

#include <absl/log/check.h>
#include <absl/strings/str_cat.h>

#include "a11/search/scan.h"
#include "a11/search/tree.h"
#include "bench/allocation_counter.h"

namespace a11::bench {
namespace {
std::atomic<a11::io::Offset> observed{0};

bool Wanted(std::string_view name) {
  const auto* selected = std::getenv("A11_BENCH_SCAN_CASE");
  return selected == nullptr || name == selected;
}

std::string Input(size_t length, size_t line_bytes, std::string_view needle,
                  size_t spacing) {
  std::string input(length, 'x');
  for (size_t i = line_bytes - 1; i < length; i += line_bytes) {
    input[i] = '\n';
  }
  if (spacing != 0) {
    for (size_t i = spacing / 2; needle.size() <= length - i; i += spacing) {
      input.replace(i, needle.size(), needle);
      if (spacing > length - i) {
        break;
      }
    }
  }
  return input;
}

template <class Operation>
void Measure(Recorder& out, std::string name, Operation operation, double scale,
             size_t bytes, std::map<std::string, std::string> params) {
  auto metrics = Throughput(operation, Scaled(30, scale, 3), 2, 1,
                            static_cast<std::int64_t>(bytes));
  if (AllocationSamplesAvailable()) {
    BeginAllocationSample();
    for (int i = 0; i < 3; ++i) {
      operation(i);
    }
    const auto sample = EndAllocationSample();
    metrics["allocations_per_op"] = static_cast<double>(sample.calls) / 3;
    metrics["allocated_bytes_per_op"] =
        static_cast<double>(sample.requested_bytes) / 3;
  }
  out.Add({.suite = "search_scan",
           .name = std::move(name),
           .metrics = std::move(metrics),
           .params = std::move(params)});
}
}  // namespace

void SearchScanSuite(Recorder& out, double scale) {
  constexpr size_t bytes = 1024 * 1024;
  if (Wanted("literal")) {
    for (size_t length : {size_t{8}, size_t{64}, size_t{256}, size_t{1024}}) {
      std::string needle(length, 'a');
      needle.back() = 'b';
      auto query = search::Query::Compile(
          needle, {.kind = search::PatternKind::kLiteral});
      CHECK_OK(query.status());
      for (bool dense : {false, true}) {
        const auto input = Input(bytes, 64, needle, dense ? 4096 : 65536);
        const io::Offset expected = dense ? bytes / 4096 : bytes / 65536;
        for (bool stream : {false, true}) {
          for (bool numbers : {false, true}) {
            auto operation = [&](std::int64_t) {
              search::ScanOptions options;
              options.mode = search::ResultMode::kCount;
              options.line_numbers = numbers;
              io::MemorySource source(input);
              auto result = stream ? search::Scan(source, *query, {}, options)
                                   : search::Scan(input, *query, {}, options);
              CHECK(result.complete());
              CHECK_EQ(result.matches, expected);
              observed.fetch_add(result.matches, std::memory_order_relaxed);
            };
            Measure(out, "literal_count", operation, scale, bytes,
                    {{"needle_bytes", std::to_string(length)},
                     {"density", dense ? "256-per-MiB" : "16-per-MiB"},
                     {"input", stream ? "stream" : "memory"},
                     {"line_numbers", numbers ? "true" : "false"}});
          }
        }
      }
    }
  }
  if (Wanted("regex")) {
    const auto input = Input(bytes, 128, "alpha--needle123--suffix", 65536);
    for (const std::string pattern :
         {"needle[0-9]+", ".*needle[0-9]+", "(?:alpha|gamma).*needle[0-9]+",
          "(?:alpha|gamma)z.*needle[0-9]+"}) {
      for (bool prefilter : {false, true}) {
        auto query =
            search::Query::Compile(pattern, {.literal_prefilter = prefilter});
        CHECK_OK(query.status());
        auto reference = search::Scan(input, *query, {},
                                      {.mode = search::ResultMode::kCount});
        CHECK(reference.complete());
        Measure(out, "regex_count",
                [&](std::int64_t) {
                  io::MemorySource source(input);
                  const auto result = search::Scan(
                      source, *query, {}, {.mode = search::ResultMode::kCount});
                  CHECK(result.complete());
                  CHECK_EQ(result.matches, reference.matches);
                  observed.fetch_add(result.matches, std::memory_order_relaxed);
                },
                scale, bytes,
                {{"pattern", pattern},
                 {"prefilter", prefilter ? "true" : "false"}});
        Measure(out, "regex_prepare",
                [&](std::int64_t) {
                  const auto prepared = search::Query::Compile(
                      pattern, {.literal_prefilter = prefilter});
                  CHECK_OK(prepared.status());
                  observed.fetch_add(static_cast<size_t>(prepared->strategy()),
                                     std::memory_order_relaxed);
                },
                scale, 0,
                {{"pattern", pattern},
                 {"prefilter", prefilter ? "true" : "false"}});
      }
    }
  }
  if (Wanted("multi")) {
    for (size_t count : {size_t{4}, size_t{32}, size_t{256}}) {
      for (bool common : {false, true}) {
        std::vector<std::string> patterns;
        patterns.reserve(count);
        const std::array<std::string_view, 8> words{"atlas", "bravo", "cider",
                                                    "delta", "ember", "fjord",
                                                    "golem", "hazel"};
        for (size_t i = 0; i < count; ++i) {
          patterns.push_back(absl::StrCat(
              common ? "token" : words[i % words.size()], 1000 + i));
        }
        for (bool dense : {false, true}) {
          const auto spacing = dense ? 128 : 65536;
          const auto input = Input(bytes, 128, patterns.back(), spacing);
          auto query = search::Query::Compile(
              patterns, {.kind = search::PatternKind::kLiteral});
          CHECK_OK(query.status());
          Measure(
              out, "multiple_literal_count",
              [&](std::int64_t) {
                io::MemorySource source(input);
                auto result = search::Scan(
                    source, *query, {}, {.mode = search::ResultMode::kCount});
                CHECK(result.complete());
                CHECK_EQ(result.matches, bytes / spacing);
                observed.fetch_add(result.matches, std::memory_order_relaxed);
              },
              scale, bytes,
              {{"patterns", std::to_string(count)},
               {"common_prefix", common ? "true" : "false"},
               {"density", dense ? "8192-per-MiB" : "16-per-MiB"}});
        }
      }
    }
  }
  if (Wanted("tree")) {
    auto query = search::Query::Compile(
        "needle", {.kind = search::PatternKind::kLiteral});
    CHECK_OK(query.status());
    auto pool = BlockingPool::Create(size_t{4});
    CHECK_OK(pool.status());
    for (size_t file_bytes : {size_t{64}, size_t{65536}}) {
      constexpr size_t files = 1024;
      search::MemoryTree tree;
      auto contents = std::make_shared<const std::string>(
          Input(file_bytes, 32, "needle", file_bytes));
      for (size_t i = 0; i < files; ++i) {
        CHECK_OK(tree.AddFile("root", std::to_string(i), std::to_string(i),
                              contents));
      }
      for (bool parallel : {false, true}) {
        search::TreeOptions options;
        options.scan.mode = search::ResultMode::kCount;
        if (parallel) {
          options.pool = &*pool;
          options.workers = 4;
          options.ordering = search::Ordering::kUnordered;
        }
        Measure(out, "memory_tree_count",
                [&](std::int64_t) {
                  const auto result =
                      search::SearchTree(tree, *query, {}, options);
                  CHECK(result.complete());
                  CHECK_EQ(result.matches, files);
                  observed.fetch_add(result.matches, std::memory_order_relaxed);
                },
                scale, files * file_bytes,
                {{"files", std::to_string(files)},
                 {"file_bytes", std::to_string(file_bytes)},
                 {"workers", parallel ? "4" : "0"}});
      }
    }
  }
  if (Wanted("anchors")) {
    const std::array<std::string_view, 4> alphabets{"abcd", "efgh", "ijkl",
                                                    "mnop"};
    for (size_t count : {size_t{4}, size_t{32}, size_t{256}}) {
      std::vector<std::string> patterns;
      patterns.reserve(count);
      for (size_t i = 0; i < count; ++i) {
        const auto alphabet = alphabets[i % alphabets.size()];
        std::string pattern(12, alphabet[0]);
        size_t value = i / alphabets.size();
        for (size_t j = 1; j < 5; ++j) {
          pattern[j] = alphabet[value % alphabet.size()];
          value /= alphabet.size();
        }
        patterns.push_back(std::move(pattern));
      }
      for (bool dense : {false, true}) {
        const size_t spacing = dense ? 128 : 65536;
        const auto input = Input(bytes, 128, patterns.back(), spacing);
        for (bool prefilter : {false, true}) {
          auto query = search::Query::Compile(
              patterns, {.kind = search::PatternKind::kLiteral,
                         .literal_prefilter = prefilter});
          CHECK_OK(query.status());
          Measure(
              out, "multiple_byte_anchors",
              [&](std::int64_t) {
                io::MemorySource source(input);
                const auto result = search::Scan(
                    source, *query, {}, {.mode = search::ResultMode::kCount});
                CHECK(result.complete());
                CHECK_EQ(result.matches, bytes / spacing);
                observed.fetch_add(result.matches, std::memory_order_relaxed);
              },
              scale, bytes,
              {{"patterns", std::to_string(count)},
               {"prefilter", prefilter ? "true" : "false"},
               {"density", dense ? "8192-per-MiB" : "16-per-MiB"}});
        }
      }
    }
  }
}
}  // namespace a11::bench
