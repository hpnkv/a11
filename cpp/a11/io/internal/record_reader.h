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

#ifndef A11_IO_INTERNAL_RECORD_READER_H_
#define A11_IO_INTERNAL_RECORD_READER_H_
#include <string>

#include "a11/io/read_buffer.h"
#include "a11/io/source.h"

namespace a11::io::internal {
// One operation/worker owns scratch; resetting contents retains its capacity.
struct RecordScratch {
  ReadBuffer input;
  std::string pending;
};

RecordResult ReadRecords(
    Source& source, std::function<absl::StatusOr<bool>(const Record&)> visit,
    const RecordOptions& options, RecordScratch& scratch,
    bool count_records = true);
}  // namespace a11::io::internal
#endif  // A11_IO_INTERNAL_RECORD_READER_H_
