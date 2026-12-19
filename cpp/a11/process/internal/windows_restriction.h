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

#ifndef A11_PROCESS_INTERNAL_WINDOWS_RESTRICTION_H_
#define A11_PROCESS_INTERNAL_WINDOWS_RESTRICTION_H_

#include <memory>
#include <utility>

#include <absl/base/nullability.h>
#include <windows.h>

namespace a11::process {
// A prepared PSEC capability. The external ABI owner closes its enforcement
// state after the complete A11-owned process tree has exited.
class LaunchRestriction {
 public:
  LaunchRestriction(HANDLE environment, std::shared_ptr<void> owner)
      : environment_(environment), owner_(std::move(owner)) {}

  HANDLE environment() const { return environment_; }

 private:
  HANDLE environment_;
  std::shared_ptr<void> owner_;
};
}  // namespace a11::process

#endif  // A11_PROCESS_INTERNAL_WINDOWS_RESTRICTION_H_
