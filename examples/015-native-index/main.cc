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

#include <absl/status/status_macros.h>

#include "a11/search/indexing.h"

absl::Status Run(std::string input, std::string checkpoint) {
  a11::search::IndexWorkBudget work;
  A11_CREATE_OR_RETURN(
      auto builder,
      a11::search::TrigramBuilder::Create(
          a11::search::IndexLimits{.max_memory_bytes = 256 * 1024 * 1024,
                                   .max_workspace_bytes = 16 * 1024 * 1024,
                                   .work = &work}));
  a11::search::IndexSourceOptions options;
  options.input.max_bytes = 1024ULL * 1024 * 1024;
  const auto indexed = a11::search::IndexFile(input, 1, *builder, options);
  ABSL_RETURN_IF_ERROR(indexed.status);
  if (!indexed.complete()) {
    return absl::ResourceExhaustedError(
        "Input exceeds the index byte allowance");
  }
  ABSL_ASSIGN_OR_RETURN(auto snapshot, builder->Finish());
  ABSL_RETURN_IF_ERROR(snapshot.Checkpoint(checkpoint));
  std::printf("%llu bytes, %zu postings, %llu accounted storage bytes\n",
              static_cast<unsigned long long>(indexed.bytes_read),
              snapshot.posting_entries(),
              static_cast<unsigned long long>(snapshot.memory_bytes()));
  return {};
}

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "native_index INPUT CHECKPOINT\n");
    return 2;
  }
  const auto status = Run(argv[1], argv[2]);
  if (!status.ok()) {
    std::fprintf(stderr, "%s\n", status.ToString().c_str());
    return 1;
  }
  return 0;
}
