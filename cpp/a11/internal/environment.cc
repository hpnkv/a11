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

#include "a11/internal/environment.h"

#if defined(_WIN32)
#include "a11/io/internal/windows_path.h"
#endif

namespace a11::internal {
std::optional<std::string> EnvironmentValue(const char* absl_nonnull name) {
#if defined(_WIN32)
  const auto key = io::internal::ToWindowsPath(name);
  if (!key.ok()) {
    return std::nullopt;
  }
  for (;;) {
    SetLastError(ERROR_SUCCESS);
    const DWORD count = GetEnvironmentVariableW(key->c_str(), nullptr, 0);
    if (count == 0) {
      return GetLastError() == ERROR_ENVVAR_NOT_FOUND
                 ? std::nullopt
                 : std::optional<std::string>("");
    }
    std::wstring value(count, L'\0');
    const DWORD written =
        GetEnvironmentVariableW(key->c_str(), value.data(), count);
    if (written >= count) {
      continue;  // A concurrent environment mutation grew this value.
    }
    value.resize(written);
    auto utf8 = io::internal::FromWindowsPath(value);
    return utf8.ok() ? std::optional<std::string>(std::move(*utf8))
                     : std::nullopt;
  }
#else
  const char* value = std::getenv(name);
  return value == nullptr ? std::nullopt : std::optional<std::string>(value);
#endif
}
}  // namespace a11::internal
