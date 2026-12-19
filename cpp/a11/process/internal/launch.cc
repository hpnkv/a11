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

#include "a11/process/internal/launch.h"

#include <csignal>
#include <utility>

#include <absl/status/status_macros.h>
#include <fcntl.h>
#include <unistd.h>

namespace a11::process::internal {
namespace {
class Pipe {
 public:
  Pipe() = default;
  Pipe(const Pipe&) = delete;
  Pipe& operator=(const Pipe&) = delete;

  ~Pipe() {
    CloseRead();
    CloseWrite();
  }

  absl::Status Open() {
    int fds[2] = {-1, -1};
    ABSL_RETURN_IF_ERROR(OpenPipe(fds));
    read_end_ = fds[0];
    write_end_ = fds[1];
    // dup2(source, destination) must actually duplicate: a source already at
    // 0/1/2 would retain CLOEXEC and disappear on exec. Daemons may start with
    // one or more standard descriptors closed.
    for (int* descriptor : {&read_end_, &write_end_}) {
      if (*descriptor < 3) {
        const int moved = ::fcntl(*descriptor, F_DUPFD_CLOEXEC, 3);
        if (moved < 0) {
          return ErrnoStatus(errno, "Move process pipe descriptor");
        }
        ::close(*descriptor);
        *descriptor = moved;
      } else if (::fcntl(*descriptor, F_SETFD, FD_CLOEXEC) < 0) {
        return ErrnoStatus(errno, "Make process pipe close on exec");
      }
    }
    return absl::OkStatus();
  }

  [[nodiscard]] int read_end() const { return read_end_; }

  [[nodiscard]] int write_end() const { return write_end_; }

  /// Transfers the write descriptor to its caller, which closes it after use.
  int ReleaseWrite() {
    const int fd = write_end_;
    write_end_ = -1;
    return fd;
  }

  int ReleaseRead() {
    const int fd = read_end_;
    read_end_ = -1;
    return fd;
  }

  void CloseRead() {
    if (read_end_ >= 0) {
      ::close(read_end_);
      read_end_ = -1;
    }
  }

  void CloseWrite() {
    if (write_end_ >= 0) {
      ::close(write_end_);
      write_end_ = -1;
    }
  }

 private:
  int read_end_ = -1;
  int write_end_ = -1;
};

}  // namespace

Launch::~Launch() {
  for (const int descriptor : {input, output, errors, report}) {
    if (descriptor >= 0) {
      ::close(descriptor);
    }
  }
}

Launch::Launch(Launch&& other) noexcept
    : pid(other.pid),
      input(std::exchange(other.input, -1)),
      output(std::exchange(other.output, -1)),
      errors(std::exchange(other.errors, -1)),
      report(std::exchange(other.report, -1)) {}

absl::StatusOr<Launch> LaunchChild(const Options& options, ChildSetup setup) {
  Pipe input;
  Pipe output;
  Pipe errors;
  Pipe report;
  for (Pipe* pipe : {&input, &output, &errors, &report}) {
    ABSL_RETURN_IF_ERROR(pipe->Open());
  }
  const ChildPlan plan(options.program, options.arguments, options);
  ABSL_ASSIGN_OR_RETURN(
      const int pid,
      Spawn(plan, setup, input.read_end(), output.write_end(),
            options.merge_stderr ? output.write_end() : errors.write_end(),
            report.write_end()));
  (void)::setpgid(pid, pid);
  Launch result;
  result.pid = pid;
  result.input = input.ReleaseWrite();
  result.output = output.ReleaseRead();
  result.errors = errors.ReleaseRead();
  result.report = report.ReleaseRead();
  return result;
}
}  // namespace a11::process::internal
