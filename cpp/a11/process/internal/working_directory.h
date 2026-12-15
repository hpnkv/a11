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

#ifndef A11_PROCESS_INTERNAL_WORKING_DIRECTORY_H_
#define A11_PROCESS_INTERNAL_WORKING_DIRECTORY_H_

#include <cerrno>
#include <memory>

#include <absl/status/statusor.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "a11/process/process.h"

namespace a11::process {
namespace internal {
class ChildPlan;
absl::StatusOr<std::shared_ptr<const WorkingDirectory>> AdoptWorkingDirectory(
    int descriptor);
}  // namespace internal

// The public process header deliberately exposes only the incomplete owning
// capability. Native resource adapters use this internal adoption boundary.
class WorkingDirectory {
 public:
  ~WorkingDirectory() { (void)::close(descriptor_); }

  WorkingDirectory(const WorkingDirectory&) = delete;
  WorkingDirectory& operator=(const WorkingDirectory&) = delete;

 private:
  explicit WorkingDirectory(int descriptor) : descriptor_(descriptor) {}

  const int descriptor_;
  friend class internal::ChildPlan;
  friend absl::StatusOr<std::shared_ptr<const WorkingDirectory>>
  internal::AdoptWorkingDirectory(int descriptor);
};

namespace internal {
// Takes ownership on entry, including failure. The caller obtained this
// descriptor from its resource grant, never a tool-supplied path.
inline absl::StatusOr<std::shared_ptr<const WorkingDirectory>>
AdoptWorkingDirectory(int descriptor) {
  if (descriptor < 0) {
    return absl::InvalidArgumentError("Invalid working-directory descriptor");
  }
  struct stat info{};
  if (::fstat(descriptor, &info) != 0) {
    const int reason = errno;
    (void)::close(descriptor);
    return absl::ErrnoToStatus(reason, "Inspect working-directory capability");
  }
  if (!S_ISDIR(info.st_mode)) {
    (void)::close(descriptor);
    return absl::FailedPreconditionError(
        "Working-directory capability must be a directory");
  }
  const int flags = ::fcntl(descriptor, F_GETFD);
  if (flags < 0 || ::fcntl(descriptor, F_SETFD, flags | FD_CLOEXEC) < 0) {
    const int reason = errno;
    (void)::close(descriptor);
    return absl::ErrnoToStatus(
        reason, "Protect working-directory capability across exec");
  }
  return std::shared_ptr<const WorkingDirectory>(
      new WorkingDirectory(descriptor));
}
}  // namespace internal
}  // namespace a11::process
#endif  // A11_PROCESS_INTERNAL_WORKING_DIRECTORY_H_
