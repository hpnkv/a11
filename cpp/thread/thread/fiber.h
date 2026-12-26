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

#ifndef THREAD_FIBER_FIBER_H_
#define THREAD_FIBER_FIBER_H_

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>

#include <absl/functional/any_invocable.h>
#include <absl/log/check.h>

#include "thread/boost_primitives.h"
#include "thread/fiber_diagnostics.h"
#include "thread/internal/spinlock.h"
#include "thread/selectables.h"

namespace thread {
enum class StackType {
  kFixedSize,
  kSegmented,
};

struct TreeOptions {
  // Zero selects Thread's configured default. Root fibers may choose a larger
  // stack for unusually deep user code; child fibers inherit their parent's
  // effective size.
  size_t stack_size = 0;
  StackType stack_type = StackType::kFixedSize;
  // Shown in fiber reports; see thread/introspect.h. Copied into the fiber's
  // own storage, truncating at kFiberNameCapacity, so a literal or a temporary
  // both work. Not inherited by child fibers.
  std::string_view name = {};
};

using InvocableWork = absl::AnyInvocable<void() &&>;

template <typename F>
concept InvocableWithNoArgsAndReturnsVoid =
    std::is_invocable_v<std::decay_t<F>> &&
    std::is_same_v<std::invoke_result_t<F>, void>;

template <typename F>
InvocableWork MakeInvocable(F&& f) requires
    InvocableWithNoArgsAndReturnsVoid<F> {
  return InvocableWork(std::forward<F>(f));
}

class Fiber;

namespace internal {
class CondVarWaiter;
void WakeCondVarWaiter(CondVarWaiter* absl_nonnull waiter) noexcept;
std::unique_ptr<Fiber> CreateTree(InvocableWork f, TreeOptions&& tree_options);
size_t LiveFiberCountForTesting();
size_t CreatedFiberCountForTesting();
}  // namespace internal

Fiber* absl_nullable GetPerThreadFiberPtr();

class Fiber {
 public:
  template <typename F>
  explicit Fiber(F&& f) requires InvocableWithNoArgsAndReturnsVoid<F>
      : Fiber(Unstarted{}, {std::forward<F>(f)}) {
    Start();
  }

  Fiber(const Fiber&) = delete;
  Fiber& operator=(const Fiber&) = delete;

  // REQUIRES: Join() must have been called.
  ~Fiber();

  // Return a pointer to the currently running fiber.
  static Fiber* absl_nonnull Current();

  void Cancel();
  void Join();

  bool Cancelled() const { return cancellation_.HasBeenNotified(); }

  // Whether Join() would return without suspending, i.e. the fiber has finished
  // and is waiting only to be reaped. Lets a reaper pick up finished fibers
  // without blocking on ones that are still running; see ReapFinishedFibers().
  bool Joinable() const { return joinable_.HasBeenNotified(); }

  Case OnCancel() const { return cancellation_.OnEvent(); }

  Case OnJoinable() const { return joinable_.OnEvent(); }

  // Wait state and identity, for thread/introspect.h.
  const FiberDiagnostics& Diagnostics() const { return diagnostics_; }

  FiberDiagnostics& Diagnostics() { return diagnostics_; }

 private:
  // No internal constructor starts the fiber. It is the caller's responsibility
  // to call Start() on the fiber.
  struct Unstarted {};

  // Internal constructor for root fibers.
  explicit Fiber(Unstarted, InvocableWork work, TreeOptions&& tree_options);
  // Internal constructor for child fibers.
  explicit Fiber(Unstarted, InvocableWork work,
                 Fiber* absl_nonnull parent = Current());

  void Start();
  bool MarkFinished();
  void MarkJoined();
  void InternalJoin();
  // Retire a never-started, per-thread placeholder fiber without entering the
  // fiber scheduler. See the definition for why the normal join path is unsafe
  // during thread-local teardown.
  void RetireUnstarted();

  void PushBackChild(Fiber* absl_nonnull child)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (first_child_ == nullptr) {
      first_child_ = child;
    } else {
      child->next_sibling_ = first_child_;
      child->prev_sibling_ = first_child_->prev_sibling_;
      first_child_->prev_sibling_->next_sibling_ = child;
      first_child_->prev_sibling_ = child;
    }
  }

  void UnlinkChild(const Fiber* absl_nonnull child)

      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (child->next_sibling_ == child) {
      DCHECK(first_child_ == child)
          << "Unlinking a child that's the \"only\" sibling on its level, but "
             "is not the first child.";
      first_child_ = nullptr;
      return;
    }

    child->next_sibling_->prev_sibling_ = child->prev_sibling_;
    child->prev_sibling_->next_sibling_ = child->next_sibling_;
    if (first_child_ == child) {
      first_child_ = child->next_sibling_;
    }
  }

  bool TryRegisterCondVarWaiter(
      internal::CondVarWaiter* absl_nonnull waiter) noexcept
      ABSL_LOCKS_EXCLUDED(cancel_splk_) {
    internal::SpinLockGuard lock(&cancel_splk_);
    if (cancel_flag_) {
      return false;
    }
    DCHECK(active_waiter_ == nullptr);
    active_waiter_ = waiter;
    return true;
  }

  void UnregisterCondVarWaiter(
      internal::CondVarWaiter* absl_nonnull waiter) noexcept
      ABSL_LOCKS_EXCLUDED(cancel_splk_) {
    internal::SpinLockGuard lock(&cancel_splk_);
    DCHECK(active_waiter_ == waiter);
    active_waiter_ = nullptr;
  }

  mutable thread::Mutex mu_;

  internal::SpinLock cancel_splk_ ABSL_ACQUIRED_AFTER(mu_);
  bool cancel_flag_ ABSL_GUARDED_BY(cancel_splk_) = false;
  internal::CondVarWaiter* absl_nullable active_waiter_
      ABSL_GUARDED_BY(cancel_splk_) = nullptr;

  InvocableWork work_;

  struct BoostState;
  static constexpr size_t kBoostStateSize = 32;
  static constexpr size_t kBoostStateAlignment = alignof(std::max_align_t);
  void ConstructBoostState();
  void DestroyBoostState();
  BoostState* absl_nonnull GetBoostState();
  const BoostState* absl_nonnull GetBoostState() const;
  alignas(kBoostStateAlignment) std::byte boost_state_[kBoostStateSize];

  // Whether this Fiber is self-joining. This is always set under lock, but is
  // an atomic to allow for reads during stats collection which cannot acquire
  // mutexes.
  std::atomic<bool> detached_ ABSL_GUARDED_BY(mu_) = false;

  enum State : uint8_t { RUNNING, FINISHED, JOINED };

  State state_ ABSL_GUARDED_BY(mu_) = RUNNING;

  Fiber* absl_nullable const parent_;
  const TreeOptions tree_options_;
  Fiber* absl_nullable first_child_ ABSL_GUARDED_BY(mu_) = nullptr;
  Fiber* absl_nullable next_sibling_;
  Fiber* absl_nullable prev_sibling_;

  // Set by ReapWhenFinished() when the fiber is not yet joinable. Owned
  // exclusively by `this` until MarkFinished() or the last child's
  // MarkJoined() fires joinable_.Notify() and transfers ownership to the
  // ready-to-reap queue.
  bool reap_registered_ ABSL_GUARDED_BY(mu_) = false;
  absl::AnyInvocable<void() &&> reap_on_finished_ ABSL_GUARDED_BY(mu_);

  PermanentEvent cancellation_;
  PermanentEvent joinable_;

  FiberDiagnostics diagnostics_;

  friend std::unique_ptr<Fiber> internal::CreateTree(
      InvocableWork f, TreeOptions&& tree_options);

  friend class CondVar;
  friend struct ThreadLocalFiber;
  friend bool IsFiberDetached(const Fiber* absl_nonnull fiber);
  friend void Detach(std::unique_ptr<Fiber> fiber);
  friend void ReapWhenFinished(std::unique_ptr<Fiber> fiber,
                               absl::AnyInvocable<void() &&> on_finished);
};

namespace internal {
inline std::unique_ptr<Fiber> CreateTree(InvocableWork f,
                                         TreeOptions&& tree_options) {
  struct MakeUniqueEnabler final : Fiber {
    MakeUniqueEnabler(InvocableWork work, TreeOptions options)
        : Fiber(Fiber::Unstarted{}, std::move(work), std::move(options)) {}
  };

  auto fiber = std::make_unique<MakeUniqueEnabler>(std::move(f),
                                                   std::move(tree_options));
  fiber->Start();
  return fiber;
}
}  // namespace internal

template <typename F>
[[nodiscard]] std::unique_ptr<Fiber> NewTree(TreeOptions tree_options, F&& f) {
  return internal::CreateTree(MakeInvocable(std::forward<F>(f)),
                              std::move(tree_options));
}

inline void Detach(std::unique_ptr<Fiber> fiber) {
  {
    thread::MutexLock lock(&fiber->mu_);
    DCHECK(!fiber->detached_.load(std::memory_order_relaxed))
        << "Detach() called on already detached fiber, this should not be "
           "possible without calling WrapUnique or similar on a Fiber* you do "
           "not own.";
    // If the fiber is FINISHED, we need to join it since it has passed the
    // point where it would be self joined and deleted if detached.
    if (fiber->state_ != Fiber::FINISHED) {
      fiber->detached_.store(true, std::memory_order_relaxed);
      fiber.release();  // Fiber will delete itself.
    }
  }
  if (ABSL_PREDICT_FALSE(fiber != nullptr)) {
    fiber->InternalJoin();
  }
}

/**
 * @brief Transfer a started fiber to the pool for joining and destruction.
 *
 * The fiber pointer remains valid until the completion callback clears the
 * caller's handle. `Submit` uses this for fibers represented by a Future.
 *
 * @param fiber
 *   A started fiber. Ownership passes here.
 * @param on_finished
 *   Runs after joining and before destruction under the caller's pointer lock.
 *   Must not block for long or join the fiber.
 */
void ReapWhenFinished(std::unique_ptr<Fiber> fiber,
                      absl::AnyInvocable<void() &&> on_finished);

/**
 * @brief Join and destroy finished fibers handed to ReapWhenFinished().
 *
 * Called by pool workers as they come round, so reaping costs no fiber of its
 * own.
 * Only touches fibers whose `Joinable()` is already true, so it never blocks on
 * work still running.
 *
 * Returns immediately, touching no lock, when nothing is pending; see
 * PendingReapCount().
 */
void ReapFinishedFibers();

/**
 * @brief
 *   How many fibers are waiting to be reaped, without taking the reap lock.
 *
 * A hint, not a fence: the count may change the moment it is read. It exists
 * so a caller in a hot loop can decide whether a drain is worth attempting at
 * all. Zero is exact in the only direction that matters -- there is genuinely
 * nothing queued, so a drain would find nothing -- because the count is
 * decremented only after an entry has been removed from the queue.
 */
size_t PendingReapCount();

template <typename F>
void Detach(TreeOptions tree_options, F&& f) {
  Detach(NewTree(std::move(tree_options), std::forward<F>(f)));
}

inline bool Cancelled() {
  const Fiber* fiber_ptr = GetPerThreadFiberPtr();
  if (fiber_ptr == nullptr) {
    // Only threads which are already fibers could be cancelled.
    return false;
  }
  return fiber_ptr->Cancelled();
}

inline Case OnCancel() {
  const Fiber* current_fiber = Fiber::Current();
  if (current_fiber == nullptr) {
    return NonSelectableCase();
  }
  return current_fiber->OnCancel();
}
}  // namespace thread

#endif  // THREAD_FIBER_FIBER_H_
