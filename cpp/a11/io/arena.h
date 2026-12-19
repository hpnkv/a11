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
 * @brief Monotonic slab arena allocator for derived metadata and scratch data.
 *
 * Inspired by Folly's Arena: bump-pointer allocation over exponentially growing
 * slabs with O(slabs) bulk Reset()/Release(). Designed for immutable derived
 * publications (syntax spans, diff rows, text runs) and per-frame scratch
 * buffers to cut allocator fragmentation and teardown cost.
 */

#ifndef A11_IO_ARENA_H_
#define A11_IO_ARENA_H_

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

namespace a11::io {

struct MonotonicArenaOptions {
  size_t initial_slab_bytes = 4 * 1024;
  size_t max_slab_bytes = 1024 * 1024;
  size_t max_total_bytes = std::numeric_limits<size_t>::max();
};

/// Single-owner monotonic bump-pointer allocator. All allocations remain valid
/// until Reset(), Release(), or destruction. Supports trivially-destructible
/// objects and typed arrays with O(slabs) teardown and optional byte budgets.
class MonotonicArena {
 public:
  explicit MonotonicArena(MonotonicArenaOptions options = {})
      : initial_slab_bytes_(std::clamp<size_t>(options.initial_slab_bytes, 256,
                                               16 * 1024 * 1024)),
        max_slab_bytes_(std::max(
            initial_slab_bytes_,
            std::min<size_t>(options.max_slab_bytes, 64 * 1024 * 1024))),
        max_total_bytes_(options.max_total_bytes) {}

  MonotonicArena(const MonotonicArena&) = delete;
  MonotonicArena& operator=(const MonotonicArena&) = delete;

  MonotonicArena(MonotonicArena&& other) noexcept
      : initial_slab_bytes_(other.initial_slab_bytes_),
        max_slab_bytes_(other.max_slab_bytes_),
        max_total_bytes_(other.max_total_bytes_),
        slabs_(std::move(other.slabs_)),
        current_(std::exchange(other.current_, nullptr)),
        end_(std::exchange(other.end_, nullptr)),
        allocated_bytes_(std::exchange(other.allocated_bytes_, 0)),
        used_bytes_(std::exchange(other.used_bytes_, 0)) {}

  MonotonicArena& operator=(MonotonicArena&& other) noexcept {
    if (this != &other) {
      Release();
      initial_slab_bytes_ = other.initial_slab_bytes_;
      max_slab_bytes_ = other.max_slab_bytes_;
      max_total_bytes_ = other.max_total_bytes_;
      slabs_ = std::move(other.slabs_);
      current_ = std::exchange(other.current_, nullptr);
      end_ = std::exchange(other.end_, nullptr);
      allocated_bytes_ = std::exchange(other.allocated_bytes_, 0);
      used_bytes_ = std::exchange(other.used_bytes_, 0);
    }
    return *this;
  }

  ~MonotonicArena() { Release(); }

  /// Allocates `bytes` aligned to `alignment` (must be a power of two).
  /// Returns ResourceExhausted when max_total_bytes would be exceeded.
  absl::StatusOr<void*> Allocate(size_t bytes,
                                 size_t alignment = alignof(std::max_align_t)) {
    if (alignment == 0 || !std::has_single_bit(alignment)) {
      return absl::InvalidArgumentError("Alignment must be a power of two");
    }
    if (bytes == 0) {
      bytes = 1;
    }
    if (current_ != nullptr) {
      const auto raw = reinterpret_cast<std::uintptr_t>(current_);
      const auto aligned = (raw + (alignment - 1)) & ~(alignment - 1);
      const size_t padding = static_cast<size_t>(aligned - raw);
      const auto remaining = static_cast<size_t>(end_ - current_);
      if (padding <= remaining && bytes <= remaining - padding) {
        current_ += padding + bytes;
        used_bytes_ += padding + bytes;
        return reinterpret_cast<void*>(aligned);
      }
    }
    // Need a new slab (or dedicated oversized block).
    const size_t growth =
        slabs_.empty() ? initial_slab_bytes_
                       : std::min(max_slab_bytes_,
                                  slabs_.back().capacity <= max_slab_bytes_ / 2
                                      ? slabs_.back().capacity * 2
                                      : max_slab_bytes_);
    const size_t slab_align = std::max(alignment, alignof(std::max_align_t));
    const size_t needed =
        bytes > std::numeric_limits<size_t>::max() - slab_align
            ? 0
            : bytes + (slab_align - 1);
    if (needed == 0) {
      return absl::ResourceExhaustedError("Arena allocation size overflow");
    }
    const bool oversized = bytes > max_slab_bytes_ / 2;
    const size_t block_bytes = oversized ? bytes : std::max(growth, bytes);
    if (block_bytes > max_total_bytes_ ||
        allocated_bytes_ > max_total_bytes_ - block_bytes) {
      return absl::ResourceExhaustedError("Arena byte budget exceeded");
    }
    auto* storage = static_cast<char*>(
        ::operator new(block_bytes, std::align_val_t{slab_align}));
    slabs_.push_back({storage, block_bytes, slab_align});
    allocated_bytes_ += block_bytes;
    used_bytes_ += bytes;
    if (!oversized) {
      current_ = storage + bytes;
      end_ = storage + block_bytes;
    }
    return storage;
  }

  /// Constructs a trivially-destructible value inside the arena.
  template <class T, class... Args>
  absl::StatusOr<T*> Create(Args&&... args) {
    static_assert(std::is_trivially_destructible_v<T>,
                  "MonotonicArena::Create requires trivially destructible T");
    auto raw = Allocate(sizeof(T), alignof(T));
    if (!raw.ok()) {
      return raw.status();
    }
    return ::new (*raw) T(std::forward<Args>(args)...);
  }

  /// Allocates an uninitialized array of trivially-destructible T.
  template <class T>
  absl::StatusOr<std::span<T>> AllocateArray(size_t count) {
    static_assert(
        std::is_trivially_destructible_v<T>,
        "MonotonicArena::AllocateArray requires trivially destructible T");
    if (count == 0) {
      return std::span<T>{};
    }
    if (count > std::numeric_limits<size_t>::max() / sizeof(T)) {
      return absl::ResourceExhaustedError("Arena array size overflow");
    }
    auto raw = Allocate(count * sizeof(T), alignof(T));
    if (!raw.ok()) {
      return raw.status();
    }
    return std::span<T>(static_cast<T*>(*raw), count);
  }

  /// Rewinds the arena for reuse, retaining the largest standard slab and
  /// freeing all other slabs in O(slabs). Invalidates all prior pointers.
  void Reset() {
    if (slabs_.empty()) {
      current_ = nullptr;
      end_ = nullptr;
      used_bytes_ = 0;
      return;
    }
    size_t keep_index = slabs_.size();
    for (size_t i = 0; i < slabs_.size(); ++i) {
      if (slabs_[i].capacity <= max_slab_bytes_ &&
          (keep_index == slabs_.size() ||
           slabs_[i].capacity > slabs_[keep_index].capacity)) {
        keep_index = i;
      }
    }
    Slab retained{};
    if (keep_index < slabs_.size()) {
      retained = slabs_[keep_index];
    }
    for (size_t i = 0; i < slabs_.size(); ++i) {
      if (i == keep_index) {
        continue;
      }
      ::operator delete(slabs_[i].data, std::align_val_t{slabs_[i].alignment});
    }
    slabs_.clear();
    if (retained.data != nullptr) {
      slabs_.push_back(retained);
      current_ = retained.data;
      end_ = retained.data + retained.capacity;
      allocated_bytes_ = retained.capacity;
    } else {
      current_ = nullptr;
      end_ = nullptr;
      allocated_bytes_ = 0;
    }
    used_bytes_ = 0;
  }

  /// Releases all slabs back to the allocator. Invalidates all prior pointers.
  void Release() {
    for (const auto& slab : slabs_) {
      ::operator delete(slab.data, std::align_val_t{slab.alignment});
    }
    slabs_.clear();
    current_ = nullptr;
    end_ = nullptr;
    allocated_bytes_ = 0;
    used_bytes_ = 0;
  }

  size_t allocated_bytes() const { return allocated_bytes_; }

  size_t used_bytes() const { return used_bytes_; }

  size_t slab_count() const { return slabs_.size(); }

 private:
  struct Slab {
    char* absl_nullable data = nullptr;
    size_t capacity = 0;
    size_t alignment = alignof(std::max_align_t);
  };

  size_t initial_slab_bytes_ = 4 * 1024;
  size_t max_slab_bytes_ = 1024 * 1024;
  size_t max_total_bytes_ = std::numeric_limits<size_t>::max();
  std::vector<Slab> slabs_;
  char* absl_nullable current_ = nullptr;
  char* absl_nullable end_ = nullptr;
  size_t allocated_bytes_ = 0;
  size_t used_bytes_ = 0;
};

}  // namespace a11::io

#endif  // A11_IO_ARENA_H_
