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
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <absl/log/log.h>
#include <absl/status/status_macros.h>

#include "a11/io/read_all.h"
#include "a11/search/indexing.h"

// --8<-- [start:short-reader]
class FragmentSource final : public a11::io::Source {
 public:
  explicit FragmentSource(std::string_view bytes) : remaining_(bytes) {}

  absl::StatusOr<size_t> Read(a11::io::MutableBytes destination) override {
    const auto n = std::min({destination.size(), remaining_.size(), size_t{3}});
    if (n != 0) {
      std::memcpy(destination.data(), remaining_.data(), n);
      remaining_.remove_prefix(n);
    }
    return n;
  }

 private:
  std::string_view remaining_;
};

// --8<-- [end:short-reader]

// --8<-- [start:bounded-read]
absl::Status BoundedRead() {
  const std::string backing = "alpha\nneedle\nomega\n";
  FragmentSource source(backing);
  ABSL_ASSIGN_OR_RETURN(
      auto bytes,
      a11::io::ReadAll(
          [&](std::span<char> output) { return source.Read(output); },
          {.max_bytes = 1024, .expected_bytes = backing.size()}));
  if (bytes != backing) {
    return absl::DataLossError("Incomplete short-read accumulation");
  }
  return absl::OkStatus();
}

// --8<-- [end:bounded-read]

// --8<-- [start:segmented-search]
absl::Status SearchSegments() {
  const std::array<std::string_view, 3> parts{"first nee", "dle\nsecond n",
                                              "eedle\n"};
  ABSL_ASSIGN_OR_RETURN(auto view, a11::io::SegmentedView::Create(parts));
  ABSL_ASSIGN_OR_RETURN(
      auto query, a11::search::Query::Compile(
                      "needle", {.kind = a11::search::PatternKind::kLiteral}));
  std::vector<a11::search::Range> matches;
  auto result = a11::search::Scan(
      view, query,
      [&](const a11::search::Event& event) -> absl::StatusOr<bool> {
        matches.push_back(event.match.range);
        return true;
      });
  ABSL_RETURN_IF_ERROR(result.status);
  const std::vector<a11::search::Range> expected{{6, 6}, {20, 6}};
  if (!result.complete() || matches != expected) {
    return absl::DataLossError("Incorrect segmented match ranges");
  }
  return absl::OkStatus();
}

// --8<-- [end:segmented-search]

// --8<-- [start:indexed-verification]
struct Document {
  a11::search::DocumentId id;
  std::string revision;
  std::string text;
};

absl::Status VerifyCandidates() {
  const std::vector<Document> original{{1, "v1", "alpha"}, {2, "v1", "needle"}};
  A11_CREATE_OR_RETURN(auto builder, a11::search::TrigramBuilder::Create());
  for (const auto& document : original) {
    ABSL_RETURN_IF_ERROR(builder->Add(
        document, [](const auto& d) { return d.id; },
        [](const auto& d) { return d.revision; },
        [](const auto& d) { return std::string_view(d.text); }));
  }
  ABSL_ASSIGN_OR_RETURN(auto snapshot, builder->Finish());
  const auto candidates = snapshot.Select("needle");
  ABSL_ASSIGN_OR_RETURN(
      auto query, a11::search::Query::Compile(
                      "needle", {.kind = a11::search::PatternKind::kLiteral}));
  const std::vector<Document> current{
      {1, "v2", "now a needle"}, {2, "v1", "needle"}, {3, "v1", "new needle"}};
  a11::io::Offset total = 0;
  for (const auto& document : current) {
    if (!candidates.MayContain(document.id, document.revision)) {
      continue;
    }
    auto result = a11::search::Scan(document.text, query, {},
                                    {.mode = a11::search::ResultMode::kCount});
    ABSL_RETURN_IF_ERROR(result.status);
    if (!result.complete()) {
      return absl::FailedPreconditionError("Incomplete exact verification");
    }
    total += result.matches;
  }
  return total == 3 ? absl::OkStatus()
                    : absl::DataLossError("Missing stale or uncovered source");
}

// --8<-- [end:indexed-verification]

// --8<-- [start:resumable-index]
absl::Status IndexInSteps() {
  const std::string backing = "alpha needle omega";
  FragmentSource source(backing);
  a11::search::IndexWorkBudget work(4);
  A11_CREATE_OR_RETURN(auto builder,
                       a11::search::TrigramBuilder::Create(
                           a11::search::IndexLimits{.work = &work}));
  a11::search::IndexSourceOptions options;
  options.input.buffer_bytes = 8;
  a11::search::StreamIndexer indexer(
      source, {7, "pinned-v1", a11::search::IndexCoverage::kImmutable}, options,
      1024, 64 * 1024);
  while (true) {
    const auto result = indexer.Step(*builder, work);
    if (result.stop == a11::search::StopReason::kWorkBudget) {
      ABSL_RETURN_IF_ERROR(work.Grant(1024));
      continue;
    }
    ABSL_RETURN_IF_ERROR(result.status);
    if (!result.complete()) {
      return absl::FailedPreconditionError("Incomplete stream indexing");
    }
    break;
  }
  ABSL_RETURN_IF_ERROR(work.Grant(1024));
  ABSL_ASSIGN_OR_RETURN(auto snapshot, builder->Finish());
  return snapshot.MatchesRevision(7, "pinned-v1")
             ? absl::OkStatus()
             : absl::DataLossError("Missing committed stream revision");
}

// --8<-- [end:resumable-index]

int main() {
  for (auto recipe :
       {BoundedRead, SearchSegments, VerifyCandidates, IndexInSteps}) {
    const auto status = recipe();
    if (!status.ok()) {
      LOG(ERROR) << status;
      return 1;
    }
  }
  return 0;
}
