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

#include "a11/io/file.h"
#include "a11/io/internal/windows_path.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <cerrno>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/strings/str_cat.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>

namespace a11::io {
namespace {
absl::Status WinError(std::string_view operation,
                      DWORD error = GetLastError()) {
  absl::StatusCode code = absl::StatusCode::kUnknown;
  switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
      code = absl::StatusCode::kNotFound;
      break;
    case ERROR_ACCESS_DENIED:
      code = absl::StatusCode::kPermissionDenied;
      break;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
      code = absl::StatusCode::kFailedPrecondition;
      break;
    case ERROR_DISK_FULL:
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_TOO_MANY_OPEN_FILES:
      code = absl::StatusCode::kResourceExhausted;
      break;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
      code = absl::StatusCode::kAlreadyExists;
      break;
    case ERROR_OPERATION_ABORTED:
      code = absl::StatusCode::kCancelled;
      break;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_NAME:
      code = absl::StatusCode::kInvalidArgument;
      break;
    case ERROR_INVALID_HANDLE:
      code = absl::StatusCode::kFailedPrecondition;
      break;
    default:
      break;
  }
  return absl::Status(code, absl::StrCat(operation, ": Win32 error ", error));
}

HANDLE Handle(const File& file) {
  return file.descriptor() < 0
             ? INVALID_HANDLE_VALUE
             : reinterpret_cast<HANDLE>(_get_osfhandle(file.descriptor()));
}

struct EventHandle {
  HANDLE value = CreateEventW(nullptr, TRUE, FALSE, nullptr);

  ~EventHandle() {
    if (value != nullptr) {
      CloseHandle(value);
    }
  }
};

absl::StatusOr<size_t> Positioned(const File& file, Offset offset,
                                  char* absl_nonnull data, size_t length,
                                  bool write) {
  if (offset > static_cast<Offset>(INT64_MAX) ||
      length > static_cast<Offset>(INT64_MAX) - offset) {
    return absl::OutOfRangeError("File range exceeds native offsets");
  }
  // A per-thread event isolates simultaneous operations on one file handle.
  thread_local EventHandle completion;
  if (completion.value == nullptr) {
    return WinError("CreateEvent");
  }
  ResetEvent(completion.value);
  OVERLAPPED operation{};
  operation.Offset = static_cast<DWORD>(offset);
  operation.OffsetHigh = static_cast<DWORD>(offset >> 32U);
  operation.hEvent = reinterpret_cast<HANDLE>(
      reinterpret_cast<std::uintptr_t>(completion.value) | 1U);
  DWORD transferred = 0;
  const DWORD requested =
      static_cast<DWORD>(std::min<size_t>(length, MAXDWORD));
  if (write && !file.writable()) {
    return absl::PermissionDeniedError("File is read-only");
  }
  const BOOL ready =
      write ? WriteFile(Handle(file), data, requested, &transferred, &operation)
            : ReadFile(Handle(file), data, requested, &transferred, &operation);
  if (!ready) {
    const DWORD error = GetLastError();
    if (!write && error == ERROR_HANDLE_EOF) {
      return 0;
    }
    if (error != ERROR_IO_PENDING) {
      return WinError(write ? "WriteFile" : "ReadFile", error);
    }
    if (!GetOverlappedResult(Handle(file), &operation, &transferred, TRUE)) {
      if (!write && GetLastError() == ERROR_HANDLE_EOF) {
        return 0;
      }
      return WinError("GetOverlappedResult");
    }
  }
  return static_cast<size_t>(transferred);
}
}  // namespace

File& File::operator=(File&& other) noexcept {
  if (this != &other) {
    Close().IgnoreError();
    fd_ = std::exchange(other.fd_, -1);
    position_ = std::exchange(other.position_, 0);
    stream_ = other.stream_;
    writable_ = other.writable_;
  }
  return *this;
}

File::~File() {
  Close().IgnoreError();
}

absl::Status File::Close() {
  const int fd = std::exchange(fd_, -1);
  if (fd >= 0 && _close(fd) != 0) {
    return absl::ErrnoToStatus(errno, "close");
  }
  return absl::OkStatus();
}

absl::StatusOr<File> File::Open(std::string_view path, OpenMode mode,
                                [[maybe_unused]] unsigned permissions) {
  ABSL_ASSIGN_OR_RETURN(auto wide, internal::ToWindowsPath(path));
  const DWORD access =
      mode == OpenMode::kRead ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
  HANDLE handle = CreateFileW(
      wide.c_str(), access,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      mode == OpenMode::kCreateExclusive ? CREATE_NEW : OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED |
          FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return WinError("CreateFileW");
  }
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag,
                                    sizeof(tag))) {
    const auto status = WinError("FileAttributeTagInfo");
    CloseHandle(handle);
    return status;
  }
  if (GetFileType(handle) != FILE_TYPE_DISK ||
      (tag.FileAttributes &
       (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
    CloseHandle(handle);
    return absl::FailedPreconditionError(
        "Expected a regular file without a reparse point");
  }
  const int fd = _open_osfhandle(
      reinterpret_cast<intptr_t>(handle),
      _O_BINARY | (mode == OpenMode::kRead ? _O_RDONLY : _O_RDWR));
  if (fd < 0) {
    CloseHandle(handle);
    return absl::ErrnoToStatus(errno, "_open_osfhandle");
  }
  File file(fd);
  file.writable_ = mode != OpenMode::kRead;
  return file;
}

absl::StatusOr<FileInfo> File::Stat() const {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  BY_HANDLE_FILE_INFORMATION info{};
  FILE_BASIC_INFO basic{};
  if (!GetFileInformationByHandle(Handle(*this), &info) ||
      !GetFileInformationByHandleEx(Handle(*this), FileBasicInfo, &basic,
                                    sizeof(basic))) {
    return WinError("file information");
  }
  FileInfo result;
  result.size =
      (static_cast<Offset>(info.nFileSizeHigh) << 32U) | info.nFileSizeLow;
  result.device = info.dwVolumeSerialNumber;
  result.inode =
      (static_cast<Offset>(info.nFileIndexHigh) << 32U) | info.nFileIndexLow;
  result.modified_seconds = basic.LastWriteTime.QuadPart / 10000000;
  result.modified_nanoseconds = (basic.LastWriteTime.QuadPart % 10000000) * 100;
  result.changed_seconds = basic.ChangeTime.QuadPart / 10000000;
  result.changed_nanoseconds = (basic.ChangeTime.QuadPart % 10000000) * 100;
  return result;
}

absl::StatusOr<size_t> File::ReadAt(Offset offset,
                                    MutableBytes destination) const {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (destination.empty()) {
    return 0;
  }
  return Positioned(*this, offset, destination.data(), destination.size(),
                    false);
}

absl::StatusOr<size_t> File::WriteAt(Offset offset, Bytes bytes) const {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (bytes.empty()) {
    return 0;
  }
  // WriteFile does not mutate its input buffer.
  return Positioned(*this, offset, const_cast<char*>(bytes.data()),
                    bytes.size(), true);
}

absl::StatusOr<size_t> File::Read(MutableBytes destination) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (GetFileType(Handle(*this)) == FILE_TYPE_PIPE) {
    DWORD n = 0;
    if (!ReadFile(
            Handle(*this), destination.data(),
            static_cast<DWORD>(std::min<size_t>(destination.size(), MAXDWORD)),
            &n, nullptr)) {
      if (GetLastError() == ERROR_BROKEN_PIPE) {
        return 0;
      }
      return WinError("pipe ReadFile");
    }
    return static_cast<size_t>(n);
  }
  ABSL_ASSIGN_OR_RETURN(size_t n, ReadAt(position_, destination));
  position_ += n;
  return n;
}

absl::StatusOr<size_t> File::Write(Bytes bytes) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (!writable()) {
    return absl::PermissionDeniedError("File is read-only");
  }
  if (GetFileType(Handle(*this)) == FILE_TYPE_PIPE) {
    DWORD n = 0;
    if (!WriteFile(Handle(*this), bytes.data(),
                   static_cast<DWORD>(std::min<size_t>(bytes.size(), MAXDWORD)),
                   &n, nullptr)) {
      return WinError("pipe WriteFile");
    }
    return static_cast<size_t>(n);
  }
  ABSL_ASSIGN_OR_RETURN(size_t n, WriteAt(position_, bytes));
  position_ += n;
  return n;
}

absl::StatusOr<size_t> File::ReadV(std::span<const MutableBytes> destinations) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  size_t total = 0;
  for (auto bytes :
       destinations.first(std::min<size_t>(64, destinations.size()))) {
    auto n = Read(bytes);
    if (!n.ok()) {
      return total == 0 ? absl::StatusOr<size_t>(n.status()) : total;
    }
    total += *n;
    if (*n != bytes.size()) {
      break;
    }
  }
  return total;
}

absl::StatusOr<size_t> File::WriteV(std::span<const Bytes> sources) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (!writable()) {
    return absl::PermissionDeniedError("File is read-only");
  }
  size_t total = 0;
  for (auto bytes : sources.first(std::min<size_t>(64, sources.size()))) {
    auto n = Write(bytes);
    if (!n.ok()) {
      return total == 0 ? absl::StatusOr<size_t>(n.status()) : total;
    }
    total += *n;
    if (*n != bytes.size()) {
      break;
    }
  }
  return total;
}

absl::StatusOr<Buffer> MapImmutableFile(const File& file, Offset offset,
                                        size_t length) {
  ABSL_ASSIGN_OR_RETURN(auto info, file.Stat());
  if (offset > info.size || length > info.size - offset) {
    return absl::OutOfRangeError("Mapping exceeds file");
  }
  if (length == 0) {
    return Buffer{};
  }
  SYSTEM_INFO system{};
  GetSystemInfo(&system);
  const size_t delta =
      static_cast<size_t>(offset % system.dwAllocationGranularity);
  if (length > std::numeric_limits<size_t>::max() - delta) {
    return absl::OutOfRangeError("Mapping size overflow");
  }
  HANDLE section =
      CreateFileMappingW(Handle(file), nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (section == nullptr) {
    return WinError("CreateFileMappingW");
  }
  const Offset aligned = offset - delta;
  void* data =
      MapViewOfFile(section, FILE_MAP_READ, static_cast<DWORD>(aligned >> 32U),
                    static_cast<DWORD>(aligned), length + delta);
  const DWORD error = GetLastError();
  CloseHandle(section);
  if (data == nullptr) {
    return WinError("MapViewOfFile", error);
  }
  return absl::MakeCordFromExternal(
      absl::string_view(static_cast<char*>(data) + delta, length),
      [data](absl::string_view) { UnmapViewOfFile(data); });
}

TransferResult CopyFileRange(const File& source, Offset source_offset,
                             const File& destination, Offset destination_offset,
                             Offset length, const TransferOptions& options) {
  TransferResult result;
  auto from = source.Stat();
  auto to = destination.Stat();
  if (!from.ok()) {
    result.status = from.status();
    return result;
  }
  if (!to.ok()) {
    result.status = to.status();
    return result;
  }
  if ((from->device == to->device && from->inode == to->inode) ||
      options.buffer_bytes == 0 || options.buffer_bytes > 16 * 1024 * 1024 ||
      length > static_cast<Offset>(INT64_MAX) ||
      source_offset > static_cast<Offset>(INT64_MAX) - length ||
      destination_offset > static_cast<Offset>(INT64_MAX) - length) {
    result.status =
        absl::InvalidArgumentError("Invalid file copy range or buffer");
    return result;
  }
  length = std::min(length, options.max_bytes);
  std::vector<char> buffer(options.buffer_bytes);
  while (result.bytes_written < length) {
    result.status = options.control.Check();
    if (!result.status.ok()) {
      break;
    }
    const size_t request = static_cast<size_t>(
        std::min<Offset>(buffer.size(), length - result.bytes_written));
    auto n = source.ReadAt(source_offset + result.bytes_written,
                           MutableBytes(buffer.data(), request));
    if (!n.ok()) {
      result.status = n.status();
      break;
    }
    if (*n == 0) {
      result.eof = true;
      break;
    }
    result.bytes_read += *n;
    Bytes bytes(buffer.data(), *n);
    while (!bytes.empty()) {
      result.status = options.control.Check();
      if (!result.status.ok()) {
        break;
      }
      auto written =
          destination.WriteAt(destination_offset + result.bytes_written, bytes);
      if (!written.ok()) {
        result.status = written.status();
        break;
      }
      if (*written == 0) {
        result.status = absl::DataLossError("Write made no progress");
        break;
      }
      result.bytes_written += *written;
      bytes.remove_prefix(*written);
    }
    if (!result.status.ok()) {
      break;
    }
  }
  return result;
}
}  // namespace a11::io
