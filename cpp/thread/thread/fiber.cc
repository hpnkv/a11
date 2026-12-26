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

#include "thread/fiber.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/container/inlined_vector.h>
#include <absl/log/check.h>

#include "thread/boost_primitives.h"
#include "thread/fiber_diagnostics.h"
#include "thread/select.h"
#include "thread/thread_pool.h"

namespace thread {
namespace {

std::atomic<size_t> live_fibers = 0;
std::atomic<size_t> created_fibers = 0;

void InitDiagnostics(FiberDiagnostics* record, const Fiber* parent,
                     std::string_view name, void* creation_pc) {
  record->id = internal::NextFiberId();
  record->parent_id = parent == nullptr ? 0 : parent->Diagnostics().id;
  record->creation_pc = creation_pc;
  const size_t length = std::min(name.size(), kFiberNameCapacity - 1);
  if (length != 0) {
    std::memcpy(record->name, name.data(), length);
  }
}

}  // namespace

namespace internal {

size_t LiveFiberCountForTesting() {
  return live_fibers.load(std::memory_order_acquire);
}

size_t CreatedFiberCountForTesting() {
  return created_fibers.load(std::memory_order_acquire);
}

}  // namespace internal

bool IsFiberDetached(const Fiber* absl_nonnull fiber) {
  return ABSL_TS_UNCHECKED_READ(fiber->detached_)
      .load(std::memory_order_relaxed);
}

struct ThreadLocalFiber {
  std::unique_ptr<Fiber> f;

  ~ThreadLocalFiber() {
    // This destructor is called while destroying thread-local storage. If it is
    // null, there is no dynamic fiber for this thread.
    DVLOG(2) << "PerThreadDynamicFiber destructor called: " << f.get();
    if (f != nullptr) {
      // Retire the placeholder without touching the fiber scheduler:
      f->RetireUnstarted();
      f.reset();
    }
  }
};

static thread_local ThreadLocalFiber kPerThreadNoOpFiber;

Fiber::Fiber(Unstarted, InvocableWork work, Fiber* parent)
    : work_(std::move(work)),
      parent_(parent),
      tree_options_(parent->tree_options_),
      next_sibling_(this),
      prev_sibling_(this) {
  ConstructBoostState();
  InitDiagnostics(&diagnostics_, parent, {}, __builtin_return_address(0));
  internal::RegisterFiberDiagnostics(&diagnostics_);
  live_fibers.fetch_add(1, std::memory_order_relaxed);
  created_fibers.fetch_add(1, std::memory_order_relaxed);
  // Note: We become visible to cancellation as soon as we're added to parent.
  thread::MutexLock lock(&parent_->mu_);
  CHECK_EQ(parent_->state_, RUNNING);
  parent->PushBackChild(this);
  if (parent_->cancellation_.HasBeenNotified()) {
    // Fibers adjoined to a cancelled tree inherit implicit cancellation.
    DVLOG(2) << "F " << this << " joining cancelled sub-tree.";
    Cancel();
  }
}

Fiber::Fiber(Unstarted, InvocableWork work, TreeOptions&& tree_options)
    : work_(std::move(work)),
      parent_(nullptr),
      tree_options_(tree_options),
      next_sibling_(this),
      prev_sibling_(this) {
  ConstructBoostState();
  InitDiagnostics(&diagnostics_, nullptr, tree_options_.name,
                  __builtin_return_address(0));
  internal::RegisterFiberDiagnostics(&diagnostics_);
  live_fibers.fetch_add(1, std::memory_order_relaxed);
  created_fibers.fetch_add(1, std::memory_order_relaxed);
}

Fiber::~Fiber() {
  CHECK_EQ(JOINED, state_) << "F " << this << " attempting to destroy an "
                           << "unjoined Fiber.  (Did you forget to Join() "
                           << "on a child?)";
  DCHECK(first_child_ == nullptr);
  DCHECK(!reap_registered_);
  {
    internal::SpinLockGuard cancel_lock(&cancel_splk_);
    DCHECK(active_waiter_ == nullptr);
  }

  DVLOG(2) << "F " << this << " destroyed";
  // Before DestroyBoostState, which releases the stack: a reader holding the
  // registry lock must not find a fiber whose stack has been unmapped.
  internal::UnregisterFiberDiagnostics(&diagnostics_);
  DestroyBoostState();
  live_fibers.fetch_sub(1, std::memory_order_release);
}

Fiber* absl_nullable GetPerThreadFiberPtr() {
  if (Fiber* fiber = internal::GetScheduledFiberPtr();
      ABSL_PREDICT_TRUE(fiber != nullptr)) {
    return fiber;
  }

  // Otherwise, return the thread-local no-op fiber (not caring if it has been
  // created or not).
  return kPerThreadNoOpFiber.f.get();
}

Fiber* absl_nonnull Fiber::Current() {
  if (Fiber* current_fiber = GetPerThreadFiberPtr();
      ABSL_PREDICT_TRUE(current_fiber != nullptr)) {
    return current_fiber;
  }

  // We only reach here if we're 1) not under any Fiber, 2) this thread does not
  // yet have a thread-local fiber. We can (and should) create and return it.
  struct MakeUniqueEnabler final : Fiber {
    MakeUniqueEnabler() : Fiber(Unstarted{}, InvocableWork(), TreeOptions{}) {}
  };

  kPerThreadNoOpFiber.f = std::make_unique<MakeUniqueEnabler>();
  kPerThreadNoOpFiber.f->diagnostics_.wait_kind.store(
      WaitKind::kThreadPlaceholder, std::memory_order_relaxed);
  DVLOG(2) << "Current() called (new static thread-local fiber created): "
           << kPerThreadNoOpFiber.f.get();

  return kPerThreadNoOpFiber.f.get();
}

void Fiber::Join() {
  // Join must be externally called and so can never be valid when detached.  It
  // is important to detect this since we may not safely proceed beyond Select()
  // in this case.
  DCHECK(!IsFiberDetached(this)) << "Join() on detached fiber.";

  {
    thread::MutexLock lock(&mu_);
    CHECK(state_ != JOINED) << "Join() called on already joined fiber.";
  }

  const Fiber* current_fiber = GetPerThreadFiberPtr();
  CHECK(this != current_fiber) << "Fiber trying to join itself!";
  if (parent_ != nullptr) {
    CHECK(parent_ == current_fiber) << "Join() called from non-parent fiber";
  }

  InternalJoin();
}

namespace {

// Finished, guaranteed-joinable fibers waiting for a worker to join and
// destroy them.
struct ReapEntry {
  std::unique_ptr<Fiber> fiber;
  absl::AnyInvocable<void() &&> on_finished;
};

std::mutex& ReapMutex() {
  static absl::NoDestructor<std::mutex> mu;
  return *mu;
}

std::vector<ReapEntry>& ReadyReapQueue() {
  static absl::NoDestructor<std::vector<ReapEntry>> queue;
  return *queue;
}

// ReadyReapQueue().size(), readable without the lock.
std::atomic<size_t>& ReapPending() {
  static absl::NoDestructor<std::atomic<size_t>> pending{0};
  return *pending;
}

void EnqueueReadyReap(std::unique_ptr<Fiber> fiber,
                      absl::AnyInvocable<void() &&> on_finished) {
  const std::lock_guard<std::mutex> lock(ReapMutex());
  std::vector<ReapEntry>& queue = ReadyReapQueue();
  queue.push_back(ReapEntry{.fiber = std::move(fiber),
                            .on_finished = std::move(on_finished)});
  // Written under the lock, so it always agrees with the queue as of the last
  // release. Readers are relaxed and so may lag by nanoseconds, which costs at
  // worst a drain deferred to the next pass round a worker's loop.
  ReapPending().store(queue.size(), std::memory_order_release);
}

}  // namespace

// Update *this to a FINISHED state. Returns whether the fiber was detached when
// marked finished.
bool Fiber::MarkFinished() {
  std::unique_ptr<Fiber> reap_fiber;
  absl::AnyInvocable<void() &&> reap_on_finished;
  bool detached = false;
  {
    thread::MutexLock lock(&mu_);
    DCHECK_EQ(state_, RUNNING);

    state_ = FINISHED;
    detached = detached_.load(std::memory_order_relaxed);

    // Any fiber can have detached children.
    if (first_child_ == nullptr) {
      joinable_.Notify();
      // Although joinable_ is true, any foreign call to Join() also needs to
      // acquire mu_, thus we can't be deleted yet.
      if (reap_registered_) {
        DCHECK(!detached);
        reap_registered_ = false;
        reap_fiber.reset(this);
        reap_on_finished = std::move(reap_on_finished_);
      }
    }
  }
  if (reap_fiber != nullptr) {
    EnqueueReadyReap(std::move(reap_fiber), std::move(reap_on_finished));
  }
  return detached;
}

// Record that the Join() requirement has been satisfied. In the case of a
// detached fiber this may have been internally generated.
void Fiber::MarkJoined() {
  DCHECK(joinable_.HasBeenNotified());

  bool has_parent;
  {
    thread::MutexLock lock(&mu_);
    DCHECK(first_child_ == nullptr);
    if (state_ == JOINED) {
      return;  // Already joined.
    }
    DCHECK_EQ(state_, FINISHED);
    DVLOG(2) << "F " << this << " joined";
    state_ = JOINED;
    has_parent = parent_ != nullptr;
  }
  if (has_parent) {
    std::unique_ptr<Fiber> parent_reap_fiber;
    absl::AnyInvocable<void() &&> parent_reap_on_finished;
    {
      thread::MutexLock lock(&parent_->mu_);
      parent_->UnlinkChild(this);
      if (parent_->first_child_ == nullptr && parent_->state_ == FINISHED) {
        parent_->joinable_.Notify();
        if (parent_->reap_registered_) {
          parent_->reap_registered_ = false;
          parent_reap_fiber.reset(parent_);
          parent_reap_on_finished = std::move(parent_->reap_on_finished_);
        }
      }
    }
    if (parent_reap_fiber != nullptr) {
      EnqueueReadyReap(std::move(parent_reap_fiber),
                       std::move(parent_reap_on_finished));
    }
  } else {
    // // We were joined and have no parent. All of our children must already be
    // // joined. Release our ref on the scheduler.
    // tree_scheduler_.Unref();
  }
}

void Fiber::InternalJoin() {
  {
    THREAD_WAIT_SCOPE(wait, WaitKind::kJoin, &diagnostics_);
    Select({joinable_.OnEvent()});
  }
  MarkJoined();
}

size_t PendingReapCount() {
  return ReapPending().load(std::memory_order_relaxed);
}

void ReapWhenFinished(std::unique_ptr<Fiber> fiber,
                      absl::AnyInvocable<void() &&> on_finished) {
  if (fiber == nullptr) {
    return;
  }
  bool already_joinable = false;
  {
    thread::MutexLock lock(&fiber->mu_);
    DCHECK(!fiber->detached_.load(std::memory_order_relaxed));
    DCHECK_NE(fiber->state_, Fiber::JOINED);
    DCHECK(!fiber->reap_registered_);
    if (fiber->state_ == Fiber::FINISHED && fiber->first_child_ == nullptr) {
      already_joinable = true;
    } else {
      fiber->reap_registered_ = true;
      fiber->reap_on_finished_ = std::move(on_finished);
      // Ownership transfers to `fiber` until MarkFinished() or the last
      // child's MarkJoined() moves it onto ReadyReapQueue().
      (void)fiber.release();
    }
  }
  if (already_joinable) {
    EnqueueReadyReap(std::move(fiber), std::move(on_finished));
  }
}

void ReapFinishedFibers() {
  // Bounded work per call, and never blocking. ReadyReapQueue() holds only
  // fibers whose joinable_ event has already been notified, so no scanning of
  // still-running fibers is needed.
  constexpr size_t kMaxReapPerPass = 32;

  // The no-work gate.
  if (PendingReapCount() == 0) {
    return;
  }

  absl::InlinedVector<ReapEntry, kMaxReapPerPass> ready;
  {
    std::unique_lock<std::mutex> lock(ReapMutex(), std::try_to_lock);
    if (!lock.owns_lock()) {
      return;
    }
    std::vector<ReapEntry>& queue = ReadyReapQueue();
    if (queue.empty()) {
      return;
    }
    const size_t take = std::min(kMaxReapPerPass, queue.size());
    for (size_t i = 0; i < take; ++i) {
      ready.push_back(std::move(queue.back()));
      queue.pop_back();
    }
    ReapPending().store(queue.size(), std::memory_order_relaxed);
  }
  for (ReapEntry& entry : ready) {
    // Join first: the fiber has finished, so this returns without suspending
    // and leaves it safe to destroy.
    entry.fiber->Join();
    // Then let the owner clear its pointer, under the owner's own lock,
    // *before* the fiber is destroyed. Reversing these two lines is the bug
    // this ordering exists to prevent.
    if (entry.on_finished != nullptr) {
      std::move(entry.on_finished)();
    }
    entry.fiber.reset();
  }
}

void Fiber::RetireUnstarted() ABSL_NO_THREAD_SAFETY_ANALYSIS {
  // Called only from ~ThreadLocalFiber, on the per-thread placeholder that
  // Current() creates for a thread which never ran under a real fiber.
  CHECK(parent_ == nullptr)
      << "F " << this << " RetireUnstarted() on a non-root fiber.";
  CHECK(first_child_ == nullptr)
      << "F " << this << " RetireUnstarted() with live child fibers.";
  CHECK_EQ(state_, RUNNING)
      << "F " << this << " RetireUnstarted() on a started fiber.";
  cancellation_.RetireUnobserved();
  joinable_.RetireUnobserved();
  state_ = JOINED;
}

void Fiber::Cancel() ABSL_NO_THREAD_SAFETY_ANALYSIS {
  auto current = this;
  while (true) {
    DCHECK(current != nullptr);
    // We visit nodes in post-order, traversing each child sub-tree by sibling
    // position before operating on the parent.  We hold all "mu_"s up to and
    // including the initiating parent fiber node.
    current->mu_.Lock();

    // Check whether the fiber we're currently visiting has already been
    // cancelled.
    bool cancelled = current->cancellation_.HasBeenNotified();

    // If we have children, and we're already cancelled, then they must be also.
    // If we have children, and we're not cancelled, we must visit them before
    // operating on "fiber".
    if (!cancelled && current->first_child_ != nullptr) {
      // Equivalent recursion note: recursive call.
      current = current->first_child_;
      continue;
    }

    while (true) {
      if (!cancelled) {
        current->cancellation_.Notify();
        internal::SpinLockGuard cancel_lock(&current->cancel_splk_);
        current->cancel_flag_ = true;
        if (current->active_waiter_ != nullptr) {
          internal::WakeCondVarWaiter(current->active_waiter_);
        }
      }

      class ScopedMutexUnlocker {
       public:
        explicit ScopedMutexUnlocker(thread::Mutex* mu) : mu_(*mu) {}

        ~ScopedMutexUnlocker() { mu_.Unlock(); }

       private:
        thread::Mutex& mu_;
      };

      ScopedMutexUnlocker unlock_mu(&current->mu_);

      // Once we reach the fiber (*this) parenting cancellation, we're finished.
      if (current == this) {
        return;
      }

      DCHECK(current->parent_ != nullptr);
      DCHECK(current->parent_->first_child_ != nullptr);

      // If there is an unvisited sibling, we go there to process it.
      if (current->next_sibling_ != current->parent_->first_child_) {
        current = current->next_sibling_;
        break;
      }

      // We've reached the final sibling in this subtree.
      current = current->parent_;

      // Reached child => traversal spans our parent, which must need
      // cancellation.
      cancelled = false;
    }
  }
}
}  // namespace thread
