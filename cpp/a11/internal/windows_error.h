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

#ifndef A11_INTERNAL_WINDOWS_ERROR_H_
#define A11_INTERNAL_WINDOWS_ERROR_H_

#include <string>
#include <string_view>

#include <absl/status/status.h>
#include <absl/strings/str_cat.h>
#include <windows.h>

namespace a11::internal {
// Native I/O reports failures through Status without displaying system dialogs.
// The scope contains no cooperative suspension.
class ScopedWindowsErrorMode {
 public:
  ScopedWindowsErrorMode()
      : valid_(SetThreadErrorMode(GetThreadErrorMode() |
                                      SEM_FAILCRITICALERRORS |
                                      SEM_NOOPENFILEERRORBOX,
                                  &previous_) != FALSE) {}

  ~ScopedWindowsErrorMode() {
    if (valid_) {
      SetThreadErrorMode(previous_, nullptr);
    }
  }

  ScopedWindowsErrorMode(const ScopedWindowsErrorMode&) = delete;
  ScopedWindowsErrorMode& operator=(const ScopedWindowsErrorMode&) = delete;

  bool valid() const { return valid_; }

 private:
  DWORD previous_ = 0;
  bool valid_;
};

// Private host boundary; public APIs carry canonical statuses and UTF-8.
inline absl::Status WindowsError(std::string_view operation,
                                 DWORD error = GetLastError()) {
  absl::StatusCode code = absl::StatusCode::kUnavailable;
  switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
      code = absl::StatusCode::kNotFound;
      break;
    case ERROR_ACCESS_DENIED:
    case ERROR_PRIVILEGE_NOT_HELD:
      code = absl::StatusCode::kPermissionDenied;
      break;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
      code = absl::StatusCode::kAlreadyExists;
      break;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_EXE_FORMAT:
      code = absl::StatusCode::kInvalidArgument;
      break;
    case ERROR_INVALID_HANDLE:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_DIR_NOT_EMPTY:
    case ERROR_DIRECTORY:
      code = absl::StatusCode::kFailedPrecondition;
      break;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_TOO_MANY_OPEN_FILES:
    case ERROR_DISK_FULL:
    case ERROR_NOT_ENOUGH_QUOTA:
      code = absl::StatusCode::kResourceExhausted;
      break;
    case ERROR_OPERATION_ABORTED:
      code = absl::StatusCode::kCancelled;
      break;
  }
  wchar_t message[2048]{};
  const DWORD count = FormatMessageW(
      FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
      error, 0, message, static_cast<DWORD>(std::size(message)), nullptr);
  std::string text;
  if (count != 0) {
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, message, static_cast<int>(count),
                            nullptr, 0, nullptr, nullptr);
    text.resize(static_cast<size_t>(bytes));
    WideCharToMultiByte(CP_UTF8, 0, message, static_cast<int>(count),
                        text.data(), bytes, nullptr, nullptr);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) {
      text.pop_back();
    }
  }
  return absl::Status(code,
                      absl::StrCat(operation, ": ", text, " (", error, ")"));
}
}  // namespace a11::internal
#endif  // A11_INTERNAL_WINDOWS_ERROR_H_
