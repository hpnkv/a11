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

#include "a11/process/process.h"

#include <utility>

#include <absl/status/status.h>

namespace a11::process {
namespace {

absl::Status MobileProcessUnsupported() {
  return absl::UnimplementedError(
      "Local child process execution is not supported on mobile platforms");
}

}  // namespace

struct Process::State {};

void Process::ShutdownRuntime() {}

Process::Process(Options options, ChildSetup setup)
    : pending_launch_(PendingLaunch{std::move(options), std::move(setup)}) {}

Process::~Process() = default;

absl::Status Process::Initialize() {
  pending_launch_.reset();
  return MobileProcessUnsupported();
}

std::int64_t Process::pid() const {
  return -1;
}

Future<std::string> Process::ReadStdout() {
  return FailedFuture<std::string>(MobileProcessUnsupported());
}

Future<std::string> Process::ReadStderr() {
  return FailedFuture<std::string>(MobileProcessUnsupported());
}

Task Process::WriteStdin(std::string) {
  return FailedTask(MobileProcessUnsupported());
}

Task Process::CloseStdin() {
  return FailedTask(MobileProcessUnsupported());
}

Future<Exit> Process::Wait() {
  return FailedFuture<Exit>(MobileProcessUnsupported());
}

absl::Status Process::Signal(int) {
  return MobileProcessUnsupported();
}

}  // namespace a11::process
