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

#include "thread/selectables.h"

#include <atomic>
#include <cstdint>
#include <thread>

#include <absl/base/no_destructor.h>
#include <absl/base/optimization.h>
#include <absl/time/time.h>

#include "thread/boost_primitives.h"
#include "thread/select.h"
#include "thread/thread_pool.h"

namespace thread {
namespace {

void YieldWhileNotifying() noexcept {
  if (internal::GetScheduledFiberPtr() != nullptr) {
    thread::SleepFor(absl::ZeroDuration());
  } else {
    std::this_thread::yield();
  }
}

}  // namespace

PermanentEvent::~PermanentEvent() {
  if (retired_unobserved_) {
    return;
  }
  while (ABSL_PREDICT_FALSE(state_.load(std::memory_order_acquire) ==
                            kNotifying)) {
    YieldWhileNotifying();
  }
  internal::SpinLockGuard lock(&mu_);
  DCHECK(cases_to_be_selected_ == nullptr);
}

// PermanentEvent
bool PermanentEvent::Handle(
    internal::CaseInSelectClause* absl_nonnull case_state, bool enqueue) {
  // Fast path: once fully notified, avoid acquiring mu_.
  uint8_t state = state_.load(std::memory_order_acquire);
  if (state == kNotified) {
    thread::MutexLock l2(&case_state->selector->mu);
    return case_state->TryPick();
  }

  if (state == kUnnotified) {
    internal::SpinLockGuard event_lock(&mu_);
    state = state_.load(std::memory_order_relaxed);
    if (state == kUnnotified) {
      if (enqueue) {
        internal::PushBack(&cases_to_be_selected_, case_state);
      }
      return false;
    }
  }

  // If Notify() is mid-drain, wait until it publishes kNotified so that
  // returning true from Handle() always implies HasBeenNotified() == true and
  // Notify() will not touch this event again.
  while (
      ABSL_PREDICT_FALSE(state_.load(std::memory_order_acquire) != kNotified)) {
    YieldWhileNotifying();
  }

  // Lock selector->mu outside mu_ to avoid holding a SpinLock across a fiber
  // mutex.
  thread::MutexLock l2(&case_state->selector->mu);
  return case_state->TryPick();
}

void PermanentEvent::Unregister(
    internal::CaseInSelectClause* absl_nonnull case_state) {
  uint8_t state = state_.load(std::memory_order_acquire);
  if (state == kNotified) {
    return;
  }

  if (state == kUnnotified) {
    internal::SpinLockGuard lock(&mu_);
    state = state_.load(std::memory_order_relaxed);
    if (state == kUnnotified) {
      // We only maintain lists of active cases up until notification.
      if (case_state->prev != nullptr) {
        internal::UnlinkFromList(&cases_to_be_selected_, case_state);
      }
      return;
    }
    if (state == kNotified) {
      return;
    }
  }

  // Notify() is actively walking the detached waiter list (without holding
  // mu_). Wait until it publishes kNotified so we do not return and destroy
  // case_state/selector while Notify() may still touch them.
  while (state_.load(std::memory_order_acquire) != kNotified) {
    YieldWhileNotifying();
  }
}

void PermanentEvent::Notify() {
  internal::CaseInSelectClause* list = nullptr;
  {
    internal::SpinLockGuard lock(&mu_);

    DCHECK_EQ(state_.load(std::memory_order_relaxed), kUnnotified)
        << "Notify() method called more than once for "
        << "PermanentEvent object " << static_cast<void*>(this);

    list = cases_to_be_selected_;
    cases_to_be_selected_ = nullptr;
    if (list == nullptr) {
      state_.store(kNotified, std::memory_order_release);
      return;
    }
    // Publish kNotifying while releasing mu_ so selector->mu is never locked
    // under a SpinLock. Unregister() and ~PermanentEvent() wait for kNotified.
    state_.store(kNotifying, std::memory_order_release);
  }

  // The transition to a notified state is a permanent one, so we tear down any
  // enqueued cases before publishing kNotified.
  internal::CaseInSelectClause* cur = list;
  do {
    internal::CaseInSelectClause* next = cur->next;
    cur->prev = nullptr;
    cur->next = cur;
    {
      thread::MutexLock l2(&cur->selector->mu);
      cur->TryPick();
    }
    cur = next;
  } while (cur != list);

  state_.store(kNotified, std::memory_order_release);
}

bool PermanentEvent::HasBeenNotified() const {
  return state_.load(std::memory_order_acquire) == kNotified;
}

// Handle() always returns false, so no Select clause will select this case.
class NonSelectable final : public internal::Selectable {
 public:
  NonSelectable() = default;
  ~NonSelectable() override = default;

  bool Handle(internal::CaseInSelectClause*, bool) override { return false; }

  void Unregister(internal::CaseInSelectClause*) override {}
};

Case NonSelectableCase() {
  static absl::NoDestructor<NonSelectable> non_selectable;
  return {non_selectable.get()};
}

// AlwaysSelectable: a trivial implementation of a Selectable.
class AlwaysSelectable final : public internal::Selectable {
 public:
  AlwaysSelectable() = default;
  ~AlwaysSelectable() override = default;

  bool Handle(internal::CaseInSelectClause* c, bool) override {
    thread::MutexLock lock(&c->selector->mu);
    // This selectable is always ready, so ask the selector to pick it.
    // Note: the selector still does not *have to* pick it if there are
    // other ready candidates.
    return c->TryPick();
  }

  void Unregister(internal::CaseInSelectClause*) override {}
};

Case AlwaysSelectableCase() {
  static absl::NoDestructor<AlwaysSelectable> always_selectable;
  return {always_selectable.get()};
}
}  // namespace thread
