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

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "a11/process/internal/launch.h"

namespace a11::process::internal {
absl::Status OpenPipe(int* absl_nonnull descriptors) {
#if defined(__linux__)
  const int opened = ::pipe2(descriptors, O_CLOEXEC);
#else
  const int opened = ::pipe(descriptors);
#endif
  return opened == 0 ? absl::OkStatus()
                     : ErrnoStatus(errno, "Create process pipe");
}

std::int64_t MaxRssBytes(std::int64_t native_value) {
  return native_value * 1024;
}

absl::StatusOr<int> Spawn(const ChildPlan& plan, ChildSetup setup, int stdin_fd,
                          int stdout_fd, int stderr_fd, int report) {
  const pid_t pid = ::fork();
  if (pid < 0) {
    return ErrnoStatus(errno, "cannot fork");
  }
  if (pid == 0) {
    const int report_fd = report;
    const auto fail = [report_fd](int reason) {
      // A short write here is not something the child can do anything about,
      // and the parent treats a truncated report as "it failed, unclear why".
      const ssize_t ignored = ::write(report_fd, &reason, sizeof(reason));
      (void)ignored;
      ::_exit(127);
    };
    if (::dup2(stdin_fd, STDIN_FILENO) < 0) {
      fail(errno);
    }
    if (::dup2(stdout_fd, STDOUT_FILENO) < 0) {
      fail(errno);
    }
    if (::dup2(stderr_fd, STDERR_FILENO) < 0) {
      fail(errno);
    }
    if ((plan.cwd_descriptor() >= 0 && ::fchdir(plan.cwd_descriptor()) != 0) ||
        (plan.cwd_descriptor() < 0 && plan.cwd() != nullptr &&
         ::chdir(plan.cwd()) != 0)) {
      fail(errno);
    }
    // Its own process group, so signalling the child does not signal this
    // process, and so a child that spawns children of its own can be stopped as
    // a group rather than leaving orphans behind.
    (void)::setpgid(0, 0);
    // After chdir -- the working directory has to be resolvable before the
    // ruleset takes effect -- and before exec, which is the only order in which
    // the restriction covers the program rather than this frame.
    if (const int reason =
            setup.apply == nullptr ? 0 : setup.apply(setup.context);
        reason != 0) {
      fail(reason);
    }
    // A pointer assignment, which is safe here where an allocation would not
    // be: execvpe is not portable, and execvp reads this.
    environ = plan.envp();
    ::execvp(plan.program(), plan.argv());
    fail(errno);
  }
  return pid;
}

absl::StatusOr<int> SpawnTerminal(const ChildPlan& plan, ChildSetup setup,
                                  const char* absl_nonnull slave_path,
                                  int report) {
  const int slave_fd = ::open(slave_path, O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (slave_fd < 0) {
    return ErrnoStatus(errno, "cannot open slave pseudoterminal");
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    const int saved = errno;
    ::close(slave_fd);
    return ErrnoStatus(saved, "cannot fork terminal process");
  }
  if (pid == 0) {
    const int report_fd = report;
    const auto fail = [report_fd](int reason) {
      const ssize_t ignored = ::write(report_fd, &reason, sizeof(reason));
      (void)ignored;
      ::_exit(127);
    };
    if (::setsid() < 0) {
      fail(errno);
    }
    if (::ioctl(slave_fd, TIOCSCTTY, 0) < 0) {
      fail(errno);
    }
    if (::dup2(slave_fd, STDIN_FILENO) < 0 ||
        ::dup2(slave_fd, STDOUT_FILENO) < 0 ||
        ::dup2(slave_fd, STDERR_FILENO) < 0) {
      fail(errno);
    }
    if (slave_fd > STDERR_FILENO) {
      ::close(slave_fd);
    }
    if ((plan.cwd_descriptor() >= 0 && ::fchdir(plan.cwd_descriptor()) != 0) ||
        (plan.cwd_descriptor() < 0 && plan.cwd() != nullptr &&
         ::chdir(plan.cwd()) != 0)) {
      fail(errno);
    }
    if (const int reason =
            setup.apply == nullptr ? 0 : setup.apply(setup.context);
        reason != 0) {
      fail(reason);
    }
    environ = plan.envp();
    ::execvp(plan.program(), plan.argv());
    fail(errno);
  }
  ::close(slave_fd);
  return pid;
}
}  // namespace a11::process::internal
