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
 * @brief Borrow contiguous bytes, retain Cord storage, and traverse segments.
 *
 * Bytes and MutableBytes borrow their backing memory. Buffer is Abseil Cord:
 * sharing retains ownership, not permission to mutate an aliased allocation.
 * Use DetachedSlice when a small retained slice should release a large parent.
 * SegmentedView copies descriptors and builds a prefix index; it never owns
 * bytes. All offsets are bytes. Operations neither start workers nor require
 * fibers.
 */

#ifndef A11_IO_BUFFER_H_
#define A11_IO_BUFFER_H_

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/statusor.h>
#include <absl/strings/cord.h>

namespace a11::io {

/// Logical byte position or extent, independent of native address-space size.
using Offset = std::uint64_t;
/// Borrowed bytes, including embedded NULs; no encoding is implied.
using Bytes = std::string_view;
/// Borrowed writable bytes; the caller supplies exclusive access.
using MutableBytes = std::span<char>;
/// Immutable retained storage. Copies and Subcord share backing allocations.
/// DetachedSlice copies bytes into an independent allocation.
using Buffer = absl::Cord;

/// Copies only segment descriptors and their prefix ends. Bytes remain
/// borrowed. Const operations support concurrent readers of immutable backing.
/// Moving or destroying a view invalidates cursors that refer to that view.
class SegmentedView {
 public:
  /// Drops empty segments and rejects uint64 extent overflow. Construction
  /// takes O(segments) time and descriptor storage; the input array may expire.
  static absl::StatusOr<SegmentedView> Create(std::span<const Bytes> segments);

  Offset size() const { return size_; }

  /// Returns the current segment's suffix in O(log segments). EOF is empty;
  /// an offset beyond EOF returns OutOfRange. The returned bytes stay borrowed.
  absl::StatusOr<Bytes> At(Offset offset) const;
  /// Copies the selected range's descriptors; backing remains borrowed.
  /// Rejects ranges beyond EOF, including arithmetic overflow.
  absl::StatusOr<SegmentedView> Slice(Offset offset, Offset length) const;

  std::span<const Bytes> segments() const { return segments_; }

  /// Explicitly copies all bytes, subject to an allocation limit.
  absl::StatusOr<std::string> Copy(Offset maximum_bytes) const;

 private:
  friend class Cursor;
  std::vector<Bytes> segments_;
  std::vector<Offset> ends_;
  Offset size_ = 0;
};

/// Borrows its view, which must remain at the same address for this lifetime.
/// Seek is O(log segments); Advance is O(segments crossed). Peek is O(1).
/// Independent cursors can traverse the same immutable view concurrently.
class Cursor {
 public:
  explicit Cursor(const SegmentedView& view) : view_(view) {}

  Offset position() const { return position_; }

  /// Remaining bytes in the current segment, or an empty view at EOF.
  Bytes Peek() const;
  /// Advances by count bytes. OutOfRange leaves the position unchanged.
  absl::Status Advance(Offset count);
  /// Selects any byte position through EOF; errors leave position unchanged.
  absl::Status Seek(Offset offset);

 private:
  const SegmentedView& view_;
  Offset position_ = 0;
  size_t segment_ = 0;
  size_t within_ = 0;
};

/// Uses libc's bounded byte discovery. Returns npos when absent.
inline size_t FindByte(Bytes bytes, char byte) {
  return bytes.find(byte);
}
/// Auto may dispatch to compiled acceleration; scalar forces the portable path.
enum class ByteBackend { kAuto, kScalar };
/// Finds the first byte belonging to needles; empty sets return npos. Views
/// remain borrowed through return. Sets of two to four bytes can use SIMD;
/// larger sets use the standard-library fallback, with exact accessible tails.
size_t FindAnyByte(Bytes bytes, Bytes needles,
                   ByteBackend backend = ByteBackend::kAuto);
/// Scalar override supports diagnostics and differential measurements.
size_t CountByte(Bytes bytes, char byte,
                 ByteBackend backend = ByteBackend::kAuto);
/// Describes compiled support ("highway" or "scalar"), not the target selected
/// for an individual operation or span size. The returned view is static.
std::string_view ByteAcceleration();
/// XORs a mutable region with a repeating four-byte key. Offset continues the
/// key across segments; it does not change the key's lifetime or retain bytes.
/// Handles unaligned spans and exact tails without reading outside the region.
void XorMask(MutableBytes bytes, const std::array<char, 4>& key,
             Offset offset = 0, ByteBackend backend = ByteBackend::kAuto);
/// Finds i with bytes[i] == first and bytes[i + distance] == second. Never
/// reads beyond bytes; returns npos when absent. SIMD dispatch occurs once per
/// span.
size_t FindBytePair(Bytes bytes, char first, char second, size_t distance);
Offset CountByte(const SegmentedView& bytes, char byte);
/// Copies the selected bytes into independent storage. This does not release
/// the caller's buffer or its other slices. Rejects a range beyond the buffer.
absl::StatusOr<Buffer> DetachedSlice(const Buffer& buffer, size_t offset,
                                     size_t length);

}  // namespace a11::io
#endif  // A11_IO_BUFFER_H_
