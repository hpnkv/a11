// Copyright 2026 The Action Engine Authors.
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

#ifndef THREAD_INTERNAL_SPINLOCK_H_
#define THREAD_INTERNAL_SPINLOCK_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <Availability.h>
#include <TargetConditionals.h>
#if (defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && \
     defined(MAC_OS_VERSION_14_4) &&             \
     __MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_VERSION_14_4) || \
    (TARGET_OS_IPHONE && defined(__IPHONE_17_4) &&              \
     __IPHONE_OS_VERSION_MIN_REQUIRED >= __IPHONE_17_4)
#define THREAD_INTERNAL_HAS_DARWIN_OS_SYNC 1
#include <os/os_sync_wait_on_address.h>
#endif
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace thread::internal {

inline void CpuPause() noexcept {
#if defined(_WIN32)
  YieldProcessor();
#elif defined(__aarch64__) || defined(__arm__)
  asm volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
  asm volatile("pause" ::: "memory");
#else
  std::this_thread::yield();
#endif
}

inline void FutexWait(std::atomic<uint32_t>* absl_nonnull addr,
                      uint32_t expected) noexcept {
#if defined(THREAD_INTERNAL_HAS_DARWIN_OS_SYNC)
  (void)os_sync_wait_on_address(addr, expected, sizeof(uint32_t),
                                OS_SYNC_WAIT_ON_ADDRESS_NONE);
#elif defined(__linux__)
  (void)syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, nullptr, nullptr,
                0);
#elif defined(_WIN32)
  (void)WaitOnAddress(addr, &expected, sizeof(uint32_t), INFINITE);
#else
  addr->wait(expected, std::memory_order_relaxed);
#endif
}

inline void FutexWakeOne(std::atomic<uint32_t>* absl_nonnull addr) noexcept {
#if defined(THREAD_INTERNAL_HAS_DARWIN_OS_SYNC)
  (void)os_sync_wake_by_address_any(addr, sizeof(uint32_t),
                                    OS_SYNC_WAKE_BY_ADDRESS_NONE);
#elif defined(__linux__)
  (void)syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#elif defined(_WIN32)
  WakeByAddressSingle(addr);
#else
  addr->notify_one();
#endif
}

// Boost-free, -fno-exceptions-safe 3-state TTAS spinlock with direct OS futex
// fallback (Darwin os_sync_wait_on_address / os_sync_wake_by_address_any on
// macOS >= 14.4, FUTEX_WAIT_PRIVATE on Linux, WaitOnAddress on Windows, C++20
// atomic::wait fallback elsewhere) and Abseil thread-safety annotations.
class ABSL_LOCKABLE SpinLock {
 public:
  constexpr SpinLock() noexcept = default;

  SpinLock(const SpinLock&) = delete;
  SpinLock& operator=(const SpinLock&) = delete;

  void Lock() noexcept ABSL_EXCLUSIVE_LOCK_FUNCTION() {
    uint32_t expected = kUnlocked;
    if (state_.compare_exchange_strong(expected, kLocked,
                                       std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
      return;
    }
    LockSlow();
  }

  bool TryLock() noexcept ABSL_EXCLUSIVE_TRYLOCK_FUNCTION(true) {
    uint32_t expected = kUnlocked;
    return state_.compare_exchange_strong(expected, kLocked,
                                          std::memory_order_acquire,
                                          std::memory_order_relaxed);
  }

  void Unlock() noexcept ABSL_UNLOCK_FUNCTION() {
    if (state_.exchange(kUnlocked, std::memory_order_release) ==
        kLockedWithWaiters) {
      FutexWakeOne(&state_);
    }
  }

  void lock() noexcept ABSL_EXCLUSIVE_LOCK_FUNCTION() { Lock(); }

  bool try_lock() noexcept ABSL_EXCLUSIVE_TRYLOCK_FUNCTION(true) {
    return TryLock();
  }

  void unlock() noexcept ABSL_UNLOCK_FUNCTION() { Unlock(); }

 private:
  static constexpr uint32_t kUnlocked = 0;
  static constexpr uint32_t kLocked = 1;
  static constexpr uint32_t kLockedWithWaiters = 2;
  static constexpr size_t kSpinsBeforePark = 64;

  void LockSlow() noexcept {
    // Brief TTAS spin for short leaf critical sections.
    for (size_t spins = 0; spins < kSpinsBeforePark; ++spins) {
      if (state_.load(std::memory_order_relaxed) == kUnlocked) {
        uint32_t expected = kUnlocked;
        if (state_.compare_exchange_weak(expected, kLocked,
                                         std::memory_order_acquire,
                                         std::memory_order_relaxed)) {
          return;
        }
      }
      CpuPause();
    }

    // Long contention (e.g., preempted holder): park in the OS kernel via
    // os_sync_wait_on_address / futex / WaitOnAddress.
    while (state_.exchange(kLockedWithWaiters, std::memory_order_acquire) !=
           kUnlocked) {
      FutexWait(&state_, kLockedWithWaiters);
    }
  }

  std::atomic<uint32_t> state_{kUnlocked};
};

class [[nodiscard]] ABSL_SCOPED_LOCKABLE SpinLockGuard {
 public:
  explicit SpinLockGuard(SpinLock* absl_nonnull lock) noexcept
      ABSL_EXCLUSIVE_LOCK_FUNCTION(lock)
      : lock_(lock) {
    lock_->Lock();
  }

  ~SpinLockGuard() noexcept ABSL_UNLOCK_FUNCTION() { lock_->Unlock(); }

  SpinLockGuard(const SpinLockGuard&) = delete;
  SpinLockGuard(SpinLockGuard&&) = delete;
  SpinLockGuard& operator=(const SpinLockGuard&) = delete;
  SpinLockGuard& operator=(SpinLockGuard&&) = delete;

 private:
  SpinLock* absl_nonnull const lock_;
};

}  // namespace thread::internal

#endif  // THREAD_INTERNAL_SPINLOCK_H_
