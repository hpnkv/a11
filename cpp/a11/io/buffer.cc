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

#include "a11/io/buffer.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>

namespace a11::io {
absl::StatusOr<SegmentedView> SegmentedView::Create(
    std::span<const Bytes> segments) {
  SegmentedView view;
  for (Bytes segment : segments) {
    if (segment.empty()) {
      continue;
    }
    if (segment.size() > std::numeric_limits<Offset>::max() - view.size_) {
      return absl::OutOfRangeError("Segmented size overflow");
    }
    view.size_ += segment.size();
    view.segments_.push_back(segment);
    view.ends_.push_back(view.size_);
  }
  return view;
}

absl::StatusOr<Bytes> SegmentedView::At(Offset offset) const {
  if (offset > size_) {
    return absl::OutOfRangeError("Offset beyond end");
  }
  if (offset == size_) {
    return Bytes{};
  }
  // Exclusive prefix ends select the next segment at an exact boundary.
  const size_t i = static_cast<size_t>(
      std::upper_bound(ends_.begin(), ends_.end(), offset) - ends_.begin());
  const Offset begin = i == 0 ? 0 : ends_[i - 1];
  return segments_[i].substr(static_cast<size_t>(offset - begin));
}

absl::StatusOr<SegmentedView> SegmentedView::Slice(Offset offset,
                                                   Offset length) const {
  if (offset > size_ || length > size_ - offset) {
    return absl::OutOfRangeError("Slice beyond end");
  }
  std::vector<Bytes> parts;
  Cursor cursor(*this);
  ABSL_RETURN_IF_ERROR(cursor.Seek(offset));
  while (length != 0) {
    Bytes part = cursor.Peek();
    part = part.substr(
        0, static_cast<size_t>(std::min<Offset>(length, part.size())));
    parts.push_back(part);
    ABSL_RETURN_IF_ERROR(cursor.Advance(part.size()));
    length -= part.size();
  }
  return Create(parts);
}

absl::StatusOr<std::string> SegmentedView::Copy(Offset maximum_bytes) const {
  if (size_ > maximum_bytes || size_ > std::string{}.max_size()) {
    return absl::ResourceExhaustedError("Copy exceeds memory limit");
  }
  std::string result;
  result.reserve(static_cast<size_t>(size_));
  for (Bytes part : segments_) {
    result.append(part);
  }
  return result;
}

Bytes Cursor::Peek() const {
  return segment_ == view_.segments().size()
             ? Bytes{}
             : view_.segments()[segment_].substr(within_);
}

absl::Status Cursor::Advance(Offset count) {
  if (count > view_.size() - position_) {
    return absl::OutOfRangeError("Advance beyond end");
  }
  position_ += count;
  while (count != 0) {
    const size_t step =
        static_cast<size_t>(std::min<Offset>(count, Peek().size()));
    within_ += step;
    count -= step;
    if (within_ == view_.segments()[segment_].size()) {
      ++segment_;
      within_ = 0;
    }
  }
  return absl::OkStatus();
}

absl::Status Cursor::Seek(Offset offset) {
  if (offset > view_.size()) {
    return absl::OutOfRangeError("Seek beyond end");
  }
  position_ = offset;
  segment_ = static_cast<size_t>(
      std::upper_bound(view_.ends_.begin(), view_.ends_.end(), offset) -
      view_.ends_.begin());
  const Offset begin = segment_ == 0 ? 0 : view_.ends_[segment_ - 1];
  within_ = static_cast<size_t>(offset - begin);
  return absl::OkStatus();
}

#if defined(A11_IO_HIGHWAY)
size_t CountByteHighway(Bytes bytes, char byte);
size_t FindBytePairHighway(Bytes bytes, char first, char second,
                           size_t distance);
size_t FindAnyByteHighway(Bytes bytes, Bytes needles);
size_t CountUtf8CodepointsHighway(Bytes bytes);
bool IsAsciiNoTabsHighway(Bytes bytes);
size_t CommonPrefixLengthHighway(Bytes a, Bytes b);
size_t CommonSuffixLengthHighway(Bytes a, Bytes b);
#endif
std::string_view ByteAcceleration() {
#if defined(A11_IO_HIGHWAY)
  return "highway";
#else
  return "scalar";
#endif
}

#if defined(A11_IO_HIGHWAY)
void XorMaskHighway(MutableBytes bytes, const std::array<char, 4>& key);
#endif

void XorMask(MutableBytes bytes, const std::array<char, 4>& key, Offset offset,
             [[maybe_unused]] ByteBackend backend) {
  std::array<char, 4> rotated{};
  for (size_t i = 0; i < rotated.size(); ++i) {
    rotated[i] = key[(i + static_cast<size_t>(offset & 3U)) & 3U];
  }
#if defined(A11_IO_HIGHWAY) &&                                      \
    (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
     defined(__aarch64__) || defined(_M_ARM64))
  if (backend == ByteBackend::kAuto && bytes.size() >= 128) {
    XorMaskHighway(bytes, rotated);
    return;
  }
#endif
  std::uint32_t word = 0;
  // memcpy preserves unaligned access and key byte order on either endian.
  std::memcpy(&word, rotated.data(), sizeof(word));
  const std::uint64_t word64 = static_cast<std::uint64_t>(word) |
                               (static_cast<std::uint64_t>(word) << 32U);
  size_t i = 0;
  for (; bytes.size() - i >= sizeof(word64); i += sizeof(word64)) {
    std::uint64_t value = 0;
    std::memcpy(&value, bytes.data() + i, sizeof(value));
    value ^= word64;
    std::memcpy(bytes.data() + i, &value, sizeof(value));
  }
  for (; bytes.size() - i >= sizeof(word); i += sizeof(word)) {
    std::uint32_t value = 0;
    std::memcpy(&value, bytes.data() + i, sizeof(value));
    value ^= word;
    std::memcpy(bytes.data() + i, &value, sizeof(value));
  }
  for (; i < bytes.size(); ++i) {
    bytes[i] = static_cast<char>(static_cast<unsigned char>(bytes[i]) ^
                                 static_cast<unsigned char>(rotated[i & 3U]));
  }
}

size_t CountByte(Bytes bytes, char byte, [[maybe_unused]] ByteBackend backend) {
#if defined(A11_IO_HIGHWAY)
  if (backend == ByteBackend::kAuto && bytes.size() >= 128) {
    return CountByteHighway(bytes, byte);
  }
#endif
  return static_cast<size_t>(std::count(bytes.begin(), bytes.end(), byte));
}

size_t FindBytePair(Bytes bytes, char first, char second, size_t distance) {
  if (distance >= bytes.size()) {
    return Bytes::npos;
  }
#if defined(A11_IO_HIGHWAY)
  if (bytes.size() >= 128) {
    return FindBytePairHighway(bytes, first, second, distance);
  }
#endif
  const size_t candidates = bytes.size() - distance;
  size_t at = 0;
  while (at < candidates) {
    const size_t found = bytes.substr(0, candidates).find(first, at);
    if (found == Bytes::npos) {
      break;
    }
    if (bytes[found + distance] == second) {
      return found;
    }
    at = found + 1;
  }
  return Bytes::npos;
}

size_t FindAnyByte(Bytes bytes, Bytes needles,
                   [[maybe_unused]] ByteBackend backend) {
  if (needles.empty()) {
    return Bytes::npos;
  }
  if (needles.size() == 1) {
    return bytes.find(needles[0]);
  }
#if defined(A11_IO_HIGHWAY)
  if (backend == ByteBackend::kAuto && needles.size() <= 4 &&
      bytes.size() >= 128) {
    return FindAnyByteHighway(bytes, needles);
  }
#endif
  return bytes.find_first_of(needles);
}

Offset CountByte(const SegmentedView& bytes, char byte) {
  Offset count = 0;
  for (Bytes part : bytes.segments()) {
    count += CountByte(part, byte);
  }
  return count;
}

absl::StatusOr<Buffer> DetachedSlice(const Buffer& buffer, size_t offset,
                                     size_t length) {
  if (offset > buffer.size() || length > buffer.size() - offset) {
    return absl::OutOfRangeError("Detached slice beyond end");
  }
  const Buffer part = buffer.Subcord(offset, length);
  std::string copy;
  absl::CopyCordToString(part, &copy);
  return Buffer(std::move(copy));
}

absl::StatusOr<SegmentedView> SegmentedViewFromBuffer(const Buffer& buffer) {
  std::vector<Bytes> segments;
  for (Bytes chunk : buffer.Chunks()) {
    segments.push_back(chunk);
  }
  return SegmentedView::Create(segments);
}

absl::StatusOr<Bytes> BufferSliceOrCopy(const Buffer& buffer, size_t offset,
                                        size_t length,
                                        std::string* absl_nonnull scratch) {
  if (offset > buffer.size() || length > buffer.size() - offset) {
    return absl::OutOfRangeError("Buffer slice beyond end");
  }
  if (length == 0) {
    return Bytes{};
  }
  if (const auto flat = buffer.TryFlat(); flat.has_value()) {
    return flat->substr(offset, length);
  }
  // Seek directly into `buffer`'s own chunks instead of creating a temporary
  // Subcord: absl::Cord::Subcord inlines slices <= 15 bytes into its stack
  // object, so returning `sub.TryFlat()` after `sub` destructs dangles.
  auto it = buffer.char_begin();
  Buffer::Advance(&it, offset);
  const Bytes first = Buffer::ChunkRemaining(it);
  if (first.size() >= length) {
    return first.substr(0, length);
  }
  scratch->clear();
  scratch->reserve(length);
  size_t remaining = length;
  while (remaining > 0) {
    const Bytes chunk = Buffer::ChunkRemaining(it);
    const size_t take = std::min(remaining, chunk.size());
    scratch->append(chunk.data(), take);
    remaining -= take;
    if (remaining > 0) {
      Buffer::Advance(&it, take);
    }
  }
  return Bytes(*scratch);
}

size_t CountUtf8Codepoints(Bytes bytes, [[maybe_unused]] ByteBackend backend) {
#if defined(A11_IO_HIGHWAY)
  if (backend == ByteBackend::kAuto && bytes.size() >= 64) {
    return CountUtf8CodepointsHighway(bytes);
  }
#endif
  // Optimised 64-bit SWAR scalar fallback: count bytes where (b & 0xC0) != 0x80.
  const auto* ptr = reinterpret_cast<const std::uint8_t*>(bytes.data());
  const size_t n = bytes.size();
  size_t i = 0;
  size_t count = 0;
  for (; i + 8 <= n; i += 8) {
    std::uint64_t w = 0;
    std::memcpy(&w, ptr + i, sizeof(w));
    const std::uint64_t cont = w & ~(w << 1) & 0x8080808080808080ULL;
    count += 8U - static_cast<size_t>(std::popcount(cont));
  }
  for (; i < n; ++i) {
    if ((ptr[i] & 0xC0U) != 0x80U) {
      ++count;
    }
  }
  return count;
}

bool IsAsciiNoTabs(Bytes bytes, [[maybe_unused]] ByteBackend backend) {
#if defined(A11_IO_HIGHWAY)
  if (backend == ByteBackend::kAuto && bytes.size() >= 64) {
    return IsAsciiNoTabsHighway(bytes);
  }
#endif
  // Optimised 64-bit SWAR scalar fallback.
  const auto* ptr = reinterpret_cast<const std::uint8_t*>(bytes.data());
  const size_t n = bytes.size();
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    std::uint64_t w = 0;
    std::memcpy(&w, ptr + i, sizeof(w));
    if ((w & 0x8080808080808080ULL) != 0) {
      return false;
    }
    const std::uint64_t x = w ^ 0x0909090909090909ULL;
    if (((x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL) != 0) {
      return false;
    }
  }
  for (; i < n; ++i) {
    if (ptr[i] >= 0x80U || ptr[i] == '\t') {
      return false;
    }
  }
  return true;
}

size_t CommonPrefixLength(Bytes a, Bytes b,
                          [[maybe_unused]] ByteBackend backend) {
  const size_t limit = std::min(a.size(), b.size());
#if defined(A11_IO_HIGHWAY)
  if (backend == ByteBackend::kAuto && limit >= 64) {
    return CommonPrefixLengthHighway(a.substr(0, limit), b.substr(0, limit));
  }
#endif
  size_t i = 0;
  for (; i + 8 <= limit; i += 8) {
    std::uint64_t wa = 0;
    std::uint64_t wb = 0;
    std::memcpy(&wa, a.data() + i, sizeof(wa));
    std::memcpy(&wb, b.data() + i, sizeof(wb));
    if (wa != wb) {
      break;
    }
  }
  while (i < limit && a[i] == b[i]) {
    ++i;
  }
  return i;
}

size_t CommonSuffixLength(Bytes a, Bytes b,
                          [[maybe_unused]] ByteBackend backend) {
  const size_t limit = std::min(a.size(), b.size());
#if defined(A11_IO_HIGHWAY)
  if (backend == ByteBackend::kAuto && limit >= 64) {
    return CommonSuffixLengthHighway(a.substr(a.size() - limit),
                                     b.substr(b.size() - limit));
  }
#endif
  size_t matched = 0;
  while (matched + 8 <= limit) {
    std::uint64_t wa = 0;
    std::uint64_t wb = 0;
    std::memcpy(&wa, a.data() + a.size() - matched - 8, sizeof(wa));
    std::memcpy(&wb, b.data() + b.size() - matched - 8, sizeof(wb));
    if (wa != wb) {
      break;
    }
    matched += 8;
  }
  while (matched < limit &&
         a[a.size() - 1 - matched] == b[b.size() - 1 - matched]) {
    ++matched;
  }
  return matched;
}

bool HasLineLongerThan(Bytes bytes, size_t max_line_bytes,
                       [[maybe_unused]] ByteBackend backend) {
  size_t line_start = 0;
  while (line_start < bytes.size()) {
    const size_t nl = FindByte(bytes.substr(line_start), '\n');
    const size_t line_len =
        nl == Bytes::npos ? (bytes.size() - line_start) : nl;
    if (line_len > max_line_bytes) {
      return true;
    }
    if (nl == Bytes::npos) {
      break;
    }
    line_start += nl + 1;
  }
  return false;
}

bool HasLineLongerThan(const Buffer& buffer, size_t max_line_bytes,
                       [[maybe_unused]] ByteBackend backend) {
  size_t carry = 0;
  for (Bytes chunk : buffer.Chunks()) {
    size_t pos = 0;
    while (pos < chunk.size()) {
      const size_t nl = FindByte(chunk.substr(pos), '\n');
      if (nl == Bytes::npos) {
        const size_t rem = chunk.size() - pos;
        if (rem > max_line_bytes - carry) {
          return true;
        }
        carry += rem;
        break;
      }
      if (nl > max_line_bytes - carry) {
        return true;
      }
      carry = 0;
      pos += nl + 1;
    }
  }
  return false;
}
}  // namespace a11::io
