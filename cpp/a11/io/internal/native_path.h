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

#ifndef A11_IO_INTERNAL_NATIVE_PATH_H_
#define A11_IO_INTERNAL_NATIVE_PATH_H_

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>

#include "a11/utf8.h"
#if defined(_WIN32)
#include "a11/io/internal/windows_path.h"
#endif

namespace a11::io::internal {
// Ordinary Unicode uses UTF-8; opaque native names retain their byte spelling
// (WTF-8 for Windows UTF-16 names containing unpaired surrogates).
inline std::string NativePathBytes(const std::filesystem::path& path) {
#if defined(_WIN32)
  return WindowsPathBytes(path.native());
#else
  return path.native();
#endif
}

inline absl::StatusOr<std::filesystem::path> NativePathFromBytes(
    std::string_view path) {
#if defined(_WIN32)
  auto wide = WindowsPathFromBytes(path);
  if (!wide.ok()) {
    return wide.status();
  }
  return std::filesystem::path(std::move(*wide));
#else
  if (absl::StrContains(path, '\0')) {
    return absl::InvalidArgumentError("Paths must not contain NUL");
  }
  return std::filesystem::path(std::string(path));
#endif
}

// Status messages are Unicode even when the operation names an opaque path.
inline std::string DisplayNativePathBytes(std::string_view path) {
  return utf8::IsValid(path) ? std::string(path) : absl::CHexEscape(path);
}
}  // namespace a11::io::internal
#endif  // A11_IO_INTERNAL_NATIVE_PATH_H_
