/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef A11_IO_INTERNAL_WINDOWS_PATH_H_
#define A11_IO_INTERNAL_WINDOWS_PATH_H_

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <climits>
#include <string>
#include <string_view>

#include <absl/status/statusor.h>
#include <windows.h>

namespace a11::io::internal {
inline absl::StatusOr<std::wstring> ToWindowsPath(std::string_view path) {
  if (path.empty() || path.find('\0') != std::string_view::npos ||
      path.size() > static_cast<size_t>(INT_MAX)) {
    return absl::InvalidArgumentError("Invalid UTF-8 native path");
  }
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                                    static_cast<int>(path.size()), nullptr, 0);
  if (n == 0) {
    return absl::InvalidArgumentError("Native path is not valid UTF-8");
  }
  std::wstring wide(static_cast<size_t>(n), L'\0');
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                          static_cast<int>(path.size()), wide.data(), n) != n) {
    return absl::InvalidArgumentError("Native path conversion failed");
  }
  return wide;
}

inline absl::StatusOr<std::string> FromWindowsPath(std::wstring_view path) {
  if (path.empty()) {
    return std::string{};
  }
  if (path.size() > static_cast<size_t>(INT_MAX)) {
    return absl::OutOfRangeError("Native path is too long");
  }
  const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(),
                                    static_cast<int>(path.size()), nullptr, 0,
                                    nullptr, nullptr);
  if (n == 0) {
    return absl::InvalidArgumentError("Native path is not valid UTF-16");
  }
  std::string utf8(static_cast<size_t>(n), '\0');
  if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(),
                          static_cast<int>(path.size()), utf8.data(), n,
                          nullptr, nullptr) != n) {
    return absl::InvalidArgumentError("Native path conversion failed");
  }
  return utf8;
}
}  // namespace a11::io::internal
#endif
#endif  // A11_IO_INTERNAL_WINDOWS_PATH_H_
