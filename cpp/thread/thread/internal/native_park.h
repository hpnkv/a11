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

#ifndef THREAD_INTERNAL_NATIVE_PARK_H_
#define THREAD_INTERNAL_NATIVE_PARK_H_

#include <chrono>
#include <condition_variable>
#include <mutex>

#include <absl/base/nullability.h>
#include <absl/log/check.h>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <time.h>
#endif

namespace thread::internal {
// A single native worker's park, paired with its native mutex and wake epoch.
// Windows uses a high-resolution timer without changing process timer policy.
// macOS uses pthread_cond_timedwait_relative_np to avoid libc++'s
// steady_clock->system_clock gettimeofday() conversion on every timed park.
class NativePark {
 public:
#if defined(_WIN32)
  NativePark()
      : wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
        timer_(CreateWaitableTimerExW(nullptr, nullptr,
                                      CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_ALL_ACCESS)) {
    CHECK(wake_ != nullptr);
    CHECK(timer_ != nullptr);
  }

  ~NativePark() {
    CloseHandle(timer_);
    CloseHandle(wake_);
  }
#elif defined(__APPLE__)
  NativePark() { CHECK_EQ(pthread_cond_init(&cond_, nullptr), 0); }

  ~NativePark() { (void)pthread_cond_destroy(&cond_); }
#else
  NativePark() = default;
#endif
  NativePark(const NativePark&) = delete;
  NativePark& operator=(const NativePark&) = delete;

  void Notify() {
#if defined(_WIN32)
    CHECK(SetEvent(wake_));
#elif defined(__APPLE__)
    (void)pthread_cond_signal(&cond_);
#else
    cv_.notify_one();
#endif
  }

  template <typename Predicate>
  bool WaitUntil(std::unique_lock<std::mutex>* absl_nonnull lock,
                 std::chrono::steady_clock::time_point deadline,
                 const Predicate& ready) {
#if defined(_WIN32)
    while (!ready()) {
      const auto remaining = deadline - std::chrono::steady_clock::now();
      if (remaining <= std::chrono::steady_clock::duration::zero()) {
        return false;
      }
      LARGE_INTEGER due{};
      const auto nanos =
          std::chrono::duration_cast<std::chrono::nanoseconds>(remaining)
              .count();
      due.QuadPart = -(nanos / 100 + 1);
      CHECK(SetWaitableTimerEx(timer_, &due, 0, nullptr, nullptr, nullptr, 0));
      const HANDLE handles[] = {wake_, timer_};
      lock->unlock();
      const DWORD result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
      lock->lock();
      (void)CancelWaitableTimer(timer_);
      CHECK(result == WAIT_OBJECT_0 || result == WAIT_OBJECT_0 + 1);
      if (result == WAIT_OBJECT_0 + 1) {
        return ready();
      }
    }
    return true;
#elif defined(__APPLE__)
    while (!ready()) {
      const auto remaining = deadline - std::chrono::steady_clock::now();
      if (remaining <= std::chrono::steady_clock::duration::zero()) {
        return false;
      }
      const auto nanos =
          std::chrono::duration_cast<std::chrono::nanoseconds>(remaining)
              .count();
      struct timespec rel{};
      rel.tv_sec = static_cast<time_t>(nanos / 1000000000LL);
      rel.tv_nsec = static_cast<long>(nanos % 1000000000LL);
      const int rc = pthread_cond_timedwait_relative_np(
          &cond_, lock->mutex()->native_handle(), &rel);
      if (rc == ETIMEDOUT) {
        return ready();
      }
    }
    return true;
#else
    return cv_.wait_until(*lock, deadline, ready);
#endif
  }

 private:
#if defined(_WIN32)
  HANDLE absl_nullable wake_;
  HANDLE absl_nullable timer_;
#elif defined(__APPLE__)
  pthread_cond_t cond_{};
#else
  std::condition_variable cv_;
#endif
};
}  // namespace thread::internal
#endif  // THREAD_INTERNAL_NATIVE_PARK_H_
