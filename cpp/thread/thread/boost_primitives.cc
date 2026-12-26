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

#include "thread/boost_primitives.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <new>
#include <thread>
#include <utility>

#include <absl/base/optimization.h>
#include <absl/log/check.h>
#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <boost/fiber/context.hpp>
#include <boost/fiber/detail/spinlock.hpp>
#include <boost/fiber/operations.hpp>
#include <boost/fiber/waker.hpp>

#include "thread/fiber.h"
#include "thread/fiber_diagnostics.h"
#include "thread/internal/spinlock.h"
#include "thread/thread_pool.h"

namespace thread {

namespace internal {

// Stack-allocated waiter node for CondVar waits.
// Lock hierarchy (strictly acyclic):
//   {user Mutex, Fiber::mu_} < {fiber->cancel_splk_, cv->splk, external cancel}
//     < CondVarWaiter::splk_
class CondVarWaiter {
 public:
  enum class WakeSource : std::uint8_t {
    kNone = 0,
    kSignal = 1,
    kCancel = 2,
  };

  explicit CondVarWaiter(boost::fibers::waker waker) noexcept
      : waker_(std::move(waker)) {}

  CondVarWaiter(const CondVarWaiter&) = delete;
  CondVarWaiter& operator=(const CondVarWaiter&) = delete;

  // Attempts to claim and wake this waiter. Returns true iff this call claimed
  // the wake; returns false if the waiter was already woken by another source
  // (signal, cancel, or Boost sleep_queue_ timeout).
  bool TryWake(WakeSource source) noexcept {
    boost::fibers::detail::spinlock_lock lock(splk_);
    if (woken_) {
      return false;
    }
    if (!parked_) {
      woken_ = true;
      wake_source_ = source;
      return true;
    }
    if (!waker_.wake()) {
      woken_ = true;
      return false;
    }
    woken_ = true;
    wake_source_ = source;
    return true;
  }

  void Suspend(boost::fibers::context* absl_nonnull ctx,
               const std::chrono::steady_clock::time_point* absl_nullable
                   deadline_tp) noexcept {
    boost::fibers::detail::spinlock_lock lock(splk_);
    if (woken_) {
      return;
    }
    parked_ = true;
    if (deadline_tp == nullptr) {
      ctx->suspend(lock);
    } else {
      boost::fibers::waker sleep_waker = waker_;
      (void)ctx->wait_until(*deadline_tp, lock, std::move(sleep_waker));
    }
  }

  WakeSource wake_source() const noexcept { return wake_source_; }

  // Intrusive doubly-linked queue fields, guarded by owning CondVar::Impl::splk.
  CondVarWaiter* absl_nullable prev = nullptr;
  CondVarWaiter* absl_nullable next = nullptr;
  bool linked = false;

 private:
  boost::fibers::detail::spinlock splk_{};
  boost::fibers::waker waker_;
  bool parked_ = false;
  bool woken_ = false;
  WakeSource wake_source_ = WakeSource::kNone;
};

void WakeCondVarWaiter(CondVarWaiter* absl_nonnull waiter) noexcept {
  (void)waiter->TryWake(CondVarWaiter::WakeSource::kCancel);
}

}  // namespace internal

namespace {

constexpr uintptr_t kLockedBit = uintptr_t{1};
constexpr uintptr_t kWaitersBit = uintptr_t{2};
constexpr uintptr_t kStateMask = kLockedBit | kWaitersBit;
constexpr uintptr_t kOwnerMask = ~kStateMask;

static_assert(alignof(boost::fibers::context) >= 4,
              "boost::fibers::context alignment must leave low 2 bits free");

// Null when this thread has no fiber scheduler yet (e.g., during TLS teardown).
boost::fibers::context* absl_nullable ActiveContext() noexcept {
  return boost::fibers::context::active();
}

void WakeCondVarWaiterFromExternal(void* absl_nonnull ctx) noexcept {
  auto* waiter = static_cast<internal::CondVarWaiter*>(ctx);
  (void)waiter->TryWake(internal::CondVarWaiter::WakeSource::kCancel);
}

// Stack-allocated waiter node for contended Mutex::Lock().
struct MutexWaiter {
  explicit MutexWaiter(boost::fibers::waker w) noexcept : waker(std::move(w)) {}

  MutexWaiter(const MutexWaiter&) = delete;
  MutexWaiter& operator=(const MutexWaiter&) = delete;

  void Wake() noexcept {
    boost::fibers::waker local_waker;
    bool should_wake = false;
    {
      boost::fibers::detail::spinlock_lock lock(splk);
      woken = true;
      if (parked) {
        local_waker = std::move(waker);
        should_wake = true;
      }
    }
    // `splk` is released before waking so this waiter object can safely be
    // destroyed on the waking fiber's stack immediately upon resume.
    if (should_wake) {
      local_waker.wake();
    }
  }

  void Suspend(boost::fibers::context* absl_nonnull ctx) noexcept {
    boost::fibers::detail::spinlock_lock lock(splk);
    if (woken) {
      return;
    }
    parked = true;
    ctx->suspend(lock);
  }

  boost::fibers::detail::spinlock splk{};
  boost::fibers::waker waker;
  MutexWaiter* absl_nullable next = nullptr;
  bool parked = false;
  bool woken = false;
};

}  // namespace

struct Mutex::Impl {
  internal::SpinLock splk;
  MutexWaiter* absl_nullable head ABSL_GUARDED_BY(splk) = nullptr;
  MutexWaiter* absl_nullable tail ABSL_GUARDED_BY(splk) = nullptr;

  void PushBack(MutexWaiter* absl_nonnull waiter) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(splk) {
    waiter->next = nullptr;
    if (tail != nullptr) {
      tail->next = waiter;
    } else {
      head = waiter;
    }
    tail = waiter;
  }

  MutexWaiter* absl_nullable PopFront() noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(splk) {
    MutexWaiter* waiter = head;
    if (waiter == nullptr) {
      return nullptr;
    }
    head = waiter->next;
    if (head == nullptr) {
      tail = nullptr;
    }
    waiter->next = nullptr;
    return waiter;
  }
};

Mutex::Mutex() {
  static_assert(sizeof(Impl) <= kImplSize);
  static_assert(alignof(Impl) <= kImplAlignment);
  std::construct_at(reinterpret_cast<Impl*>(impl_));
}

Mutex::~Mutex() {
  Impl* impl = GetImpl();
#ifndef NDEBUG
  DCHECK_EQ(state_.load(std::memory_order_relaxed), 0u)
      << "Mutex destroyed while still locked or with parked waiters.";
  {
    internal::SpinLockGuard lock(&impl->splk);
    DCHECK(impl->head == nullptr)
        << "Mutex destroyed while waiters are still parked.";
  }
#endif
  std::destroy_at(impl);
}

Mutex::Impl* Mutex::GetImpl() {
  return std::launder(reinterpret_cast<Impl*>(impl_));
}

const Mutex::Impl* Mutex::GetImpl() const {
  return std::launder(reinterpret_cast<const Impl*>(impl_));
}

void Mutex::Lock() noexcept {
  const uintptr_t self_bits = internal::OwnerTrackingEnabled()
                                  ? reinterpret_cast<uintptr_t>(ActiveContext())
                                  : 0;
  DCHECK_EQ(self_bits & kStateMask, 0u);
  const uintptr_t desired = self_bits | kLockedBit;

  uintptr_t expected = 0;
  if (ABSL_PREDICT_TRUE(state_.compare_exchange_strong(
          expected, desired, std::memory_order_acquire,
          std::memory_order_relaxed))) {
    return;
  }
  LockSlow(expected, self_bits);
}

void Mutex::LockSlow(uintptr_t observed, uintptr_t self_bits) noexcept {
  boost::fibers::context* absl_nullable self_ctx =
      self_bits != 0 ? reinterpret_cast<boost::fibers::context*>(self_bits)
                     : ActiveContext();

  if (self_ctx != nullptr && (observed & kLockedBit) != 0 &&
      (observed & kOwnerMask) == reinterpret_cast<uintptr_t>(self_ctx)) {
    LOG(FATAL) << "Fiber mutex lock failed: recursive lock detected";
  }

  THREAD_WAIT_SCOPE(scope, WaitKind::kMutex, this);
  if (FiberDiagnostics* record = scope.record(); record != nullptr) {
    internal::SetWaitOwnerContext(
        record, reinterpret_cast<const void*>(observed & kOwnerMask));
  }

  Impl* impl = GetImpl();
  while (true) {
    // Try to acquire whenever unlocked, preserving kWaitersBit if set.
    uintptr_t cur = state_.load(std::memory_order_relaxed);
    while ((cur & kLockedBit) == 0) {
      const uintptr_t desired = self_bits | kLockedBit | (cur & kWaitersBit);
      if (state_.compare_exchange_weak(cur, desired, std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
        return;
      }
    }

    if (self_ctx == nullptr) {
      std::this_thread::yield();
      continue;
    }

    if (FiberDiagnostics* record = scope.record(); record != nullptr) {
      internal::SetWaitOwnerContext(
          record, reinterpret_cast<const void*>(cur & kOwnerMask));
    }

    MutexWaiter waiter(self_ctx->create_waker());
    bool should_park = false;
    {
      internal::SpinLockGuard lock(&impl->splk);
      cur = state_.load(std::memory_order_relaxed);
      while ((cur & kLockedBit) != 0) {
        if ((cur & kWaitersBit) != 0) {
          impl->PushBack(&waiter);
          should_park = true;
          break;
        }
        if (state_.compare_exchange_weak(cur, cur | kWaitersBit,
                                         std::memory_order_acq_rel,
                                         std::memory_order_relaxed)) {
          impl->PushBack(&waiter);
          should_park = true;
          break;
        }
      }
    }

    if (should_park) {
      waiter.Suspend(self_ctx);
    }
  }
}

void Mutex::Unlock() noexcept {
  uintptr_t expected = state_.load(std::memory_order_relaxed);
  if (ABSL_PREDICT_FALSE((expected & kLockedBit) == 0)) {
    LOG(FATAL) << "Fiber mutex unlock failed: mutex is not locked";
  }
#ifndef NDEBUG
  if (internal::OwnerTrackingEnabled()) {
    const void* absl_nullable self = ActiveContext();
    const uintptr_t owner = expected & kOwnerMask;
    if (self != nullptr && owner != 0) {
      DCHECK_EQ(reinterpret_cast<const void*>(owner), self)
          << "Fiber mutex unlock failed: unlocked by non-owner context.";
    }
  }
#endif
  if (ABSL_PREDICT_TRUE((expected & kWaitersBit) == 0)) {
    if (ABSL_PREDICT_TRUE(state_.compare_exchange_strong(
            expected, 0, std::memory_order_release,
            std::memory_order_relaxed))) {
      return;
    }
  }
  UnlockSlow();
}

void Mutex::UnlockSlow() noexcept {
  Impl* impl = GetImpl();
  MutexWaiter* absl_nullable to_wake = nullptr;
  {
    internal::SpinLockGuard lock(&impl->splk);
    to_wake = impl->PopFront();
    const uintptr_t next_state = (impl->head != nullptr) ? kWaitersBit : 0;
    state_.store(next_state, std::memory_order_release);
  }
  if (to_wake != nullptr) {
    to_wake->Wake();
  }
}

void Mutex::AssertHeld() const noexcept {
#ifndef NDEBUG
  const uintptr_t state = state_.load(std::memory_order_relaxed);
  DCHECK_NE(state & kLockedBit, 0u)
      << "Mutex::AssertHeld() failed: mutex is not locked.";
  if (!internal::OwnerTrackingEnabled()) {
    return;
  }
  const void* absl_nullable self = ActiveContext();
  if (self != nullptr) {
    DCHECK_EQ(reinterpret_cast<const void*>(state & kOwnerMask), self)
        << "Mutex::AssertHeld() failed: mutex not held by active context.";
  }
#endif
}

struct CondVar::Impl {
  internal::SpinLock splk;
  std::atomic<bool> has_waiters{false};
  internal::CondVarWaiter* absl_nullable head ABSL_GUARDED_BY(splk) = nullptr;
  internal::CondVarWaiter* absl_nullable tail ABSL_GUARDED_BY(splk) = nullptr;

  void PushBack(internal::CondVarWaiter* absl_nonnull waiter) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(splk) {
    waiter->prev = tail;
    waiter->next = nullptr;
    if (tail != nullptr) {
      tail->next = waiter;
    } else {
      head = waiter;
    }
    tail = waiter;
    waiter->linked = true;
    has_waiters.store(true, std::memory_order_release);
  }

  internal::CondVarWaiter* absl_nonnull PopFront() noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(splk) {
    internal::CondVarWaiter* waiter = head;
    DCHECK(waiter != nullptr);
    head = waiter->next;
    if (head != nullptr) {
      head->prev = nullptr;
    } else {
      tail = nullptr;
      has_waiters.store(false, std::memory_order_release);
    }
    waiter->prev = nullptr;
    waiter->next = nullptr;
    waiter->linked = false;
    return waiter;
  }

  void Unlink(internal::CondVarWaiter* absl_nonnull waiter) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(splk) {
    DCHECK(waiter->linked);
    if (waiter->prev != nullptr) {
      waiter->prev->next = waiter->next;
    } else {
      DCHECK_EQ(head, waiter);
      head = waiter->next;
    }
    if (waiter->next != nullptr) {
      waiter->next->prev = waiter->prev;
    } else {
      DCHECK_EQ(tail, waiter);
      tail = waiter->prev;
    }
    waiter->prev = nullptr;
    waiter->next = nullptr;
    waiter->linked = false;
    if (head == nullptr) {
      has_waiters.store(false, std::memory_order_release);
    }
  }
};

CondVar::CondVar() {
  static_assert(sizeof(Impl) <= kImplSize);
  static_assert(alignof(Impl) <= kImplAlignment);
  std::construct_at(reinterpret_cast<Impl*>(impl_));
}

CondVar::~CondVar() {
  Impl* impl = GetImpl();
#ifndef NDEBUG
  {
    internal::SpinLockGuard lock(&impl->splk);
    DCHECK(impl->head == nullptr)
        << "CondVar destroyed while waiters are still parked.";
  }
#endif
  std::destroy_at(impl);
}

CondVar::Impl* CondVar::GetImpl() {
  return std::launder(reinterpret_cast<Impl*>(impl_));
}

const CondVar::Impl* CondVar::GetImpl() const {
  return std::launder(reinterpret_cast<const Impl*>(impl_));
}

WaitResult CondVar::WaitInternal(
    Mutex* absl_nonnull mu, absl::Time deadline, bool check_fiber_cancel,
    const ExternalCancelHook* absl_nullable external_cancel) noexcept {
  boost::fibers::context* absl_nonnull ctx = boost::fibers::context::active();

  // Only scheduled A11 Fibers participate in Fiber::Cancel() hooks; plain OS
  // threads (including those with an unstarted kThreadPlaceholder) skip
  // cancel_splk_ while still supporting external_cancel and Boost wakers.
  Fiber* absl_nullable fiber =
      check_fiber_cancel ? internal::GetScheduledFiberPtr() : nullptr;

  if (fiber != nullptr && fiber->Cancelled()) {
    return WaitResult::kCancelled;
  }
  if (external_cancel != nullptr && external_cancel->state != nullptr &&
      external_cancel->is_cancelled != nullptr &&
      external_cancel->is_cancelled(external_cancel->state)) {
    return WaitResult::kCancelled;
  }

  bool has_deadline = deadline != absl::InfiniteFuture();
  std::chrono::steady_clock::time_point deadline_tp{};
  if (has_deadline) {
    const absl::Duration remaining = deadline - absl::Now();
    if (remaining <= absl::ZeroDuration()) {
      return WaitResult::kTimedOut;
    }
    const auto now_tp = std::chrono::steady_clock::now();
    const auto max_delta =
        std::chrono::steady_clock::time_point::max() - now_tp;
    const auto rem_ns = absl::ToChronoNanoseconds(remaining);
    if (rem_ns >= max_delta) {
      has_deadline = false;
    } else {
      deadline_tp = now_tp + rem_ns;
    }
  }

  internal::CondVarWaiter waiter(ctx->create_waker());

  bool fiber_registered = false;
  if (fiber != nullptr) {
    if (!fiber->TryRegisterCondVarWaiter(&waiter)) {
      return WaitResult::kCancelled;
    }
    fiber_registered = true;
  }

  bool external_armed = false;
  if (external_cancel != nullptr && external_cancel->arm != nullptr &&
      external_cancel->state != nullptr) {
    if (!external_cancel->arm(external_cancel->state,
                              &WakeCondVarWaiterFromExternal, &waiter)) {
      if (fiber_registered) {
        fiber->UnregisterCondVarWaiter(&waiter);
      }
      return WaitResult::kCancelled;
    }
    external_armed = true;
  }

  Impl* impl = GetImpl();
  {
    internal::SpinLockGuard lock(&impl->splk);
    impl->PushBack(&waiter);
  }

  {
    // The scope's frame pointer is this frame's, so an unwind from it starts at
    // the caller of Wait*.
    THREAD_WAIT_SCOPE(scope, WaitKind::kCondVar, this,
                      has_deadline ? DeadlineNanos(deadline) : 0);
    mu->Unlock();
    waiter.Suspend(ctx, has_deadline ? &deadline_tp : nullptr);
  }

  if (external_armed && external_cancel->disarm != nullptr) {
    external_cancel->disarm(external_cancel->state);
  }
  if (fiber_registered) {
    fiber->UnregisterCondVarWaiter(&waiter);
  }
  {
    internal::SpinLockGuard lock(&impl->splk);
    if (waiter.linked) {
      impl->Unlink(&waiter);
    }
  }

  // All external hooks and the CondVar wait list have synchronized and dropped
  // their references to `waiter`, so reading wake_source() is race-free.
  const internal::CondVarWaiter::WakeSource source = waiter.wake_source();
  mu->Lock();

  switch (source) {
    case internal::CondVarWaiter::WakeSource::kSignal:
      return WaitResult::kSignaled;
    case internal::CondVarWaiter::WakeSource::kCancel:
      return WaitResult::kCancelled;
    case internal::CondVarWaiter::WakeSource::kNone:
      return WaitResult::kTimedOut;
  }
  return WaitResult::kTimedOut;
}

void CondVar::Wait(Mutex* mu) noexcept {
  (void)WaitInternal(mu, absl::InfiniteFuture(), /*check_fiber_cancel=*/false,
                     /*external_cancel=*/nullptr);
}

bool CondVar::WaitWithDeadline(Mutex* mu, const absl::Time& deadline) noexcept {
  if (deadline == absl::InfiniteFuture()) {
    Wait(mu);
    return false;
  }
  const WaitResult result = WaitInternal(mu, deadline,
                                         /*check_fiber_cancel=*/false,
                                         /*external_cancel=*/nullptr);
  return result == WaitResult::kTimedOut;
}

WaitResult CondVar::WaitCancelable(Mutex* mu, absl::Time deadline) noexcept {
  return WaitInternal(mu, deadline, /*check_fiber_cancel=*/true,
                      /*external_cancel=*/nullptr);
}

WaitResult CondVar::WaitCancelable(
    Mutex* mu, absl::Time deadline,
    const ExternalCancelHook& external_cancel) noexcept {
  return WaitInternal(mu, deadline, /*check_fiber_cancel=*/true,
                      &external_cancel);
}

void CondVar::Signal() noexcept {
  Impl* impl = GetImpl();
  if (!impl->has_waiters.load(std::memory_order_acquire)) {
    return;
  }
  internal::SpinLockGuard lock(&impl->splk);
  while (impl->head != nullptr) {
    internal::CondVarWaiter* waiter = impl->PopFront();
    if (waiter->TryWake(internal::CondVarWaiter::WakeSource::kSignal)) {
      return;
    }
  }
}

void CondVar::SignalAll() noexcept {
  Impl* impl = GetImpl();
  if (!impl->has_waiters.load(std::memory_order_acquire)) {
    return;
  }
  internal::SpinLockGuard lock(&impl->splk);
  while (impl->head != nullptr) {
    internal::CondVarWaiter* waiter = impl->PopFront();
    (void)waiter->TryWake(internal::CondVarWaiter::WakeSource::kSignal);
  }
}

void SleepFor(absl::Duration duration) {
  if (duration <= absl::ZeroDuration()) {
    boost::this_fiber::yield();
    return;
  }
  if (duration == absl::InfiniteDuration()) {
    THREAD_WAIT_SCOPE(scope, WaitKind::kSleep, nullptr);
    boost::fibers::context::active()->wait_until(
        std::chrono::steady_clock::time_point::max());
    return;
  }
  THREAD_WAIT_SCOPE(scope, WaitKind::kSleep, nullptr,
                    DeadlineNanos(absl::Now() + duration));
  boost::this_fiber::sleep_for(absl::ToChronoNanoseconds(duration));
}

}  // namespace thread
