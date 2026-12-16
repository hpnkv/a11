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

#include "a11/io/atomic_file.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <limits>
#include <utility>

#include <absl/status/status_macros.h>
#include <absl/time/clock.h>
#if defined(_WIN32)
#include <io.h>
#include <windows.h>

#include "a11/io/internal/windows_path.h"
#else
#include <fcntl.h>
#include <unistd.h>
#endif
namespace a11::io {
namespace {
void Remove(const std::string& path) {
#if defined(_WIN32)
  auto wide = internal::ToWindowsPath(path);
  if (wide.ok()) {
    DeleteFileW(wide->c_str());
  }
#else
  ::unlink(path.c_str());
#endif
}
}  // namespace

AtomicFile::AtomicFile(std::string path, std::string temporary, File file)
    : path_(std::move(path)),
      temporary_(std::move(temporary)),
      file_(std::move(file)) {}

AtomicFile::~AtomicFile() {
  file_.Close().IgnoreError();
  if (!committed_) {
    Remove(temporary_);
  }
}

absl::StatusOr<std::unique_ptr<AtomicFile>> AtomicFile::Create(
    std::string path, unsigned permissions) {
  if (path.empty() || path.find('\0') != std::string::npos) {
    return absl::InvalidArgumentError("Invalid checkpoint path");
  }
#if defined(_WIN32)
  static std::atomic<unsigned long long> sequence{0};
  LARGE_INTEGER clock{};
  QueryPerformanceCounter(&clock);
  for (unsigned i = 0; i < 128; ++i) {
    std::string temporary = path + ".a11-" +
                            std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(clock.QuadPart) + "-" +
                            std::to_string(sequence.fetch_add(1));
    auto file = File::Open(temporary, OpenMode::kCreateExclusive, permissions);
    if (file.ok()) {
      return std::unique_ptr<AtomicFile>(new AtomicFile(
          std::move(path), std::move(temporary), std::move(*file)));
    }
    if (!absl::IsAlreadyExists(file.status())) {
      return file.status();
    }
  }
  return absl::ResourceExhaustedError("Temporary name collisions");
#else
  static std::atomic<unsigned long long> sequence{0};
  for (unsigned attempt = 0; attempt < 128; ++attempt) {
    std::string temporary = path + ".a11-" + std::to_string(::getpid()) + "-" +
                            std::to_string(absl::ToUnixNanos(absl::Now())) +
                            "-" + std::to_string(sequence.fetch_add(1));
    auto file = File::Open(temporary, OpenMode::kCreateExclusive, permissions);
    if (file.ok()) {
      return std::unique_ptr<AtomicFile>(new AtomicFile(
          std::move(path), std::move(temporary), std::move(*file)));
    }
    if (!absl::IsAlreadyExists(file.status())) {
      return file.status();
    }
  }
  return absl::ResourceExhaustedError("Temporary name collisions");
#endif
}

absl::StatusOr<size_t> AtomicFile::Write(Bytes bytes) {
  if (committed_) {
    return absl::FailedPreconditionError("Already committed");
  }
  return file_.Write(bytes);
}

absl::Status AtomicFile::Commit(bool durable) {
  if (committed_) {
    return absl::FailedPreconditionError("Already committed");
  }
  if (durable) {
    ABSL_RETURN_IF_ERROR(file_.Sync());
  }
#if defined(_WIN32)
  ABSL_RETURN_IF_ERROR(file_.Close());
  ABSL_ASSIGN_OR_RETURN(auto from, internal::ToWindowsPath(temporary_));
  ABSL_ASSIGN_OR_RETURN(auto to, internal::ToWindowsPath(path_));
  if (!MoveFileExW(
          from.c_str(), to.c_str(),
          MOVEFILE_REPLACE_EXISTING | (durable ? MOVEFILE_WRITE_THROUGH : 0))) {
    return absl::UnknownError("MoveFileExW failed: " +
                              std::to_string(GetLastError()));
  }
  committed_ = true;
#else
  if (::rename(temporary_.c_str(), path_.c_str()) != 0) {
    return absl::ErrnoToStatus(errno, "rename checkpoint");
  }
  // Publication precedes directory sync; cleanup leaves the published name
  // live.
  committed_ = true;
  if (durable) {
    const auto slash = path_.rfind('/');
    const std::string parent = slash == std::string::npos ? "."
                               : slash == 0 ? "/"
                                            : path_.substr(0, slash);
    const int directory =
        ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
      return absl::ErrnoToStatus(errno, "open checkpoint directory");
    }
    const int synced = ::fsync(directory);
    const int error = errno;
    ::close(directory);
    if (synced != 0) {
      return absl::ErrnoToStatus(error, "sync checkpoint directory");
    }
  }
#endif
  return absl::OkStatus();
}

absl::Status File::Sync() const {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
#if defined(_WIN32)
  if (!FlushFileBuffers(
          reinterpret_cast<HANDLE>(_get_osfhandle(descriptor())))) {
    return absl::UnknownError("FlushFileBuffers failed: " +
                              std::to_string(GetLastError()));
  }
#else
  int result;
  do {
    result = ::fsync(descriptor());
  } while (result != 0 && errno == EINTR);
  if (result != 0) {
    return absl::ErrnoToStatus(errno, "fsync");
  }
#endif
  return absl::OkStatus();
}
}  // namespace a11::io
