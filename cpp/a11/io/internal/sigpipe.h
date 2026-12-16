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

#ifndef A11_IO_INTERNAL_SIGPIPE_H_
#define A11_IO_INTERNAL_SIGPIPE_H_
#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <csignal>

#include <pthread.h>
#include <time.h>

namespace a11::io::internal {
/// Suppresses only SIGPIPE newly generated while this OS thread writes. No
/// fiber suspension is allowed within this scope. Existing masks are restored.
class SigpipeScope {
 public:
  explicit SigpipeScope(bool needed = true) {
    if (!needed) {
      return;
    }
    sigemptyset(&set_);
    sigaddset(&set_, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &set_, &previous_) != 0) {
      return;
    }
    active_ = true;
    sigset_t pending;
    sigpending(&pending);
    consume_ = sigismember(&pending, SIGPIPE) == 0 &&
               sigismember(&previous_, SIGPIPE) == 0;
  }

  ~SigpipeScope() {
    const int error = errno;
    if (active_) {
      if (consume_) {
#if defined(__APPLE__)
        sigset_t pending;
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE)) {
          int received = 0;
          sigwait(&set_, &received);
        }
#else
        timespec zero{};
        while (sigtimedwait(&set_, nullptr, &zero) < 0 && errno == EINTR) {}
#endif
      }
      pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }
    errno = error;
  }

 private:
  sigset_t set_{};
  sigset_t previous_{};
  bool active_ = false, consume_ = false;
};
}  // namespace a11::io::internal
#endif
#endif  // A11_IO_INTERNAL_SIGPIPE_H_
