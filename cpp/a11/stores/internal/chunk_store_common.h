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
 * @brief
 *   Helpers shared by the ChunkStore backends.
 *
 * These are implementation details of `a11::stores`, not public API. They exist
 * because every backend needs the same four things -- an inline completion
 * wrapper, a deadline-honoring wait, the Put()-in-terms-of-PutMany() adapter,
 * and environment parsing for its options struct -- and three near-identical
 * copies is two too many.
 */

#ifndef A11_STORES_INTERNAL_CHUNK_STORE_COMMON_H_
#define A11_STORES_INTERNAL_CHUNK_STORE_COMMON_H_

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/exception_guard.h"
#include "a11/internal/environment.h"
#include "thread/select.h"
#include "thread/selectables.h"

namespace a11::stores::internal {

/**
 * @brief
 *   Compact FIFO queue with a 1-element inline fast path spilling to a
 *   power-of-two circular ring buffer.
 *
 * Avoids `std::deque`'s eager 4 KiB block allocation for small/unary queues
 * while guaranteeing strict O(1) `pop_front()` with zero O(N) compaction
 * shifts under mutexes.
 */
template <typename T, size_t InlineCapacity = 2>
class SmallFifo {
 public:
  SmallFifo() = default;

  SmallFifo(const SmallFifo&) = delete;
  SmallFifo& operator=(const SmallFifo&) = delete;

  SmallFifo(SmallFifo&& other) noexcept
      : data_(other.data_),
        capacity_(other.capacity_),
        head_(other.head_),
        count_(other.count_) {
    if (other.data_ == nullptr && other.count_ == 1) {
      std::construct_at(InlinePtr(), std::move(*other.InlinePtr()));
      std::destroy_at(other.InlinePtr());
    }
    other.data_ = nullptr;
    other.capacity_ = 0;
    other.head_ = 0;
    other.count_ = 0;
  }

  SmallFifo& operator=(SmallFifo&& other) noexcept {
    if (this == &other) {
      return *this;
    }
    reset();
    data_ = other.data_;
    capacity_ = other.capacity_;
    head_ = other.head_;
    count_ = other.count_;
    if (other.data_ == nullptr && other.count_ == 1) {
      std::construct_at(InlinePtr(), std::move(*other.InlinePtr()));
      std::destroy_at(other.InlinePtr());
    }
    other.data_ = nullptr;
    other.capacity_ = 0;
    other.head_ = 0;
    other.count_ = 0;
    return *this;
  }

  ~SmallFifo() { reset(); }

  [[nodiscard]] bool empty() const { return count_ == 0; }

  [[nodiscard]] size_t size() const { return count_; }

  [[nodiscard]] size_t capacity() const {
    return data_ == nullptr ? 1 : capacity_;
  }

  T& front() { return data_ == nullptr ? *InlinePtr() : data_[head_]; }

  const T& front() const {
    return data_ == nullptr ? *InlinePtr() : data_[head_];
  }

  T& operator[](size_t index) {
    return data_ == nullptr ? *InlinePtr()
                            : data_[(head_ + index) & (capacity_ - 1)];
  }

  const T& operator[](size_t index) const {
    return data_ == nullptr ? *InlinePtr()
                            : data_[(head_ + index) & (capacity_ - 1)];
  }

  void push_back(T value) { emplace_back(std::move(value)); }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (data_ == nullptr) {
      if (count_ == 0) {
        T* slot = std::construct_at(InlinePtr(), std::forward<Args>(args)...);
        count_ = 1;
        return *slot;
      }
      SpillInlineToRing();
    } else if (count_ == capacity_) {
      GrowRing();
    }
    const size_t tail = (head_ + count_) & (capacity_ - 1);
    T* slot = std::construct_at(data_ + tail, std::forward<Args>(args)...);
    ++count_;
    return *slot;
  }

  void push_front(T value) {
    if (data_ == nullptr) {
      if (count_ == 0) {
        std::construct_at(InlinePtr(), std::move(value));
        count_ = 1;
        return;
      }
      SpillInlineToRing();
    } else if (count_ == capacity_) {
      GrowRing();
    }
    head_ = (head_ - 1) & (capacity_ - 1);
    std::construct_at(data_ + head_, std::move(value));
    ++count_;
  }

  void pop_front() {
    if (data_ == nullptr) {
      std::destroy_at(InlinePtr());
      count_ = 0;
      return;
    }
    std::destroy_at(data_ + head_);
    --count_;
    if (count_ == 0) {
      head_ = 0;
    } else {
      head_ = (head_ + 1) & (capacity_ - 1);
    }
  }

  void clear() {
    if (data_ == nullptr) {
      if (count_ == 1) {
        std::destroy_at(InlinePtr());
        count_ = 0;
      }
      return;
    }
    const size_t mask = capacity_ - 1;
    for (size_t index = 0; index < count_; ++index) {
      std::destroy_at(data_ + ((head_ + index) & mask));
    }
    head_ = 0;
    count_ = 0;
  }

  void reset() {
    clear();
    if (data_ != nullptr) {
      std::allocator<T>().deallocate(data_, capacity_);
      data_ = nullptr;
      capacity_ = 0;
    }
  }

  template <bool Const>
  class Iterator {
   public:
    using Owner = std::conditional_t<Const, const SmallFifo, SmallFifo>;
    using Reference = std::conditional_t<Const, const T&, T&>;

    Iterator(Owner* absl_nonnull owner, size_t offset)
        : owner_(owner), offset_(offset) {}

    Reference operator*() const { return (*owner_)[offset_]; }

    Iterator& operator++() {
      ++offset_;
      return *this;
    }

    friend bool operator==(const Iterator& lhs, const Iterator& rhs) {
      return lhs.offset_ == rhs.offset_;
    }

    friend bool operator!=(const Iterator& lhs, const Iterator& rhs) {
      return lhs.offset_ != rhs.offset_;
    }

   private:
    Owner* absl_nonnull owner_;
    size_t offset_;
  };

  using iterator = Iterator<false>;
  using const_iterator = Iterator<true>;

  iterator begin() { return {this, 0}; }

  iterator end() { return {this, count_}; }

  const_iterator begin() const { return {this, 0}; }

  const_iterator end() const { return {this, count_}; }

 private:
  static constexpr size_t InitialRingCapacity() {
    size_t cap = 4;
    while (cap < InlineCapacity) {
      cap *= 2;
    }
    return cap;
  }

  T* absl_nonnull InlinePtr() {
    return std::launder(reinterpret_cast<T*>(inline_storage_));
  }

  const T* absl_nonnull InlinePtr() const {
    return std::launder(reinterpret_cast<const T*>(inline_storage_));
  }

  void SpillInlineToRing() {
    constexpr size_t kNewCapacity = InitialRingCapacity();
    T* new_data = std::allocator<T>().allocate(kNewCapacity);
    std::construct_at(new_data, std::move(*InlinePtr()));
    std::destroy_at(InlinePtr());
    data_ = new_data;
    capacity_ = kNewCapacity;
    head_ = 0;
  }

  void GrowRing() {
    const size_t new_capacity = capacity_ * 2;
    T* new_data = std::allocator<T>().allocate(new_capacity);
    const size_t mask = capacity_ - 1;
    for (size_t index = 0; index < count_; ++index) {
      T* src = data_ + ((head_ + index) & mask);
      std::construct_at(new_data + index, std::move(*src));
      std::destroy_at(src);
    }
    std::allocator<T>().deallocate(data_, capacity_);
    data_ = new_data;
    capacity_ = new_capacity;
    head_ = 0;
  }

  alignas(T) std::byte inline_storage_[sizeof(T)];
  T* absl_nullable data_ = nullptr;
  size_t capacity_ = 0;
  size_t head_ = 0;
  size_t count_ = 0;
};

/**
 * @brief
 *   Zero-inline-footprint FIFO queue backed by a power-of-two circular ring
 *   buffer.
 *
 * Suitable for queues that are empty in the common case (e.g. backpressure
 * pending queues) without paying `std::deque`'s 4 KiB first-push allocation
 * and with strict O(1) `pop_front()` (zero O(N) compaction shifts).
 */
template <typename T>
class CompactFifo {
 public:
  CompactFifo() = default;

  CompactFifo(const CompactFifo&) = delete;
  CompactFifo& operator=(const CompactFifo&) = delete;

  CompactFifo(CompactFifo&& other) noexcept
      : data_(other.data_),
        capacity_(other.capacity_),
        head_(other.head_),
        count_(other.count_) {
    other.data_ = nullptr;
    other.capacity_ = 0;
    other.head_ = 0;
    other.count_ = 0;
  }

  CompactFifo& operator=(CompactFifo&& other) noexcept {
    if (this == &other) {
      return *this;
    }
    reset();
    data_ = other.data_;
    capacity_ = other.capacity_;
    head_ = other.head_;
    count_ = other.count_;
    other.data_ = nullptr;
    other.capacity_ = 0;
    other.head_ = 0;
    other.count_ = 0;
    return *this;
  }

  ~CompactFifo() { reset(); }

  [[nodiscard]] bool empty() const { return count_ == 0; }

  [[nodiscard]] size_t size() const { return count_; }

  [[nodiscard]] size_t capacity() const { return capacity_; }

  T& front() { return data_[head_]; }

  const T& front() const { return data_[head_]; }

  T& operator[](size_t index) {
    return data_[(head_ + index) & (capacity_ - 1)];
  }

  const T& operator[](size_t index) const {
    return data_[(head_ + index) & (capacity_ - 1)];
  }

  void push_back(T value) { emplace_back(std::move(value)); }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (count_ == capacity_) {
      Grow();
    }
    const size_t tail = (head_ + count_) & (capacity_ - 1);
    T* slot = std::construct_at(data_ + tail, std::forward<Args>(args)...);
    ++count_;
    return *slot;
  }

  void push_front(T value) {
    if (count_ == capacity_) {
      Grow();
    }
    head_ = (head_ - 1) & (capacity_ - 1);
    std::construct_at(data_ + head_, std::move(value));
    ++count_;
  }

  void pop_front() {
    std::destroy_at(data_ + head_);
    --count_;
    if (count_ == 0) {
      head_ = 0;
    } else {
      head_ = (head_ + 1) & (capacity_ - 1);
    }
  }

  void clear() {
    if (data_ == nullptr) {
      return;
    }
    const size_t mask = capacity_ - 1;
    for (size_t index = 0; index < count_; ++index) {
      std::destroy_at(data_ + ((head_ + index) & mask));
    }
    head_ = 0;
    count_ = 0;
  }

  void reset() {
    clear();
    if (data_ != nullptr) {
      std::allocator<T>().deallocate(data_, capacity_);
      data_ = nullptr;
      capacity_ = 0;
    }
  }

  template <bool Const>
  class Iterator {
   public:
    using Owner = std::conditional_t<Const, const CompactFifo, CompactFifo>;
    using Reference = std::conditional_t<Const, const T&, T&>;

    Iterator(Owner* absl_nonnull owner, size_t offset)
        : owner_(owner), offset_(offset) {}

    Reference operator*() const { return (*owner_)[offset_]; }

    Iterator& operator++() {
      ++offset_;
      return *this;
    }

    friend bool operator==(const Iterator& lhs, const Iterator& rhs) {
      return lhs.offset_ == rhs.offset_;
    }

    friend bool operator!=(const Iterator& lhs, const Iterator& rhs) {
      return lhs.offset_ != rhs.offset_;
    }

   private:
    Owner* absl_nonnull owner_;
    size_t offset_;
  };

  using iterator = Iterator<false>;
  using const_iterator = Iterator<true>;

  iterator begin() { return {this, 0}; }

  iterator end() { return {this, count_}; }

  const_iterator begin() const { return {this, 0}; }

  const_iterator end() const { return {this, count_}; }

 private:
  static constexpr size_t kInitialCapacity = 4;

  void Grow() {
    const size_t new_capacity =
        capacity_ == 0 ? kInitialCapacity : capacity_ * 2;
    T* new_data = std::allocator<T>().allocate(new_capacity);
    if (data_ != nullptr) {
      const size_t mask = capacity_ - 1;
      for (size_t index = 0; index < count_; ++index) {
        T* src = data_ + ((head_ + index) & mask);
        std::construct_at(new_data + index, std::move(*src));
        std::destroy_at(src);
      }
      std::allocator<T>().deallocate(data_, capacity_);
    }
    data_ = new_data;
    capacity_ = new_capacity;
    head_ = 0;
  }

  T* absl_nullable data_ = nullptr;
  size_t capacity_ = 0;
  size_t head_ = 0;
  size_t count_ = 0;
};

/**
 * @brief
 *   Run @p operation on the calling thread and wrap its result in a ready
 *   Future, converting any escaping exception into an `UnknownError`.
 *
 * Use this for backend operations that never block. Operations that can block
 * belong on `a11::Submit` instead, so they do not stall the caller.
 *
 * @param operation
 *   A callable returning `absl::StatusOr<T>` (or something convertible to it).
 * @return
 *   An already-completed Future carrying the operation's result.
 */
template <typename T, typename F>
a11::Future<T> CompleteInline(F&& operation) {
  // Guarded in the translation unit that supplied the operation -- a store
  // backend's own -- which is where a throwing one would have to be caught. See
  // a11/exception_guard.h.
  absl::StatusOr<T> result;
  const absl::Status raised = exception_guard::Attempt(
      [&] { result = std::forward<F>(operation)(); }, "Chunk store operation");
  if (!raised.ok()) {
    return a11::FailedFuture<T>(raised);
  }
  return a11::CompletedFuture<T>(std::move(result));
}

/**
 * @brief
 *   Block the calling fiber until @p changed fires, the fiber is cancelled, or
 *   @p deadline elapses.
 *
 * The event must be snapshotted *before* the state check that decided a wait
 * was necessary; because PermanentEvent latches and is replaced per generation,
 * that ordering is what closes the lost-wakeup window.
 *
 * @param changed
 *   The generation event snapshotted before the state check.
 * @param deadline
 *   The absolute time after which the wait gives up.
 * @param message
 *   The message for the DeadlineExceededError, describing what was awaited.
 * @return
 *   OK when the event fired, `CancelledError` when the fiber was cancelled, or
 *   `DeadlineExceededError` carrying @p message.
 */
inline absl::Status WaitForChange(
    const std::shared_ptr<thread::PermanentEvent>& changed, absl::Time deadline,
    std::string_view message) {
  const int selected =
      thread::SelectUntil(deadline, {thread::OnCancel(), changed->OnEvent()});
  if (selected == 0) {
    return absl::CancelledError("Chunk store operation was cancelled");
  }
  if (selected < 0) {
    return absl::DeadlineExceededError(message);
  }
  return absl::OkStatus();
}

/**
 * @brief
 *   Implement `ChunkStore::Put()` by delegating to a backend's `PutMany()`.
 *
 * @param put_many
 *   The backend's batch writer, invoked with a single-element batch.
 * @param fragment
 *   The fragment to append.
 * @param backend_name
 *   Backend name used in the diagnostic when the batch misbehaves.
 * @return
 *   An awaitable resolving with the sequence number assigned to @p fragment.
 */
template <typename PutManyFn>
a11::Future<std::uint32_t> PutOneViaPutMany(PutManyFn&& put_many,
                                            data::NodeFragment fragment,
                                            std::string_view backend_name) {
  std::vector<data::NodeFragment> fragments;
  fragments.push_back(std::move(fragment));
  return a11::Then(
      std::forward<PutManyFn>(put_many)(std::move(fragments)),
      [name = std::string(backend_name)](
          const absl::StatusOr<std::vector<std::uint32_t>>& seqs)
          -> absl::StatusOr<std::uint32_t> {
        if (!seqs.ok()) {
          return seqs.status();
        }
        if (seqs->size() != 1) {
          return absl::DataLossError(absl::StrCat(
              name, " PutMany did not return exactly one sequence"));
        }
        return seqs->front();
      });
}

/**
 * @brief Read an environment variable, or nullopt when it is unset.
 *
 * @param name
 *   The environment variable name.
 * @return
 *   The value, or nullopt when the variable is not present.
 */
using ::a11::internal::EnvironmentValue;

/**
 * @brief Parse a whole environment value as a non-negative size.
 *
 * The entire value must be consumed, so trailing text is an error rather than
 * being silently ignored.
 *
 * @param value
 *   The raw environment value.
 * @param name
 *   The variable name, used in the error message.
 * @return
 *   The parsed size, or `InvalidArgumentError`.
 */
inline absl::StatusOr<size_t> ParseEnvironmentSize(std::string_view value,
                                                   std::string_view name) {
  if (value.empty()) {
    return absl::InvalidArgumentError(absl::StrCat(name, " is empty"));
  }
  size_t parsed = 0;
  const char* first = value.data();
  const char* last = first + value.size();
  const auto result = std::from_chars(first, last, parsed);
  if (result.ec != std::errc{} || result.ptr != last) {
    return absl::InvalidArgumentError(
        absl::StrCat(name, " is not a non-negative integer"));
  }
  return parsed;
}

/**
 * @brief Parse a whole environment value as a non-negative duration in millis.
 *
 * @param value
 *   The raw environment value.
 * @param name
 *   The variable name, used in the error message.
 * @return
 *   The parsed duration, or `InvalidArgumentError`.
 */
inline absl::StatusOr<absl::Duration> ParseEnvironmentMilliseconds(
    std::string_view value, std::string_view name) {
  ABSL_ASSIGN_OR_RETURN(const size_t parsed, ParseEnvironmentSize(value, name));
  return absl::Milliseconds(static_cast<std::int64_t>(parsed));
}

}  // namespace a11::stores::internal

#endif  // A11_STORES_INTERNAL_CHUNK_STORE_COMMON_H_
