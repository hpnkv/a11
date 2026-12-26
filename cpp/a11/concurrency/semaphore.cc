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

#include "a11/concurrency/semaphore.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

namespace a11 {

struct Semaphore::SharedPermit::State final {
  State(Semaphore* absl_nonnull sem, size_t permit_count) noexcept
      : semaphore(sem), count(permit_count) {}

  State(const State&) = delete;
  State& operator=(const State&) = delete;

  ~State() { Release(); }

  Permit Take() noexcept {
    Semaphore* absl_nullable sem =
        semaphore.exchange(nullptr, std::memory_order_acq_rel);
    if (sem == nullptr) {
      return Permit{};
    }
    return Permit(sem, count);
  }

  void Release() noexcept {
    Semaphore* absl_nullable sem =
        semaphore.exchange(nullptr, std::memory_order_acq_rel);
    if (sem != nullptr) {
      sem->Release(count);
    }
  }

  [[nodiscard]] bool Held() const noexcept {
    return semaphore.load(std::memory_order_acquire) != nullptr;
  }

  [[nodiscard]] size_t Count() const noexcept { return Held() ? count : 0; }

  std::atomic<Semaphore* absl_nullable> semaphore{nullptr};
  const size_t count = 0;
};

struct Semaphore::Waiter final {
  size_t count = 0;
  bool granted = false;
  bool linked = false;
  Waiter* absl_nullable prev = nullptr;
  Waiter* absl_nullable next = nullptr;
  // Exactly one of `sync_cv` (stack-allocated Acquire waiter) or
  // `async_promise` / `self_ref` (heap-allocated AcquireAsync waiter) is set.
  thread::CondVar* absl_nullable sync_cv = nullptr;
  SharedPromise<SharedPermit> async_promise;
  std::shared_ptr<Waiter> self_ref;
  // Intrusive FIFO chain used to pass granted or abandoned async waiters out
  // of `mu_` for promise settlement with zero extra allocations.
  std::shared_ptr<Waiter> granted_next;
};

void Semaphore::Permit::Release() noexcept {
  Semaphore* absl_nullable sem = std::exchange(sem_, nullptr);
  const size_t count = std::exchange(count_, 0);
  if (sem != nullptr && count > 0) {
    sem->Release(count);
  }
}

Semaphore::SharedPermit::SharedPermit(std::shared_ptr<State> state) noexcept
    : state_(std::move(state)) {}

Semaphore::Permit Semaphore::SharedPermit::Take() const noexcept {
  if (state_ == nullptr) {
    return Permit{};
  }
  return state_->Take();
}

void Semaphore::SharedPermit::Release() const noexcept {
  if (state_ != nullptr) {
    state_->Release();
  }
}

bool Semaphore::SharedPermit::held() const noexcept {
  return state_ != nullptr && state_->Held();
}

size_t Semaphore::SharedPermit::count() const noexcept {
  if (state_ == nullptr) {
    return 0;
  }
  return state_->Count();
}

Semaphore::Semaphore(size_t capacity)
    : capacity_(capacity), available_(capacity) {}

Semaphore::~Semaphore() {
  std::shared_ptr<Waiter> abandoned_head;
  Waiter* absl_nullable abandoned_tail = nullptr;
  {
    thread::MutexLock lock(&mu_);
    while (head_ != nullptr) {
      Waiter* absl_nonnull waiter = head_;
      UnlinkLocked(waiter);
      DCHECK(waiter->sync_cv == nullptr)
          << "Semaphore destroyed while a synchronous Acquire() is still "
             "parked.";
      if (waiter->self_ref != nullptr) {
        std::shared_ptr<Waiter> node = std::move(waiter->self_ref);
        if (abandoned_tail != nullptr) {
          abandoned_tail->granted_next = std::move(node);
          abandoned_tail = abandoned_tail->granted_next.get();
        } else {
          abandoned_head = std::move(node);
          abandoned_tail = abandoned_head.get();
        }
      }
    }
  }

  while (abandoned_head != nullptr) {
    std::shared_ptr<Waiter> current = std::move(abandoned_head);
    abandoned_head = std::move(current->granted_next);
    SharedPromise<SharedPermit> promise = std::move(current->async_promise);
    current.reset();
    if (promise.valid()) {
      promise.SetStatus(absl::CancelledError("Semaphore destroyed"))
          .IgnoreError();
    }
  }
}

std::optional<Semaphore::Permit> Semaphore::TryAcquire(size_t count) {
  if (count == 0) {
    return Permit{};
  }
  if (count > capacity_) {
    return std::nullopt;
  }
  thread::MutexLock lock(&mu_);
  if (head_ != nullptr || available_ < count) {
    return std::nullopt;
  }
  available_ -= count;
  return Permit(this, count);
}

absl::StatusOr<Semaphore::Permit> Semaphore::Acquire(absl::Time deadline,
                                                     CancellationToken cancel,
                                                     size_t count) {
  if (count > capacity_) {
    return absl::InvalidArgumentError(
        "Requested semaphore permits exceed semaphore capacity");
  }
  if (count == 0) {
    return Permit{};
  }

  std::shared_ptr<Waiter> granted_async_head;
  absl::Status failure_status;
  {
    thread::MutexLock lock(&mu_);
    if (head_ == nullptr && available_ >= count) {
      available_ -= count;
      return Permit(this, count);
    }
    if (cancel.IsCancelled()) {
      return cancel.Status();
    }
    if (thread::Cancelled()) {
      return absl::CancelledError("Semaphore acquire cancelled");
    }
    if (deadline != absl::InfiniteFuture() && absl::Now() >= deadline) {
      return absl::DeadlineExceededError("Semaphore acquire timed out");
    }

    thread::CondVar waiter_cv;
    Waiter waiter;
    waiter.count = count;
    waiter.sync_cv = &waiter_cv;
    PushBackLocked(&waiter);

    failure_status = WaitUntil(
        &waiter_cv, &mu_, [&waiter]() { return waiter.granted; }, deadline,
        std::move(cancel));

    if (waiter.granted) {
      DCHECK(!waiter.linked);
      return Permit(this, count);
    }

    if (waiter.linked) {
      UnlinkLocked(&waiter);
      granted_async_head = PumpWaitersLocked();
    }
  }

  SettleGrantedAsync(std::move(granted_async_head));
  return failure_status;
}

Future<Semaphore::SharedPermit> Semaphore::AcquireAsync(size_t count) {
  if (count > capacity_) {
    return FailedFuture<SharedPermit>(absl::InvalidArgumentError(
        "Requested semaphore permits exceed semaphore capacity"));
  }
  if (count == 0) {
    return ReadyFuture<SharedPermit>(SharedPermit{});
  }

  bool acquired = false;
  {
    thread::MutexLock lock(&mu_);
    if (head_ == nullptr && available_ >= count) {
      available_ -= count;
      acquired = true;
    }
  }
  if (acquired) {
    return ReadyFuture<SharedPermit>(
        SharedPermit(std::make_shared<SharedPermit::State>(this, count)));
  }

  auto waiter = std::make_shared<Waiter>();
  waiter->count = count;
  waiter->async_promise = SharedPromise<SharedPermit>();
  Future<SharedPermit> future = waiter->async_promise.future();
  std::weak_ptr<Waiter> weak_waiter = waiter;
  waiter->async_promise
      .SetCancellationCallback([this, weak_waiter = std::move(weak_waiter)]() {
        CancelAsyncWaiter(weak_waiter);
      })
      .IgnoreError();

  {
    thread::MutexLock lock(&mu_);
    if (head_ == nullptr && available_ >= count) {
      available_ -= count;
      acquired = true;
    } else {
      waiter->self_ref = waiter;
      PushBackLocked(waiter.get());
    }
  }
  if (acquired) {
    return ReadyFuture<SharedPermit>(
        SharedPermit(std::make_shared<SharedPermit::State>(this, count)));
  }
  return future;
}

size_t Semaphore::Available() const noexcept {
  thread::MutexLock lock(&mu_);
  return available_;
}

void Semaphore::Release(size_t count) noexcept {
  if (count == 0) {
    return;
  }
  std::shared_ptr<Waiter> granted_async_head;
  {
    thread::MutexLock lock(&mu_);
    DCHECK_LE(count, capacity_ - available_)
        << "Semaphore::Release() would exceed capacity.";
    available_ += count;
    granted_async_head = PumpWaitersLocked();
  }
  SettleGrantedAsync(std::move(granted_async_head));
}

void Semaphore::PushBackLocked(Waiter* absl_nonnull waiter) noexcept {
  DCHECK(!waiter->linked);
  waiter->prev = tail_;
  waiter->next = nullptr;
  if (tail_ != nullptr) {
    tail_->next = waiter;
  } else {
    head_ = waiter;
  }
  tail_ = waiter;
  waiter->linked = true;
}

void Semaphore::UnlinkLocked(Waiter* absl_nonnull waiter) noexcept {
  DCHECK(waiter->linked);
  if (waiter->prev != nullptr) {
    waiter->prev->next = waiter->next;
  } else {
    DCHECK_EQ(head_, waiter);
    head_ = waiter->next;
  }
  if (waiter->next != nullptr) {
    waiter->next->prev = waiter->prev;
  } else {
    DCHECK_EQ(tail_, waiter);
    tail_ = waiter->prev;
  }
  waiter->prev = nullptr;
  waiter->next = nullptr;
  waiter->linked = false;
}

std::shared_ptr<Semaphore::Waiter> Semaphore::PumpWaitersLocked() noexcept {
  std::shared_ptr<Waiter> granted_async_head;
  Waiter* absl_nullable granted_async_tail = nullptr;
  while (head_ != nullptr && head_->count <= available_) {
    Waiter* absl_nonnull waiter = head_;
    available_ -= waiter->count;
    waiter->granted = true;
    UnlinkLocked(waiter);
    if (waiter->sync_cv != nullptr) {
      // Signal while holding `mu_` so stack-allocated `waiter->sync_cv` cannot
      // be destroyed before Signal() finishes (WaitCancelable must re-acquire
      // `mu_` before returning).
      waiter->sync_cv->Signal();
    } else if (waiter->self_ref != nullptr) {
      std::shared_ptr<Waiter> node = std::move(waiter->self_ref);
      if (granted_async_tail != nullptr) {
        granted_async_tail->granted_next = std::move(node);
        granted_async_tail = granted_async_tail->granted_next.get();
      } else {
        granted_async_head = std::move(node);
        granted_async_tail = granted_async_head.get();
      }
    }
  }
  return granted_async_head;
}

void Semaphore::SettleGrantedAsync(std::shared_ptr<Waiter> head) noexcept {
  while (head != nullptr) {
    std::shared_ptr<Waiter> current = std::move(head);
    head = std::move(current->granted_next);
    SharedPromise<SharedPermit> promise = std::move(current->async_promise);
    const size_t count = current->count;
    current.reset();
    DCHECK_GT(count, 0U);
    SharedPermit permit(std::make_shared<SharedPermit::State>(this, count));
    // If promise was already settled elsewhere, `permit` is destroyed on
    // failure and its RAII State destructor releases the permits cleanly.
    promise.SetValue(std::move(permit)).IgnoreError();
  }
}

void Semaphore::CancelAsyncWaiter(const std::weak_ptr<Waiter>& weak_waiter) {
  std::shared_ptr<Waiter> waiter = weak_waiter.lock();
  if (waiter == nullptr) {
    return;
  }

  SharedPromise<SharedPermit> cancelled_promise;
  std::shared_ptr<Waiter> keep_alive;
  std::shared_ptr<Waiter> granted_async_head;
  {
    thread::MutexLock lock(&mu_);
    if (!waiter->linked || waiter->granted) {
      return;
    }
    UnlinkLocked(waiter.get());
    cancelled_promise = std::move(waiter->async_promise);
    keep_alive = std::move(waiter->self_ref);
    granted_async_head = PumpWaitersLocked();
  }

  keep_alive.reset();
  waiter.reset();
  if (cancelled_promise.valid()) {
    cancelled_promise
        .SetStatus(absl::CancelledError("Semaphore acquire cancelled"))
        .IgnoreError();
  }
  SettleGrantedAsync(std::move(granted_async_head));
}

}  // namespace a11
