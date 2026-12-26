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
 * @brief Owned native pseudoterminal (POSIX PTY / Windows ConPTY) sessions.
 */
#ifndef A11_PROCESS_TERMINAL_H_
#define A11_PROCESS_TERMINAL_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/concurrency/future.h"
#include "a11/factory.h"
#include "a11/process/process.h"

namespace a11::process {

/// Terminal dimensions in character cells. Both dimensions must be positive.
struct TerminalSize {
  std::uint16_t columns = 80;
  std::uint16_t rows = 24;
};

/// Immutable launch configuration for an owned pseudoterminal child process.
struct TerminalOptions {
  std::string program;
  std::vector<std::string> arguments;
  std::string cwd;
  std::vector<std::pair<std::string, std::string>> environment;
  bool clear_environment = false;
  TerminalSize size{};
  /// Optional acquired working-directory capability (POSIX only).
  std::shared_ptr<const WorkingDirectory> working_directory = {};
};

/// One owned pseudoterminal session backed by a POSIX PTY on macOS/Linux and
/// ConPTY (CreatePseudoConsole) on Windows.
///
/// Read() and Write() are independently bounded to 64 KiB per operation and
/// reject overlapping calls on the same direction instead of queueing
/// unboundedly. Empty bytes from Read() mean EOF. Resize() updates the OS
/// pseudoterminal dimensions and delivers SIGWINCH on POSIX or ConPTY resize
/// notifications on Windows. Wait() is idempotent and reaps the child and its
/// owned process tree once. Destruction closes terminal I/O, terminates any
/// remaining owned processes, and asynchronously reaps them without blocking
/// the caller.
class Terminal final : public a11::Factory<Terminal> {
  friend class a11::Factory<Terminal>;

 public:
  /// Stops terminal acquisition and drains owned child exits before runtime
  /// teardown. Safe to call repeatedly.
  static void ShutdownRuntime();
  ~Terminal();
  Terminal(const Terminal&) = delete;
  Terminal& operator=(const Terminal&) = delete;

  [[nodiscard]] std::int64_t pid() const;
  Future<std::string> Read();
  Task Write(std::string bytes);
  absl::Status Resize(TerminalSize size);
  Future<Exit> Wait();
  /// Signal the owned process group / job; an already reaped child is a no-op.
  absl::Status Signal(int signal);

 private:
  struct State;

  struct PendingLaunch {
    TerminalOptions options;
    ChildSetup setup;
  };

  explicit Terminal(TerminalOptions options, ChildSetup setup = {});
  absl::Status Initialize();
  std::optional<PendingLaunch> pending_launch_;
  std::shared_ptr<State> state_;
};

}  // namespace a11::process
#endif  // A11_PROCESS_TERMINAL_H_
