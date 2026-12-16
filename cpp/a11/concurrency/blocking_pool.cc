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

#include "a11/concurrency/blocking_pool.h"

#include <system_error>
#include <utility>

#include <absl/log/check.h>

#include "a11/exception_guard.h"
#include "thread/select.h"
#include "thread/selectables.h"

namespace a11 {
namespace {
thread_local const BlockingPool* absl_nullable current_pool = nullptr;
}

absl::StatusOr<std::unique_ptr<BlockingPool>> BlockingPool::Create(
    size_t workers, size_t queue_capacity) {
  if (workers == 0 || workers > 256 || queue_capacity == 0) {
    return absl::InvalidArgumentError(
        "Pool requires 1..256 workers and a queue");
  }
  auto pool = std::unique_ptr<BlockingPool>(new BlockingPool(queue_capacity));
  pool->workers_.reserve(workers);
  try {
    for (size_t i = 0; i < workers; ++i) {
      pool->workers_.emplace_back([ptr = pool.get()] { ptr->Run(); });
    }
  } catch (const std::system_error& error) {
    return absl::ResourceExhaustedError(error.what());
  }
  return pool;
}

BlockingPool::~BlockingPool() {
  CHECK(!IsWorker());
  {
    thread::MutexLock lock(&mu_);
    closing_ = true;
    cv_.SignalAll();
  }
  for (auto& worker : workers_) {
    worker.join();
  }
}

absl::Status BlockingPool::Execute(std::function<absl::Status()> work) {
  if (!work) {
    return absl::InvalidArgumentError("Empty blocking operation");
  }
  auto guarded =
      exception_guard::WrapNoexcept(std::move(work), "blocking operation");
  if (IsWorker()) {
    return guarded();
  }
  thread::PermanentEvent done;
  absl::Status result;
  auto admitted = TryPost([&] {
    result = guarded();
    done.Notify();
  });
  if (!admitted.ok()) {
    return admitted;
  }
  thread::Select({done.OnEvent()});
  return result;
}

bool BlockingPool::IsWorker() const {
  return current_pool == this;
}

absl::Status BlockingPool::TryPost(std::function<void()> work) {
  if (!work) {
    return absl::InvalidArgumentError("Empty pool callback");
  }
  auto guarded =
      exception_guard::WrapNoexcept(std::move(work), "blocking pool callback");
  thread::MutexLock lock(&mu_);
  if (closing_) {
    return absl::FailedPreconditionError("Pool is closing");
  }
  if (queue_.size() >= capacity_) {
    return absl::ResourceExhaustedError("Pool queue is full");
  }
  queue_.push_back(std::move(guarded));
  cv_.Signal();
  return absl::OkStatus();
}

void BlockingPool::WaitIdle() {
  CHECK(!IsWorker());
  thread::MutexLock lock(&mu_);
  while (!queue_.empty() || active_ != 0) {
    cv_.Wait(&mu_);
  }
}

void BlockingPool::Run() {
  current_pool = this;
  while (true) {
    absl::AnyInvocable<void() const noexcept> work;
    {
      thread::MutexLock lock(&mu_);
      while (queue_.empty() && !closing_) {
        cv_.Wait(&mu_);
      }
      if (queue_.empty()) {
        break;
      }
      work = std::move(queue_.front());
      queue_.pop_front();
      ++active_;
    }
    work();
    work = {};
    {
      thread::MutexLock lock(&mu_);
      --active_;
      cv_.SignalAll();
    }
  }
  current_pool = nullptr;
}
}  // namespace a11
