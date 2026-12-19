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

#ifndef A11_PROCESS_INTERNAL_LAUNCH_H_
#define A11_PROCESS_INTERNAL_LAUNCH_H_

#include <cerrno>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>

#include "a11/process/internal/working_directory.h"
#include "a11/process/process.h"

extern char* absl_nullable* absl_nullable environ;

namespace a11::process::internal {

inline absl::Status ErrnoStatus(int code, std::string_view what) {
  const auto message = absl::StrCat(what, ": ", std::strerror(code));
  switch (code) {
    case ENOENT:
      return absl::NotFoundError(message);
    case EACCES:
    case EPERM:
      return absl::PermissionDeniedError(message);
    case EAGAIN:
    case EMFILE:
    case ENFILE:
    case ENOMEM:
      return absl::ResourceExhaustedError(message);
    default:
      return absl::UnavailableError(message);
  }
}

class ChildPlan {
 public:
  ChildPlan(std::string_view program, const std::vector<std::string>& arguments,
            const Options& settings) {
    argument_storage_.reserve(arguments.size() + 1);
    argument_storage_.emplace_back(program);
    for (const std::string& argument : arguments) {
      argument_storage_.push_back(argument);
    }
    argv_.reserve(argument_storage_.size() + 1);
    for (std::string& argument : argument_storage_) {
      argv_.push_back(argument.data());
    }
    argv_.push_back(nullptr);

    for (const auto& [name, value] : settings.environment) {
      environment_storage_.push_back(absl::StrCat(name, "=", value));
    }
    if (!settings.clear_environment) {
      for (char** entry = environ; entry != nullptr && *entry != nullptr;
           ++entry) {
        const std::string_view existing(*entry);
        const std::size_t equals = existing.find('=');
        const std::string_view name = equals == std::string_view::npos
                                          ? existing
                                          : existing.substr(0, equals);
        bool overridden = false;
        for (const auto& [set_name, unused] : settings.environment) {
          overridden = overridden || set_name == name;
        }
        if (!overridden) {
          environment_storage_.emplace_back(existing);
        }
      }
    }
    envp_.reserve(environment_storage_.size() + 1);
    for (std::string& entry : environment_storage_) {
      envp_.push_back(entry.data());
    }
    envp_.push_back(nullptr);
    cwd_ = settings.cwd;
    working_directory_ = settings.working_directory;
  }

  [[nodiscard]] char* absl_nullable const* absl_nonnull argv() const {
    return argv_.data();
  }

  [[nodiscard]] char* absl_nullable* absl_nonnull envp() const {
    return const_cast<char**>(envp_.data());
  }

  [[nodiscard]] const char* absl_nullable cwd() const {
    return cwd_.empty() ? nullptr : cwd_.c_str();
  }

  [[nodiscard]] int cwd_descriptor() const {
    return working_directory_ ? working_directory_->descriptor_ : -1;
  }

  [[nodiscard]] const char* absl_nonnull program() const {
    return argument_storage_.front().c_str();
  }

 private:
  std::vector<std::string> argument_storage_;
  std::vector<char*> argv_;
  std::vector<std::string> environment_storage_;
  std::vector<char*> envp_;
  std::string cwd_;
  std::shared_ptr<const WorkingDirectory> working_directory_;
};

struct Launch {
  Launch() = default;
  ~Launch();
  Launch(const Launch&) = delete;
  Launch& operator=(const Launch&) = delete;
  Launch(Launch&& other) noexcept;
  Launch& operator=(Launch&&) = delete;
  int pid = -1;
  int input = -1;
  int output = -1;
  int errors = -1;
  int report = -1;
};

absl::Status OpenPipe(int* absl_nonnull descriptors);
std::int64_t MaxRssBytes(std::int64_t native_value);

/// Transfers all descriptors to the caller on success. Failures close all ends.
absl::StatusOr<Launch> LaunchChild(const Options& options, ChildSetup setup);

/// Implemented by exactly one host launch adapter. report is a CLOEXEC pipe;
/// the fork host writes errno before _exit on a pre-exec failure.
absl::StatusOr<int> Spawn(const ChildPlan& plan, ChildSetup setup, int stdin_fd,
                          int stdout_fd, int stderr_fd, int report);

/// Spawns a child attached to a newly created controlling pseudoterminal.
/// slave_path is the device path returned by ptsname_r on the primary PTY fd.
absl::StatusOr<int> SpawnTerminal(const ChildPlan& plan, ChildSetup setup,
                                  const char* absl_nonnull slave_path,
                                  int report);
}  // namespace a11::process::internal
#endif  // A11_PROCESS_INTERNAL_LAUNCH_H_
