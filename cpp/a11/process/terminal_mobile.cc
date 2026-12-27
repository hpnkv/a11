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

#include "a11/process/terminal.h"

#include <utility>

#include <absl/status/status.h>

namespace a11::process {
namespace {

absl::Status MobileTerminalUnsupported() {
  return absl::UnimplementedError(
      "Local pseudoterminal execution is not supported on mobile platforms");
}

}  // namespace

struct Terminal::State {};

void Terminal::ShutdownRuntime() {}

Terminal::Terminal(TerminalOptions options, ChildSetup setup)
    : pending_launch_(PendingLaunch{std::move(options), std::move(setup)}) {}

Terminal::~Terminal() = default;

absl::Status Terminal::Initialize() {
  pending_launch_.reset();
  return MobileTerminalUnsupported();
}

std::int64_t Terminal::pid() const {
  return -1;
}

Future<std::string> Terminal::Read() {
  return FailedFuture<std::string>(MobileTerminalUnsupported());
}

Task Terminal::Write(std::string) {
  return FailedTask(MobileTerminalUnsupported());
}

absl::Status Terminal::Resize(TerminalSize) {
  return MobileTerminalUnsupported();
}

Future<Exit> Terminal::Wait() {
  return FailedFuture<Exit>(MobileTerminalUnsupported());
}

absl::Status Terminal::Signal(int) {
  return MobileTerminalUnsupported();
}

}  // namespace a11::process
