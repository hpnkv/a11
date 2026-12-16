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

#ifndef A11_IO_INTERNAL_CANCELLATION_WAKE_H_
#define A11_IO_INTERNAL_CANCELLATION_WAKE_H_
#include <algorithm>
#include <functional>
#include <memory>

#include "a11/io/source.h"
#include "thread/fiber.h"
#include "thread/select.h"

namespace a11::io::internal {
/// One scoped watcher per native batch, never per request. Thread wakes the
/// kernel completion pump on cancellation/deadline; no periodic timer runs.
class CancellationWake {
 public:
  CancellationWake(const Control& control, std::function<void()> wake) {
    thread::CaseArray cases{done_.OnEvent()};
    absl::Time deadline = absl::InfiniteFuture();
    const Control* current = &control;
    for (unsigned depth = 0; current != nullptr && depth < 64;
         ++depth, current = current->parent) {
      deadline = std::min(deadline, current->deadline);
      if (current->cancel != nullptr) {
        cases.push_back(current->cancel->OnEvent());
      }
    }
    if (cases.size() == 1 && deadline == absl::InfiniteFuture()) {
      return;
    }
    watcher_ = thread::NewTree(
        {.name = "io-cancellation-wake"},
        [cases = std::move(cases), deadline, wake = std::move(wake)] {
          if (thread::SelectUntil(deadline, cases) != 0) {
            wake();
          }
        });
  }

  ~CancellationWake() {
    if (watcher_ != nullptr) {
      done_.Notify();
      watcher_->Join();
    }
  }

  CancellationWake(const CancellationWake&) = delete;
  CancellationWake& operator=(const CancellationWake&) = delete;

 private:
  thread::PermanentEvent done_;
  std::unique_ptr<thread::Fiber> watcher_;
};
}  // namespace a11::io::internal
#endif  // A11_IO_INTERNAL_CANCELLATION_WAKE_H_
