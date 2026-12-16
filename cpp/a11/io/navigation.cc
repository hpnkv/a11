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

#include "a11/io/navigation.h"

#include <algorithm>
#include <array>
#include <limits>

#include <absl/status/status_macros.h>

namespace a11::io {
absl::Status LineIndex::Append(Bytes bytes) {
  if (spacing_ == 0) {
    return absl::InvalidArgumentError("Zero checkpoint spacing");
  }
  if (bytes.size() > std::numeric_limits<Offset>::max() - observed_) {
    return absl::OutOfRangeError("Navigation offset overflow");
  }
  while (!bytes.empty()) {
    const size_t n = std::min(
        bytes.size(), spacing_ - static_cast<size_t>(observed_ % spacing_));
    const Bytes part = bytes.substr(0, n);
    newlines_ += CountByte(part, '\n');
    const size_t last = part.rfind('\n');
    if (last != Bytes::npos) {
      line_start_ = observed_ + last + 1;
    }
    observed_ += n;
    bytes.remove_prefix(n);
    if (observed_ % spacing_ == 0) {
      // Store the preceding line start even when a line spans many checkpoints.
      checkpoints_.push_back({observed_, newlines_, line_start_});
    }
  }
  return absl::OkStatus();
}

absl::StatusOr<TextPosition> LineIndex::Locate(const RandomAccess& source,
                                               Offset offset,
                                               const Control& control) const {
  if (offset > observed_) {
    return absl::OutOfRangeError("Position is not observed");
  }
  const auto it =
      std::upper_bound(checkpoints_.begin(), checkpoints_.end(), offset,
                       [](Offset value, const Checkpoint& checkpoint) {
                         return value < checkpoint.offset;
                       });
  auto checkpoint = *std::prev(it);
  std::array<char, 4096> buffer{};
  while (checkpoint.offset < offset) {
    ABSL_RETURN_IF_ERROR(control.Check());
    const size_t request = static_cast<size_t>(
        std::min<Offset>(offset - checkpoint.offset, buffer.size()));
    ABSL_ASSIGN_OR_RETURN(
        size_t n,
        source.ReadAt(checkpoint.offset, MutableBytes(buffer.data(), request)));
    if (n == 0 || n > request) {
      return absl::DataLossError("Source does not contain indexed prefix");
    }
    Bytes part(buffer.data(), n);
    checkpoint.newlines += CountByte(part, '\n');
    const size_t last = part.rfind('\n');
    if (last != Bytes::npos) {
      checkpoint.line_start = checkpoint.offset + last + 1;
    }
    checkpoint.offset += n;
  }
  if (checkpoint.newlines == std::numeric_limits<Offset>::max() ||
      offset - checkpoint.line_start == std::numeric_limits<Offset>::max()) {
    return absl::OutOfRangeError("Text coordinate overflow");
  }
  return TextPosition{checkpoint.newlines + 1,
                      offset - checkpoint.line_start + 1};
}
}  // namespace a11::io
