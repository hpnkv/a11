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

/**
 * @file
 * @brief Build sparse navigation metadata for an observed byte prefix.
 *
 * Append accepts consecutive segments without retaining source bytes. Locate
 * uses caller-provided positioned reads over that same immutable prefix.
 * Newline counts are exact observations; no final size or estimated total is
 * implied. Positions use one-based lines and byte columns, without text
 * decoding.
 */

#ifndef A11_IO_NAVIGATION_H_
#define A11_IO_NAVIGATION_H_

#include <vector>

#include "a11/io/source.h"

namespace a11::io {
struct TextPosition {
  Offset line = 1;
  Offset byte_column = 1;
};

/// Incremental sparse newline index. Appends extend an exact observed prefix.
/// Metadata is O(observed bytes / spacing); long records require no extra
/// space. Source identity and immutable revision are the caller's
/// responsibility.
class LineIndex {
 public:
  /// Spacing is a nonzero byte interval, independent of line length. A zero
  /// spacing is rejected by Append; source contents are never retained.
  explicit LineIndex(size_t spacing = 64 * 1024) : spacing_(spacing) {}

  /// Appends the next consecutive bytes of the same logical revision. The
  /// caller serializes appends and excludes concurrent Locate calls.
  absl::Status Append(Bytes bytes);

  Offset observed_bytes() const { return observed_; }

  Offset newlines() const { return newlines_; }

  size_t checkpoints() const { return checkpoints_.size(); }

  /// Maps a zero-based offset through observed_bytes(), including the observed
  /// EOF position, to one-based line/byte-column coordinates. Reads at most
  /// spacing bytes of the same immutable prefix. CR is an ordinary byte.
  absl::StatusOr<TextPosition> Locate(const RandomAccess& source, Offset offset,
                                      const Control& control = {}) const;

 private:
  struct Checkpoint {
    Offset offset = 0;
    Offset newlines = 0;
    Offset line_start = 0;
  };

  size_t spacing_;
  Offset observed_ = 0;
  Offset newlines_ = 0;
  Offset line_start_ = 0;
  std::vector<Checkpoint> checkpoints_{{}};
};
}  // namespace a11::io
#endif  // A11_IO_NAVIGATION_H_
