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
 * @brief Reuse singularly owned writable storage across sequential reads.
 */
#ifndef A11_IO_READ_BUFFER_H_
#define A11_IO_READ_BUFFER_H_
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include <absl/status/status.h>

namespace a11::io {
/// Thread-compatible reusable storage. Prepare discards logical contents and
/// invalidates all previous views, even when its allocation remains in place.
/// Commit publishes at most the prepared length. No bytes are shared or copied;
/// growth allocates uninitialized storage. Destruction releases the allocation.
class ReadBuffer {
 public:
  ReadBuffer() = default;

  ReadBuffer(ReadBuffer&& other) noexcept
      : storage_(std::move(other.storage_)),
        capacity_(std::exchange(other.capacity_, 0)),
        prepared_(std::exchange(other.prepared_, 0)),
        size_(std::exchange(other.size_, 0)) {}

  ReadBuffer& operator=(ReadBuffer&& other) noexcept {
    if (this != &other) {
      storage_ = std::move(other.storage_);
      capacity_ = std::exchange(other.capacity_, 0);
      prepared_ = std::exchange(other.prepared_, 0);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }

  /// Returns exactly bytes writable characters; contents are uninitialized.
  /// May allocate. Capacity is retained when sufficient. The caller bounds
  /// requested storage and drains prior native reads before reusing it.
  std::span<char> Prepare(size_t bytes) {
    if (bytes > capacity_) {
      storage_ = std::make_unique_for_overwrite<char[]>(bytes);
      capacity_ = bytes;
    }
    prepared_ = bytes;
    size_ = 0;
    return {storage_.get(), bytes};
  }

  /// Sets the logical length after the producer initializes those bytes.
  /// OutOfRange leaves the prior logical length unchanged. Commit supplies
  /// bounds checking, without interthread publication or synchronization.
  absl::Status Commit(size_t bytes) {
    if (bytes > prepared_) {
      return absl::OutOfRangeError("Read exceeds prepared storage");
    }
    size_ = bytes;
    return absl::OkStatus();
  }

  /// Borrows committed contents; Prepare, Release, move and destruction
  /// invalidate the view. A pending read still owns its writable span.
  std::string_view bytes() const {
    return size_ == 0 ? std::string_view{}
                      : std::string_view(storage_.get(), size_);
  }

  size_t capacity() const { return capacity_; }

  /// Invalidates all views and releases backing storage.
  void Release() { *this = ReadBuffer{}; }

 private:
  std::unique_ptr<char[]> storage_;
  size_t capacity_ = 0;
  size_t prepared_ = 0;
  size_t size_ = 0;
};
}  // namespace a11::io
#endif  // A11_IO_READ_BUFFER_H_
