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

#include <cstdio>
#include <string>

#include <absl/log/log.h>
#include <absl/strings/numbers.h>

#include "a11/search/tree.h"

int main(int argc, char** argv) {
  a11::search::QueryOptions query_options;
  a11::search::FilesystemOptions options;
  options.execution.scan.mode = a11::search::ResultMode::kCount;
  bool offsets = false;
  size_t workers = 0;
  int first = 1;
  for (; first < argc && std::string_view(argv[first]).starts_with("--");
       ++first) {
    const std::string_view flag(argv[first]);
    if (flag == "--literal") {
      query_options.kind = a11::search::PatternKind::kLiteral;
    } else if (flag == "--ignore-case") {
      query_options.case_mode = a11::search::CaseMode::kInsensitive;
    } else if (flag == "--word") {
      query_options.whole_word = true;
    } else if (flag == "--hidden") {
      options.hidden = true;
    } else if (flag == "--no-ignore") {
      options.gitignore = false;
    } else if (flag == "--text") {
      options.execution.scan.binary = a11::search::BinaryMode::kSearch;
    } else if (flag == "--offsets") {
      offsets = true;
      options.execution.scan.mode = a11::search::ResultMode::kMatches;
    } else if (flag == "--workers" && first + 1 < argc) {
      if (!absl::SimpleAtoi(argv[++first], &workers)) {
        return 2;
      }
    } else {
      return 2;
    }
  }
  if (argc - first != 2) {
    LOG(ERROR) << "Usage: a11-search-example [--literal] [--ignore-case] "
                  "[--word] [--hidden] [--no-ignore] [--text] [--offsets] "
                  "[--workers N] PATTERN ROOT";
    return 2;
  }
  auto query =
      a11::search::Query::Compile(std::string(argv[first]), query_options);
  if (!query.ok()) {
    LOG(ERROR) << query.status();
    return 2;
  }
  std::unique_ptr<a11::BlockingPool> pool;
  if (workers != 0) {
    auto created = a11::BlockingPool::CreateUnique(workers);
    if (!created.ok()) {
      LOG(ERROR) << created.status();
      return 2;
    }
    pool = std::move(*created);
    options.execution.pool = pool.get();
    options.execution.ordering = a11::search::Ordering::kUnordered;
  }
  auto result = a11::search::SearchFiles(
      argv[first + 1], *query,
      [&](const a11::search::TreeMatch& match) -> absl::StatusOr<bool> {
        if (offsets) {
          std::printf(
              "%.*s\t%llu\t%llu\t%llu\n",
              static_cast<int>(match.relative_path.size()),
              match.relative_path.data(),
              static_cast<unsigned long long>(match.event.match.range.offset),
              static_cast<unsigned long long>(match.event.match.range.length),
              static_cast<unsigned long long>(match.event.line.value_or(0)));
        }
        return true;
      },
      options,
      [](const a11::search::Issue& issue) {
        LOG(ERROR) << issue.relative_path << ": " << issue.status;
        return absl::OkStatus();
      });
  if (!offsets) {
    std::printf("%llu\n", static_cast<unsigned long long>(result.matches));
  }
  if (!result.status.ok()) {
    LOG(ERROR) << result.status;
  }
  return result.complete() ? 0 : 1;
}
