// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef THREAD_INTERNAL_STRIPED_RW_LOCK_H_
#define THREAD_INTERNAL_STRIPED_RW_LOCK_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>

#include <absl/base/nullability.h>

namespace thread::internal {

// Cache-line-striped reader-writer lock for read-mostly registries.
//
// Readers touch only a thread-local stripe (no shared cache-line contention
// across cores and no OS syscalls on uncontended reads). Writers serialize via
// `write_mu_` and claim every stripe in order; readers must hold the read lock
// only for short, non-blocking lookups (never blocking on fiber/OS waits).
class StripedRwLock {
 public:
  static constexpr size_t kStripes = 32;
  static constexpr size_t kCacheLine = 128;

  StripedRwLock() = default;
  StripedRwLock(const StripedRwLock&) = delete;
  StripedRwLock& operator=(const StripedRwLock&) = delete;

  size_t ReadLock() noexcept {
    const size_t stripe = ThreadStripe();
    std::atomic<std::int32_t>& slot = stripes_[stripe].readers;
    std::int32_t current = slot.load(std::memory_order_relaxed);
    for (;;) {
      if (current >= 0) {
        if (slot.compare_exchange_weak(current, current + 1,
                                       std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
          return stripe;
        }
      } else {
        std::this_thread::yield();
        current = slot.load(std::memory_order_relaxed);
      }
    }
  }

  void ReadUnlock(size_t stripe) noexcept {
    stripes_[stripe].readers.fetch_sub(1, std::memory_order_release);
  }

  void WriteLock() noexcept {
    write_mu_.lock();
    for (Stripe& stripe : stripes_) {
      std::int32_t expected = 0;
      while (!stripe.readers.compare_exchange_weak(
          expected, -1, std::memory_order_acquire, std::memory_order_relaxed)) {
        expected = 0;
        std::this_thread::yield();
      }
    }
  }

  void WriteUnlock() noexcept {
    for (Stripe& stripe : stripes_) {
      stripe.readers.store(0, std::memory_order_release);
    }
    write_mu_.unlock();
  }

 private:
  struct alignas(kCacheLine) Stripe {
    std::atomic<std::int32_t> readers{0};
  };

  static size_t ThreadStripe() noexcept {
    static std::atomic<size_t> next_stripe{0};
    thread_local const size_t stripe =
        next_stripe.fetch_add(1, std::memory_order_relaxed) & (kStripes - 1);
    return stripe;
  }

  std::mutex write_mu_;
  std::array<Stripe, kStripes> stripes_;
};

class StripedReadLockGuard {
 public:
  explicit StripedReadLockGuard(StripedRwLock* absl_nonnull lock) noexcept
      : lock_(lock), stripe_(lock->ReadLock()) {}

  ~StripedReadLockGuard() { lock_->ReadUnlock(stripe_); }

  StripedReadLockGuard(const StripedReadLockGuard&) = delete;
  StripedReadLockGuard& operator=(const StripedReadLockGuard&) = delete;

 private:
  StripedRwLock* absl_nonnull const lock_;
  const size_t stripe_;
};

class StripedWriteLockGuard {
 public:
  explicit StripedWriteLockGuard(StripedRwLock* absl_nonnull lock) noexcept
      : lock_(lock) {
    lock_->WriteLock();
  }

  ~StripedWriteLockGuard() { lock_->WriteUnlock(); }

  StripedWriteLockGuard(const StripedWriteLockGuard&) = delete;
  StripedWriteLockGuard& operator=(const StripedWriteLockGuard&) = delete;

 private:
  StripedRwLock* absl_nonnull const lock_;
};

}  // namespace thread::internal

#endif  // THREAD_INTERNAL_STRIPED_RW_LOCK_H_
