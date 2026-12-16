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
#if defined(A11_IO_HIGHWAY) && \
    (defined(__x86_64__) || defined(_M_X64) || defined(__i386__))
  if (backend == ByteBackend::kAuto && bytes.size() >= 128) {
    XorMaskHighway(bytes, rotated);
    return;
  }
#endif
  std::uint32_t word = 0;
  // memcpy preserves unaligned access and key byte order on either endian.
  std::memcpy(&word, rotated.data(), sizeof(word));
  size_t i = 0;
  for (; bytes.size() - i >= sizeof(word); i += sizeof(word)) {
    std::uint32_t value;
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
}  // namespace a11::io
