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

#include <algorithm>
#include <climits>
#include <string>
#include <string_view>
#include <utility>

#include <absl/status/status_macros.h>
#include <windows.h>
#include <winternl.h>

#include "a11/flow/file_modules.h"

namespace a11::flow::internal {
namespace {
class Handle {
 public:
  explicit Handle(HANDLE value) : value_(value) {}

  ~Handle() { CloseHandle(value_); }

  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;

  HANDLE get() const { return value_; }

 private:
  HANDLE value_;
};

absl::StatusOr<HANDLE> OpenNoReparse(HANDLE root, std::wstring_view name,
                                     bool directory) {
  if (name.empty() || name.size() > USHRT_MAX / sizeof(wchar_t) ||
      name.find(L'\0') != std::wstring_view::npos) {
    return absl::InvalidArgumentError("Invalid imported source path.");
  }
  UNICODE_STRING text{};
  text.Buffer = const_cast<wchar_t*>(name.data());
  text.Length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
  text.MaximumLength = text.Length;
  OBJECT_ATTRIBUTES attributes{};
  attributes.Length = sizeof(attributes);
  attributes.RootDirectory = root;
  attributes.ObjectName = &text;
  // Kernel resolution rejects intermediate reparses as well as final links.
  attributes.Attributes = OBJ_CASE_INSENSITIVE | 0x1000;  // OBJ_DONT_REPARSE
  IO_STATUS_BLOCK completion{};
  HANDLE opened = nullptr;
  const ULONG flags =
      FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT |
      (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE);
  const NTSTATUS status =
      NtCreateFile(&opened, FILE_GENERIC_READ | SYNCHRONIZE, &attributes,
                   &completion, nullptr, FILE_ATTRIBUTE_NORMAL,
                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                   FILE_OPEN, flags, nullptr, 0);
  if (status < 0) {
    return absl::PermissionDeniedError(
        "Cannot open imported source without traversing reparse points.");
  }
  FILE_ATTRIBUTE_TAG_INFO info{};
  if (!GetFileInformationByHandleEx(opened, FileAttributeTagInfo, &info,
                                    sizeof(info)) ||
      (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    CloseHandle(opened);
    return absl::PermissionDeniedError(
        "Imported source reparse points are disallowed.");
  }
  return opened;
}
}  // namespace

absl::StatusOr<std::string> ReadWindowsModuleSource(
    const std::filesystem::path& approved,
    const std::filesystem::path& relative, size_t max_bytes) {
  std::wstring root_path = approved.native();
  std::replace(root_path.begin(), root_path.end(), L'/', L'\\');
  if (root_path.starts_with(L"\\\\?\\")) {
    root_path.erase(0, 4);
  }
  if (root_path.size() >= 3 && root_path[1] == L':' && root_path[2] == L'\\') {
    root_path.insert(0, L"\\??\\");
  } else if (root_path.starts_with(L"\\\\")) {
    root_path = L"\\??\\UNC\\" + root_path.substr(2);
  } else {
    return absl::InvalidArgumentError("Approved source root must be absolute.");
  }
  ABSL_ASSIGN_OR_RETURN(HANDLE root_handle,
                        OpenNoReparse(nullptr, root_path, true));
  const Handle root(root_handle);
  std::wstring leaf = relative.native();
  std::replace(leaf.begin(), leaf.end(), L'/', L'\\');
  ABSL_ASSIGN_OR_RETURN(HANDLE file_handle,
                        OpenNoReparse(root.get(), leaf, false));
  const Handle file(file_handle);
  FILE_STANDARD_INFO metadata{};
  if (GetFileType(file.get()) != FILE_TYPE_DISK ||
      !GetFileInformationByHandleEx(file.get(), FileStandardInfo, &metadata,
                                    sizeof(metadata)) ||
      metadata.Directory) {
    return absl::InvalidArgumentError(
        "An imported source must be a regular file.");
  }
  if (metadata.EndOfFile.QuadPart < 0 ||
      static_cast<std::uint64_t>(metadata.EndOfFile.QuadPart) > max_bytes) {
    return absl::ResourceExhaustedError(
        "Imported source exceeds the byte limit.");
  }
  std::string source;
  char buffer[4096];
  while (true) {
    DWORD count = 0;
    if (!ReadFile(file.get(), buffer, sizeof(buffer), &count, nullptr)) {
      return absl::DataLossError("Cannot read imported source.");
    }
    if (count == 0) {
      return source;
    }
    if (count > max_bytes - source.size()) {
      return absl::ResourceExhaustedError(
          "Imported source exceeds the byte limit.");
    }
    source.append(buffer, count);
  }
}
}  // namespace a11::flow::internal
