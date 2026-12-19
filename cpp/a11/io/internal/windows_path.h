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
#include <cstdint>
#include <string>
#include <string_view>

#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <windows.h>

#include "a11/utf8.h"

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

// Opaque native path bytes use UTF-8 with WTF-8 for unpaired UTF-16 units.
// Well-formed Unicode paths keep exactly their ordinary UTF-8 spelling.
inline std::string WindowsPathBytes(std::wstring_view path) {
  std::string bytes;
  bytes.reserve(path.size());
  for (size_t at = 0; at < path.size(); ++at) {
    std::uint32_t point = static_cast<std::uint16_t>(path[at]);
    if (point >= 0xd800 && point <= 0xdbff && at + 1 < path.size()) {
      const auto next = static_cast<std::uint16_t>(path[at + 1]);
      if (next >= 0xdc00 && next <= 0xdfff) {
        point = 0x10000 + ((point - 0xd800) << 10U) + (next - 0xdc00);
        ++at;
      }
    }
    if (point < 0x80) {
      bytes.push_back(static_cast<char>(point));
    } else if (point < 0x800) {
      bytes.push_back(static_cast<char>(0xc0U | (point >> 6U)));
      bytes.push_back(static_cast<char>(0x80U | (point & 0x3fU)));
    } else if (point < 0x10000) {
      bytes.push_back(static_cast<char>(0xe0U | (point >> 12U)));
      bytes.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3fU)));
      bytes.push_back(static_cast<char>(0x80U | (point & 0x3fU)));
    } else {
      bytes.push_back(static_cast<char>(0xf0U | (point >> 18U)));
      bytes.push_back(static_cast<char>(0x80U | ((point >> 12U) & 0x3fU)));
      bytes.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3fU)));
      bytes.push_back(static_cast<char>(0x80U | (point & 0x3fU)));
    }
  }
  return bytes;
}

inline absl::StatusOr<std::wstring> WindowsPathFromBytes(
    std::string_view path) {
  if (path.empty() || path.find('\0') != std::string_view::npos ||
      path.size() > static_cast<size_t>(INT_MAX)) {
    return absl::InvalidArgumentError("Invalid native path bytes");
  }
  std::wstring wide;
  size_t begin = 0;
  for (size_t at = 0; at + 2 < path.size(); ++at) {
    const auto second = static_cast<unsigned char>(path[at + 1]);
    if (static_cast<unsigned char>(path[at]) != 0xed || second < 0xa0 ||
        second > 0xbf || !utf8::IsContinuation(path[at + 2])) {
      continue;
    }
    if (at != begin) {
      ABSL_ASSIGN_OR_RETURN(auto prefix,
                            ToWindowsPath(path.substr(begin, at - begin)));
      wide.append(prefix);
    }
    const auto third = static_cast<unsigned char>(path[at + 2]);
    wide.push_back(static_cast<wchar_t>(0xd000U | ((second & 0x3fU) << 6U) |
                                        (third & 0x3fU)));
    at += 2;
    begin = at + 1;
  }
  if (begin == 0) {
    return ToWindowsPath(path);
  }
  if (begin < path.size()) {
    ABSL_ASSIGN_OR_RETURN(auto suffix, ToWindowsPath(path.substr(begin)));
    wide.append(suffix);
  }
  return wide;
}
}  // namespace a11::io::internal
#endif
#endif  // A11_IO_INTERNAL_WINDOWS_PATH_H_
