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

#ifndef A11_SEARCH_INTERNAL_SCAN_H_
#define A11_SEARCH_INTERNAL_SCAN_H_
#include <string>

#include "a11/io/internal/record_reader.h"
#include "a11/search/scan.h"

namespace a11::search::internal {
// Scratch belongs to one search worker and expires after that operation drains.
struct ScanScratch {
  io::internal::RecordScratch records;
  std::string tail;
  std::string bridge;
  std::string materialized;
};

ScanResult ScanWithScratch(io::Source& source, const Query& query,
                           Visitor visit, const ScanOptions& options,
                           std::string_view identity, ScanScratch& scratch);
}  // namespace a11::search::internal
#endif  // A11_SEARCH_INTERNAL_SCAN_H_
