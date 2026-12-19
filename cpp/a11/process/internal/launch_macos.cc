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

#include <array>

#include <absl/cleanup/cleanup.h>
#include <absl/strings/match.h>
#include <fcntl.h>
#include <paths.h>
#include <spawn.h>
#include <unistd.h>

#include "a11/process/internal/launch.h"

namespace a11::process::internal {
absl::Status OpenPipe(int* absl_nonnull descriptors) {
  return ::pipe(descriptors) == 0 ? absl::OkStatus()
                                  : ErrnoStatus(errno, "Create process pipe");
}

std::int64_t MaxRssBytes(std::int64_t native_value) {
  return native_value;
}

absl::StatusOr<int> Spawn(const ChildPlan& plan, ChildSetup setup, int stdin_fd,
                          int stdout_fd, int stderr_fd, int report) {
  // Darwin applies Seatbelt through the command prepared by the sandbox policy.
  // Launch directly through the kernel; allocator atfork callbacks cannot run
  // from a worker fiber in the child of a multithreaded host.
  (void)report;
  if (setup.apply != nullptr) {
    return absl::UnimplementedError(
        "Pre-exec hooks are not supported on macOS; wrap the command");
  }
  posix_spawn_file_actions_t files;
  int error = posix_spawn_file_actions_init(&files);
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare process file actions");
  }
  const absl::Cleanup destroy_files = [&] {
    (void)posix_spawn_file_actions_destroy(&files);
  };
  for (const auto& [source, destination] :
       std::array<std::pair<int, int>, 3>{{{stdin_fd, STDIN_FILENO},
                                           {stdout_fd, STDOUT_FILENO},
                                           {stderr_fd, STDERR_FILENO}}}) {
    error = posix_spawn_file_actions_adddup2(&files, source, destination);
    if (error != 0) {
      return ErrnoStatus(error, "cannot prepare a process pipe");
    }
  }
  if (plan.cwd_descriptor() >= 0 || plan.cwd() != nullptr) {
    error = plan.cwd_descriptor() >= 0
                ? posix_spawn_file_actions_addfchdir_np(&files,
                                                        plan.cwd_descriptor())
                : posix_spawn_file_actions_addchdir_np(&files, plan.cwd());
    if (error != 0) {
      return ErrnoStatus(error, "cannot prepare the process directory");
    }
  }
  posix_spawnattr_t attributes;
  error = posix_spawnattr_init(&attributes);
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare process attributes");
  }
  const absl::Cleanup destroy_attributes = [&] {
    (void)posix_spawnattr_destroy(&attributes);
  };
  error = posix_spawnattr_setflags(
      &attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT);
  if (error == 0) {
    error = posix_spawnattr_setpgroup(&attributes, 0);
  }
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare the process group");
  }

  // Search the child's PATH and cwd, including a deliberately empty PATH.
  // posix_spawnp searches the parent's environment instead.
  std::vector<std::string> candidates;
  if (std::strchr(plan.program(), '/') != nullptr) {
    candidates.emplace_back(plan.program());
  } else {
    std::string_view path = _PATH_DEFPATH;
    for (auto* entry = plan.envp(); *entry != nullptr; ++entry) {
      const std::string_view value(*entry);
      if (absl::StartsWith(value, "PATH=")) {
        path = value.substr(5);
        break;
      }
    }
    for (;;) {
      const auto separator = path.find(':');
      const auto directory = path.substr(0, separator);
      candidates.push_back(absl::StrCat(directory.empty() ? "." : directory,
                                        "/", plan.program()));
      if (separator == std::string_view::npos) {
        break;
      }
      path.remove_prefix(separator + 1);
    }
  }
  bool denied = false;
  for (auto& candidate : candidates) {
    pid_t pid = -1;
    error = posix_spawn(&pid, candidate.c_str(), &files, &attributes,
                        plan.argv(), plan.envp());
    if (error == ENOEXEC) {
      // execvp accepts executable shell text without a shebang.
      std::string shell = "/bin/sh";
      std::vector<char*> arguments{shell.data(), candidate.data()};
      for (auto* argument = plan.argv() + 1; *argument != nullptr; ++argument) {
        arguments.push_back(*argument);
      }
      arguments.push_back(nullptr);
      error = posix_spawn(&pid, shell.c_str(), &files, &attributes,
                          arguments.data(), plan.envp());
    }
    if (error == 0) {
      return pid;
    }
    denied |= error == EACCES;
    if (error != ENOENT && error != ENOTDIR && error != EACCES) {
      return ErrnoStatus(error, "cannot start the process");
    }
  }
  return ErrnoStatus(denied ? EACCES : ENOENT,
                     "cannot find the process program");
}

absl::StatusOr<int> SpawnTerminal(const ChildPlan& plan, ChildSetup setup,
                                  const char* absl_nonnull slave_path,
                                  int report) {
  (void)report;
  if (setup.apply != nullptr) {
    return absl::UnimplementedError(
        "Pre-exec hooks are not supported on macOS; wrap the command");
  }
  posix_spawn_file_actions_t files;
  int error = posix_spawn_file_actions_init(&files);
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare terminal file actions");
  }
  const absl::Cleanup destroy_files = [&] {
    (void)posix_spawn_file_actions_destroy(&files);
  };
  // Opening the slave PTY without O_NOCTTY in a new session (POSIX_SPAWN_SETSID)
  // establishes it as the child's controlling terminal inside the kernel.
  error = posix_spawn_file_actions_addopen(&files, STDIN_FILENO, slave_path,
                                           O_RDWR, 0);
  if (error == 0) {
    error =
        posix_spawn_file_actions_adddup2(&files, STDIN_FILENO, STDOUT_FILENO);
  }
  if (error == 0) {
    error =
        posix_spawn_file_actions_adddup2(&files, STDIN_FILENO, STDERR_FILENO);
  }
  if (error != 0) {
    return ErrnoStatus(error, "cannot attach child terminal descriptors");
  }
  if (plan.cwd_descriptor() >= 0 || plan.cwd() != nullptr) {
    error = plan.cwd_descriptor() >= 0
                ? posix_spawn_file_actions_addfchdir_np(&files,
                                                        plan.cwd_descriptor())
                : posix_spawn_file_actions_addchdir_np(&files, plan.cwd());
    if (error != 0) {
      return ErrnoStatus(error, "cannot prepare the terminal directory");
    }
  }
  posix_spawnattr_t attributes;
  error = posix_spawnattr_init(&attributes);
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare terminal attributes");
  }
  const absl::Cleanup destroy_attributes = [&] {
    (void)posix_spawnattr_destroy(&attributes);
  };
  error = posix_spawnattr_setflags(
      &attributes, POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT |
                       POSIX_SPAWN_START_SUSPENDED);
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare the terminal session");
  }

  std::vector<std::string> candidates;
  if (std::strchr(plan.program(), '/') != nullptr) {
    candidates.emplace_back(plan.program());
  } else {
    std::string_view path = _PATH_DEFPATH;
    for (auto* entry = plan.envp(); *entry != nullptr; ++entry) {
      const std::string_view value(*entry);
      if (absl::StartsWith(value, "PATH=")) {
        path = value.substr(5);
        break;
      }
    }
    for (;;) {
      const auto separator = path.find(':');
      const auto directory = path.substr(0, separator);
      candidates.push_back(absl::StrCat(directory.empty() ? "." : directory,
                                        "/", plan.program()));
      if (separator == std::string_view::npos) {
        break;
      }
      path.remove_prefix(separator + 1);
    }
  }
  bool denied = false;
  for (auto& candidate : candidates) {
    pid_t pid = -1;
    error = posix_spawn(&pid, candidate.c_str(), &files, &attributes,
                        plan.argv(), plan.envp());
    if (error == ENOEXEC) {
      std::string shell = "/bin/sh";
      std::vector<char*> arguments{shell.data(), candidate.data()};
      for (auto* argument = plan.argv() + 1; *argument != nullptr; ++argument) {
        arguments.push_back(*argument);
      }
      arguments.push_back(nullptr);
      error = posix_spawn(&pid, shell.c_str(), &files, &attributes,
                          arguments.data(), plan.envp());
    }
    if (error == 0) {
      return pid;
    }
    denied |= error == EACCES;
    if (error != ENOENT && error != ENOTDIR && error != EACCES) {
      return ErrnoStatus(error, "cannot start the terminal process");
    }
  }
  return ErrnoStatus(denied ? EACCES : ENOENT,
                     "cannot find the terminal program");
}
}  // namespace a11::process::internal
