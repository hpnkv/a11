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

/**
 * @file
 * @brief Owned native subprocesses with cooperative, bounded binary pipes.
 */
#ifndef A11_PROCESS_PROCESS_H_
#define A11_PROCESS_PROCESS_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/concurrency/future.h"
#include "a11/factory.h"

namespace a11::process {
class WorkingDirectory;
class LaunchRestriction;

/// Immutable native launch data. Callers authorize executable/cwd/environment
/// before acquisition. Arguments are passed separately, never parsed by a
/// shell.
struct Options {
  std::string program;
  std::vector<std::string> arguments;
  std::string cwd;
  std::vector<std::pair<std::string, std::string>> environment;
  /// Clear inherited variables. Confined Windows launches supply empty
  /// SystemRoot and LOCALAPPDATA entries when those OS-required names are
  /// absent. Windows may redirect LOCALAPPDATA into the process container.
  bool clear_environment = false;
  /// Direct stderr into the same native byte stream as stdout at creation.
  bool merge_stderr = false;
  // An already acquired directory, retained through spawn. No path lookup is
  // performed for this capability. Cannot be combined with lexical cwd.
  std::shared_ptr<const WorkingDirectory> working_directory = {};
};

/// An optional prepared native sandbox hook. Only the fork-based POSIX adapter
/// invokes it, after chdir and before exec. It must allocate nothing, call only
/// async-signal-safe operations, and return errno on failure. Its context must
/// survive Start(). macOS callers wrap the executable with their sandbox tool;
/// a nonempty hook there is rejected, never silently ignored.
struct ChildSetup {
  const void* absl_nullable context = nullptr;
  int (*absl_nullable apply)(const void* absl_nullable) = nullptr;
  /// Prepared native enforcement state, attached atomically at process creation.
  std::shared_ptr<const LaunchRestriction> restriction = {};
};

struct Exit {
  int code = 0;
  int signal = 0;
  std::int64_t user_ms = 0;
  std::int64_t system_ms = 0;
  std::int64_t max_rss_bytes = 0;
};

/// One execution lifetime. Start may suspend an A11 fiber while the exec report
/// arrives, without blocking its OS worker. Native calls are confined to this
/// subsystem; consumers need neither a descriptor nor platform headers.
///
/// A stream admits one outstanding operation. Reads return at most 64 KiB and
/// empty means EOF, independently of child exit. Writes accept at most 64 KiB
/// and complete when libuv releases that buffer, with pipe backpressure. There
/// is no replay history or output truncation. Consumers drain stdout and stderr
/// independently. Overlapping operations fail instead of growing a queue.
///
/// Wait is idempotent and reaps exactly once. Remaining members of this owned
/// process group are killed before reaping, while the PID cannot be reused.
/// Destruction closes pipes, kills and asynchronously reaps an unfinished
/// child; it never waits on the UI thread. Await Wait() for an observed cleanup
/// result. Cancelling an I/O waiter does not cancel the process; close/destroy
/// its owner.
class Process final : public a11::Factory<Process> {
  friend class a11::Factory<Process>;

 public:
  /// Stops process acquisition and drains owned child exits. Call after Create
  /// calls finish, before unloading a host runtime. Repeated calls are safe.
  static void ShutdownRuntime();
  ~Process();
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;

  [[nodiscard]] std::int64_t pid() const;
  Future<std::string> ReadStdout();
  Future<std::string> ReadStderr();
  Task WriteStdin(std::string bytes);
  Task CloseStdin();
  Future<Exit> Wait();
  /// Signal the still-owned process group; an already reaped child is a no-op.
  absl::Status Signal(int signal);

 private:
  struct State;

  struct PendingLaunch {
    Options options;
    ChildSetup setup;
  };

  explicit Process(Options options, ChildSetup setup = {});
  absl::Status Initialize();
  std::optional<PendingLaunch> pending_launch_;
  std::shared_ptr<State> state_;
};

}  // namespace a11::process
#endif  // A11_PROCESS_PROCESS_H_
