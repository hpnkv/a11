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

#ifndef THREAD_BOOST_PRIMITIVES_H_
#define THREAD_BOOST_PRIMITIVES_H_

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <absl/base/attributes.h>
#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

namespace thread {

// Fiber-aware synchronization primitives.
class ABSL_LOCKABLE ABSL_ATTRIBUTE_WARN_UNUSED Mutex {
 public:
  Mutex();
  ~Mutex();

  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  void Lock() noexcept ABSL_EXCLUSIVE_LOCK_FUNCTION();
  void Unlock() noexcept ABSL_UNLOCK_FUNCTION();
  void AssertHeld() const noexcept ABSL_ASSERT_EXCLUSIVE_LOCK();

  void lock() noexcept ABSL_EXCLUSIVE_LOCK_FUNCTION() { Lock(); }

  void unlock() noexcept ABSL_UNLOCK_FUNCTION() { Unlock(); }

  friend class CondVar;

  /// The `boost::fibers::context*` holding this mutex, or null. Recorded so a
  /// fiber blocked here names its blocker; see thread/introspect.h.
  const void* absl_nullable HolderContext() const noexcept {
    return reinterpret_cast<const void*>(
        state_.load(std::memory_order_relaxed) & ~uintptr_t{3});
  }

 private:
  struct Impl;
  static constexpr size_t kImplSize = 64;
  static constexpr size_t kImplAlignment = alignof(std::max_align_t);

  Impl* absl_nonnull GetImpl();
  const Impl* absl_nonnull GetImpl() const;

  void LockSlow(uintptr_t observed, uintptr_t self_bits) noexcept;
  void UnlockSlow() noexcept;

  alignas(kImplAlignment) std::byte impl_[kImplSize];

  // Single-word atomic lock state packing `owner_ctx | kLockedBit | kWaitersBit`.
  // Low 2 bits: bit 0 = locked, bit 1 = waiters present.
  // Upper bits: owning `boost::fibers::context*` (aligned >= 4), or 0 when
  // unlocked, on a schedulerless thread, or when A11_FIBER_OWNER_TRACKING=0.
  std::atomic<uintptr_t> state_{0};
};

class [[nodiscard]] ABSL_SCOPED_LOCKABLE MutexLock {
 public:
  explicit MutexLock(Mutex* absl_nonnull mu) ABSL_EXCLUSIVE_LOCK_FUNCTION(mu)
      : mu_(mu) {
    mu_->Lock();
  }

  MutexLock(const MutexLock&) = delete;  // NOLINT(runtime/mutex)
  MutexLock(MutexLock&&) = delete;       // NOLINT(runtime/mutex)
  MutexLock& operator=(const MutexLock&) = delete;
  MutexLock& operator=(MutexLock&&) = delete;

  ~MutexLock() ABSL_UNLOCK_FUNCTION() { mu_->Unlock(); }

 private:
  Mutex* absl_nonnull const mu_;
};

enum class WaitResult {
  kSignaled,
  kCancelled,
  kTimedOut,
};

struct ExternalCancelHook {
  // Called before parking with a callback `wake(ctx)` that may be invoked
  // from any thread to wake this waiter. Must return false if ALREADY cancelled
  // (in which case WaitCancelable aborts immediately without unlocking `mu`).
  // `disarm(state)` is always called before the waiter is destroyed if
  // `arm` returned true.
  using WakeFn = void (*)(void* absl_nonnull) noexcept;
  void* absl_nullable state = nullptr;
  bool (*absl_nullable arm)(void* absl_nonnull state, WakeFn wake,
                            void* absl_nonnull wake_ctx) noexcept = nullptr;
  void (*absl_nullable disarm)(void* absl_nonnull state) noexcept = nullptr;
  bool (*absl_nullable is_cancelled)(void* absl_nonnull state) noexcept =
      nullptr;
};

class CondVar {
 public:
  CondVar();
  ~CondVar();

  CondVar(const CondVar&) = delete;
  CondVar& operator=(const CondVar&) = delete;

  void Wait(Mutex* absl_nonnull mu) noexcept ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu);

  bool WaitWithTimeout(Mutex* absl_nonnull mu, absl::Duration timeout) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    return WaitWithDeadline(mu, absl::Now() + timeout);
  }

  bool WaitWithDeadline(Mutex* absl_nonnull mu,
                        const absl::Time& deadline) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu);

  WaitResult WaitCancelable(
      Mutex* absl_nonnull mu,
      absl::Time deadline = absl::InfiniteFuture()) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu);

  WaitResult WaitCancelable(Mutex* absl_nonnull mu, absl::Time deadline,
                            const ExternalCancelHook& external_cancel) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu);

  template <typename Pred>
  WaitResult WaitUntil(Mutex* absl_nonnull mu, Pred&& pred,
                       absl::Time deadline = absl::InfiniteFuture())
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    while (!pred()) {
      const WaitResult result = WaitCancelable(mu, deadline);
      if (result == WaitResult::kSignaled) {
        continue;
      }
      if (pred()) {
        return WaitResult::kSignaled;
      }
      return result;
    }
    return WaitResult::kSignaled;
  }

  template <typename Pred>
  WaitResult WaitUntil(Mutex* absl_nonnull mu, Pred&& pred, absl::Time deadline,
                       const ExternalCancelHook& external_cancel)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    while (!pred()) {
      const WaitResult result = WaitCancelable(mu, deadline, external_cancel);
      if (result == WaitResult::kSignaled) {
        continue;
      }
      if (pred()) {
        return WaitResult::kSignaled;
      }
      return result;
    }
    return WaitResult::kSignaled;
  }

  void Signal() noexcept;
  void SignalAll() noexcept;

 private:
  struct Impl;
  static constexpr size_t kImplSize = 64;
  static constexpr size_t kImplAlignment = alignof(std::max_align_t);

  Impl* absl_nonnull GetImpl();
  const Impl* absl_nonnull GetImpl() const;

  WaitResult WaitInternal(
      Mutex* absl_nonnull mu, absl::Time deadline, bool check_fiber_cancel,
      const ExternalCancelHook* absl_nullable external_cancel) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu);

  alignas(kImplAlignment) std::byte impl_[kImplSize];
};

// Suspends only the current fiber. A nonpositive duration is a cooperative
// yield, which makes polling loops fair without parking their worker thread.
void SleepFor(absl::Duration duration);

}  // namespace thread

#endif  // THREAD_BOOST_PRIMITIVES_H_
