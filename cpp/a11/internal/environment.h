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

#ifndef A11_INTERNAL_ENVIRONMENT_H_
#define A11_INTERNAL_ENVIRONMENT_H_

#include <optional>
#include <string>

#include <absl/base/nullability.h>

namespace a11::internal {
// Values are UTF-8, including values read from the Windows wide environment.
std::optional<std::string> EnvironmentValue(const char* absl_nonnull name);
}  // namespace a11::internal
#endif  // A11_INTERNAL_ENVIRONMENT_H_
