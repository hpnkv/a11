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
 * @brief Chunked zero-coalesce streaming builder for immutable a11::io::Buffer.
 *
 * Inspired by Folly's IOBufQueue preallocate/postallocate pattern, implemented
 * directly on top of uninitialized heap slabs and absl::MakeCordFromExternal.
 * Streaming unknown-length payloads avoids std::string's 2x geometric
 * realloc+copy spikes and zero-initialization overhead, transferring finished
 * slabs directly into an immutable a11::io::Buffer with zero full-buffer copy.
 */

#ifndef A11_IO_BUFFER_BUILDER_H_
#define A11_IO_BUFFER_BUILDER_H_

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/io/buffer.h"

namespace a11::io {

struct BufferBuilderOptions {
  /// Default slab allocation size for streaming assembly (clamped to
  /// [4 KiB, 16 MiB]).
  size_t slab_bytes = 64 * 1024;
  /// Tail fragments smaller than this threshold are copied into inline Cord
  /// storage on Finish() instead of pinning an entire slab allocation.
  size_t detach_tail_threshold = 512;
};

/// Single-owner streaming accumulator that writes directly into uninitialized
/// slabs and publishes finished slabs zero-copy into an immutable Buffer.
/// Thread-compatible (not internally synchronized).
class BufferBuilder {
 public:
  static constexpr size_t kMinSlabBytes = 4 * 1024;
  static constexpr size_t kMaxSlabBytes = 16 * 1024 * 1024;

  explicit BufferBuilder(BufferBuilderOptions options = {})
      : slab_bytes_(
            std::clamp(options.slab_bytes, kMinSlabBytes, kMaxSlabBytes)),
        detach_tail_threshold_(options.detach_tail_threshold) {}

  BufferBuilder(const BufferBuilder&) = delete;
  BufferBuilder& operator=(const BufferBuilder&) = delete;
  BufferBuilder(BufferBuilder&&) noexcept = default;
  BufferBuilder& operator=(BufferBuilder&&) noexcept = default;

  /// Returns a writable uninitialized span of length in [min_bytes, max_bytes]
  /// (or exactly min_bytes when max_bytes == 0). Flushes the active slab
  /// zero-copy into the accumulated Buffer when remaining tail space is below
  /// min_bytes. Any prior uncommitted Preallocate span is invalidated.
  absl::StatusOr<MutableBytes> Preallocate(size_t min_bytes,
                                           size_t max_bytes = 0) {
    if (min_bytes == 0) {
      prepared_ = 0;
      return MutableBytes{};
    }
    const size_t ceiling =
        max_bytes == 0 ? min_bytes : std::max(min_bytes, max_bytes);
    if (min_bytes > kMaxSlabBytes) {
      return absl::InvalidArgumentError(
          "Preallocate min_bytes exceeds 16 MiB slab ceiling");
    }
    const size_t available = slab_capacity_ - slab_used_;
    if (!slab_ || available < min_bytes) {
      FlushActiveSlab(/*final_flush=*/false);
      const size_t alloc_size = std::max(slab_bytes_, min_bytes);
      slab_ = std::make_unique_for_overwrite<char[]>(alloc_size);
      slab_capacity_ = alloc_size;
      slab_used_ = 0;
    }
    const size_t grant = std::min(slab_capacity_ - slab_used_, ceiling);
    prepared_ = grant;
    return MutableBytes(slab_.get() + slab_used_, grant);
  }

  /// Commits `written` bytes into the most recently Preallocate()d span.
  /// OutOfRange leaves logical state unchanged.
  absl::Status Postallocate(size_t written) {
    if (written > prepared_) {
      return absl::OutOfRangeError(
          "Postallocate exceeds prepared slab capacity");
    }
    slab_used_ += written;
    total_size_ += written;
    prepared_ = 0;
    return absl::OkStatus();
  }

  /// Appends borrowed bytes, packing small writes into the active slab to keep
  /// chunk count low.
  void Append(Bytes bytes) {
    prepared_ = 0;
    if (bytes.empty()) {
      return;
    }
    size_t offset = 0;
    while (offset < bytes.size()) {
      const size_t remaining = bytes.size() - offset;
      const size_t available = slab_capacity_ - slab_used_;
      if (!slab_ || available == 0) {
        FlushActiveSlab(/*final_flush=*/false);
        const size_t alloc_size = remaining > slab_bytes_
                                      ? std::min(remaining, kMaxSlabBytes)
                                      : slab_bytes_;
        slab_ = std::make_unique_for_overwrite<char[]>(alloc_size);
        slab_capacity_ = alloc_size;
        slab_used_ = 0;
      }
      const size_t take = std::min(remaining, slab_capacity_ - slab_used_);
      std::memcpy(slab_.get() + slab_used_, bytes.data() + offset, take);
      slab_used_ += take;
      total_size_ += take;
      offset += take;
    }
  }

  /// Appends an already-immutable Buffer zero-copy without coalescing.
  void Append(Buffer buffer) {
    prepared_ = 0;
    if (buffer.empty()) {
      return;
    }
    FlushActiveSlab(/*final_flush=*/false);
    total_size_ += buffer.size();
    output_.Append(std::move(buffer));
  }

  /// Publishes all accumulated bytes into an immutable Buffer and resets the
  /// builder. Active slabs are transferred zero-copy unless their used tail is
  /// small enough that detaching avoids pinning a large unused allocation.
  Buffer Finish() {
    prepared_ = 0;
    FlushActiveSlab(/*final_flush=*/true);
    Buffer result = std::move(output_);
    output_.Clear();
    total_size_ = 0;
    return result;
  }

  /// Discards all accumulated bytes and releases the active slab.
  void Clear() {
    output_.Clear();
    slab_.reset();
    slab_capacity_ = 0;
    slab_used_ = 0;
    prepared_ = 0;
    total_size_ = 0;
  }

  size_t size() const { return total_size_; }

  bool empty() const { return total_size_ == 0; }

 private:
  void FlushActiveSlab(bool final_flush) {
    if (!slab_ || slab_used_ == 0) {
      if (final_flush) {
        slab_.reset();
        slab_capacity_ = 0;
        slab_used_ = 0;
      }
      return;
    }
    const bool should_detach_copy = final_flush &&
                                    slab_used_ <= detach_tail_threshold_ &&
                                    slab_used_ * 4 < slab_capacity_;
    if (should_detach_copy) {
      output_.Append(Bytes(slab_.get(), slab_used_));
      slab_.reset();
    } else {
      output_.Append(BufferFromOwned(std::move(slab_), slab_used_));
    }
    slab_capacity_ = 0;
    slab_used_ = 0;
  }

  size_t slab_bytes_ = 64 * 1024;
  size_t detach_tail_threshold_ = 512;
  Buffer output_;
  std::unique_ptr<char[]> slab_;
  size_t slab_capacity_ = 0;
  size_t slab_used_ = 0;
  size_t prepared_ = 0;
  size_t total_size_ = 0;
};

}  // namespace a11::io

#endif  // A11_IO_BUFFER_BUILDER_H_
