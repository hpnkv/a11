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

#ifndef A11_SDK_FLOW_ACTIONS_PATHS_H_
#define A11_SDK_FLOW_ACTIONS_PATHS_H_

#include <filesystem>
#include <string>
#include <string_view>

#include <absl/status/statusor.h>

#include "a11/io/internal/native_path.h"

namespace a11::sdk::flow::internal {
inline std::string DisplayPathBytes(std::string_view bytes) {
  return io::internal::DisplayNativePathBytes(bytes);
}

inline std::string PathUtf8(const std::filesystem::path& path) {
  return io::internal::NativePathBytes(path);
}

inline std::string DisplayPath(const std::filesystem::path& path) {
  return DisplayPathBytes(PathUtf8(path));
}

inline absl::StatusOr<std::filesystem::path> PathFromUtf8(
    std::string_view path) {
  return io::internal::NativePathFromBytes(path);
}
}  // namespace a11::sdk::flow::internal
#endif  // A11_SDK_FLOW_ACTIONS_PATHS_H_
