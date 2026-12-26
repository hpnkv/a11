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

#ifndef A11_CONCURRENCY_BLOCKING_POOL_H_
#define A11_CONCURRENCY_BLOCKING_POOL_H_

#include <deque>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/factory.h"
#include "thread/boost_primitives.h"

namespace a11 {

/// Fixed OS workers for blocking I/O and sustained computation, separate from
/// the cooperative pool. Queue admission is nonblocking and bounded. Callbacks
/// are wrapped at adoption; an escaping exception is logged as a status.
/// Destruction drains and joins work and must run outside the pool's workers.
/// Callers serialize destruction against public calls and retain callback
/// resources.
class BlockingPool final : public a11::Factory<BlockingPool> {
  friend class a11::Factory<BlockingPool>;

 public:
  ~BlockingPool();
  BlockingPool(const BlockingPool&) = delete;
  BlockingPool& operator=(const BlockingPool&) = delete;
  /// ResourceExhausted means no admission. Rejected callbacks are not run.
  absl::Status TryPost(std::function<void()> work);
  /// Waits for all currently accepted work; concurrent producers may extend it.
  void WaitIdle();
  /// Runs one accepted operation and waits without occupying a cooperative
  /// worker. Cancellation of the waiting fiber still drains accepted work.
  /// Work observes its own cancellation source. Nested calls from this pool's
  /// workers execute inline. Saturation returns ResourceExhausted.
  absl::Status Execute(std::function<absl::Status()> work);

  size_t concurrency() const { return workers_.size(); }

  bool IsWorker() const;

 private:
  explicit BlockingPool(size_t workers, size_t queue_capacity = 64)
      : requested_workers_(workers), capacity_(queue_capacity) {}

  absl::Status Initialize();
  void Run();
  const size_t requested_workers_;
  const size_t capacity_;
  thread::Mutex mu_;
  thread::CondVar cv_;
  std::deque<absl::AnyInvocable<void() const noexcept>> queue_
      ABSL_GUARDED_BY(mu_);
  size_t active_ ABSL_GUARDED_BY(mu_) = 0;
  bool closing_ ABSL_GUARDED_BY(mu_) = false;
  std::vector<std::thread> workers_;
};
}  // namespace a11
#endif  // A11_CONCURRENCY_BLOCKING_POOL_H_
