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

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/strings/match.h>

#include "a11/io/internal/sigpipe.h"

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace a11::io {
namespace {
[[maybe_unused]] absl::Status Unsupported() {
  return absl::UnimplementedError("Native descriptor I/O requires POSIX");
}
#if defined(__unix__) || defined(__APPLE__)
absl::Status Error(std::string_view operation) {
  return absl::ErrnoToStatus(errno, operation);
}

absl::Status CheckRange(Offset offset, size_t length) {
  const auto maximum = static_cast<Offset>(std::numeric_limits<off_t>::max());
  if (offset > maximum || length > maximum - offset) {
    return absl::OutOfRangeError("File range exceeds native offsets");
  }
  return absl::OkStatus();
}
#endif
}  // namespace

File& File::operator=(File&& other) noexcept {
  if (this != &other) {
    Close().IgnoreError();
    fd_ = std::exchange(other.fd_, -1);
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
#if defined(__unix__) || defined(__APPLE__)
  // A close interrupted on Linux may already have released the descriptor.
  if (fd >= 0 && ::close(fd) < 0) {
    return Error("close");
  }
  return absl::OkStatus();
#else
  return fd < 0 ? absl::OkStatus() : Unsupported();
#endif
}

absl::StatusOr<File> File::Open(std::string_view path, OpenMode mode,
                                [[maybe_unused]] unsigned permissions) {
  if (path.empty() || absl::StrContains(path, '\0')) {
    return absl::InvalidArgumentError("Invalid native path");
  }
#if defined(__unix__) || defined(__APPLE__)
  int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
  switch (mode) {
    case OpenMode::kRead:
      flags |= O_RDONLY;
      break;
    case OpenMode::kReadWrite:
      flags |= O_RDWR;
      break;
    case OpenMode::kCreateExclusive:
      flags |= O_RDWR | O_CREAT | O_EXCL;
      break;
  }
  const std::string name(path);
  int fd;
  do {
    fd = ::open(name.c_str(), flags, static_cast<mode_t>(permissions & 07777U));
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return Error("open");
  }
  File file(fd);
  struct stat info{};
  if (::fstat(fd, &info) < 0) {
    return Error("fstat");
  }
  if (!S_ISREG(info.st_mode)) {
    return absl::FailedPreconditionError("Expected a regular file");
  }
  file.stream_ = false;
  file.writable_ = mode != OpenMode::kRead;
  return file;
#else
  (void)mode;
  return Unsupported();
#endif
}

absl::StatusOr<FileInfo> File::Stat() const {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
#if defined(__unix__) || defined(__APPLE__)
  struct stat info{};
  if (::fstat(fd_, &info) < 0) {
    return Error("fstat");
  }
  if (info.st_size < 0) {
    return absl::OutOfRangeError("Negative file size");
  }
  FileInfo result;
  result.size = static_cast<Offset>(info.st_size);
  result.device = static_cast<std::uint64_t>(info.st_dev);
  result.inode = static_cast<std::uint64_t>(info.st_ino);
#if defined(__APPLE__)
  result.modified_seconds = info.st_mtimespec.tv_sec;
  result.modified_nanoseconds = info.st_mtimespec.tv_nsec;
  result.changed_seconds = info.st_ctimespec.tv_sec;
  result.changed_nanoseconds = info.st_ctimespec.tv_nsec;
#else
  result.modified_seconds = info.st_mtim.tv_sec;
  result.modified_nanoseconds = info.st_mtim.tv_nsec;
  result.changed_seconds = info.st_ctim.tv_sec;
  result.changed_nanoseconds = info.st_ctim.tv_nsec;
#endif
  return result;
#else
  return Unsupported();
#endif
}

absl::StatusOr<size_t> File::Read(MutableBytes destination) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
#if defined(__unix__) || defined(__APPLE__)
  ssize_t n;
  do {
    n = ::read(fd_, destination.data(),
               std::min(destination.size(), static_cast<size_t>(SSIZE_MAX)));
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    return Error("read");
  }
  return static_cast<size_t>(n);
#else
  (void)destination;
  return Unsupported();
#endif
}

absl::StatusOr<size_t> File::Write(Bytes bytes) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (!writable()) {
    return absl::PermissionDeniedError("File is read-only");
  }
#if defined(__unix__) || defined(__APPLE__)
  internal::SigpipeScope sigpipe(stream_);
  ssize_t n;
  do {
    n = ::write(fd_, bytes.data(),
                std::min(bytes.size(), static_cast<size_t>(SSIZE_MAX)));
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    return Error("write");
  }
  return static_cast<size_t>(n);
#else
  (void)bytes;
  return Unsupported();
#endif
}

absl::StatusOr<size_t> File::ReadAt(Offset offset,
                                    MutableBytes destination) const {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
#if defined(__unix__) || defined(__APPLE__)
  const size_t length =
      std::min(destination.size(), static_cast<size_t>(SSIZE_MAX));
  ABSL_RETURN_IF_ERROR(CheckRange(offset, length));
  ssize_t n;
  do {
    n = ::pread(fd_, destination.data(), length, static_cast<off_t>(offset));
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    return Error("pread");
  }
  return static_cast<size_t>(n);
#else
  (void)offset;
  (void)destination;
  return Unsupported();
#endif
}

absl::StatusOr<size_t> File::WriteAt(Offset offset, Bytes bytes) const {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (!writable()) {
    return absl::PermissionDeniedError("File is read-only");
  }
#if defined(__unix__) || defined(__APPLE__)
  const size_t length = std::min(bytes.size(), static_cast<size_t>(SSIZE_MAX));
  ABSL_RETURN_IF_ERROR(CheckRange(offset, length));
  ssize_t n;
  do {
    n = ::pwrite(fd_, bytes.data(), length, static_cast<off_t>(offset));
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    return Error("pwrite");
  }
  return static_cast<size_t>(n);
#else
  (void)offset;
  (void)bytes;
  return Unsupported();
#endif
}

absl::StatusOr<size_t> File::ReadV(std::span<const MutableBytes> destinations) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
#if defined(__unix__) || defined(__APPLE__)
  std::array<iovec, 64> vectors{};
  const size_t count = std::min(vectors.size(), destinations.size());
  auto remaining = static_cast<size_t>(SSIZE_MAX);
  for (size_t i = 0; i < count; ++i) {
    const size_t n = std::min(remaining, destinations[i].size());
    vectors[i] = {destinations[i].data(), n};
    remaining -= n;
  }
  ssize_t n;
  do {
    n = ::readv(fd_, vectors.data(), static_cast<int>(count));
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    return Error("readv");
  }
  return static_cast<size_t>(n);
#else
  (void)destinations;
  return Unsupported();
#endif
}

absl::StatusOr<size_t> File::WriteV(std::span<const Bytes> sources) {
  if (fd_ < 0) {
    return absl::FailedPreconditionError("File is closed");
  }
  if (!writable()) {
    return absl::PermissionDeniedError("File is read-only");
  }
#if defined(__unix__) || defined(__APPLE__)
  internal::SigpipeScope sigpipe(stream_);
  std::array<iovec, 64> vectors{};
  const size_t count = std::min(vectors.size(), sources.size());
  auto remaining = static_cast<size_t>(SSIZE_MAX);
  for (size_t i = 0; i < count; ++i) {
    const size_t n = std::min(remaining, sources[i].size());
    // POSIX writev borrows its iov_base without modifying it.
    vectors[i] = {const_cast<char*>(sources[i].data()), n};
    remaining -= n;
  }
  ssize_t n;
  do {
    n = ::writev(fd_, vectors.data(), static_cast<int>(count));
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    return Error("writev");
  }
  return static_cast<size_t>(n);
#else
  (void)sources;
  return Unsupported();
#endif
}

absl::StatusOr<Buffer> MapImmutableFile(const File& file, Offset offset,
                                        size_t length) {
#if defined(__unix__) || defined(__APPLE__)
  ABSL_RETURN_IF_ERROR(CheckRange(offset, length));
  ABSL_ASSIGN_OR_RETURN(auto info, file.Stat());
  if (offset > info.size || length > info.size - offset) {
    return absl::OutOfRangeError("Mapping exceeds file size");
  }
  if (length == 0) {
    return Buffer{};
  }
  const long native_page = ::sysconf(_SC_PAGESIZE);
  if (native_page <= 0) {
    return absl::InternalError("Page size unavailable");
  }
  const auto page = static_cast<Offset>(native_page);
  const auto delta = static_cast<size_t>(offset % page);
  if (length > std::numeric_limits<size_t>::max() - delta) {
    return absl::OutOfRangeError("Mapping size overflow");
  }
  const size_t mapped = length + delta;
  void* memory = ::mmap(nullptr, mapped, PROT_READ, MAP_PRIVATE,
                        file.descriptor(), static_cast<off_t>(offset - delta));
  if (memory == MAP_FAILED) {
    return Error("mmap");
  }
  return absl::MakeCordFromExternal(
      absl::string_view(static_cast<const char*>(memory) + delta, length),
      [memory, mapped](absl::string_view) { ::munmap(memory, mapped); });
#else
  (void)file;
  (void)offset;
  (void)length;
  return Unsupported();
#endif
}

TransferResult CopyFileRange(const File& source, Offset source_offset,
                             const File& destination, Offset destination_offset,
                             Offset length, const TransferOptions& options) {
  TransferResult result;
  if (!destination.writable()) {
    result.status = absl::PermissionDeniedError("Destination is read-only");
    return result;
  }
  auto before = source.Stat();
  auto target = destination.Stat();
  if (!before.ok()) {
    result.status = before.status();
    return result;
  }
  if (!target.ok()) {
    result.status = target.status();
    return result;
  }
  if (before->device == target->device && before->inode == target->inode) {
    result.status =
        absl::InvalidArgumentError("Same-object transfer is unsupported");
    return result;
  }
  if (options.buffer_bytes == 0 || options.buffer_bytes > 16 * 1024 * 1024 ||
      length > std::numeric_limits<Offset>::max() - source_offset ||
      length > std::numeric_limits<Offset>::max() - destination_offset) {
    result.status =
        absl::InvalidArgumentError("Invalid transfer range or buffer");
    return result;
  }
  length = std::min(length, options.max_bytes);
  std::vector<char> buffer;
  bool native = true;
  while (result.bytes_written < length) {
    result.status = options.control.Check();
    if (!result.status.ok()) {
      break;
    }
    const size_t request = static_cast<size_t>(
        std::min<Offset>(length - result.bytes_written, options.buffer_bytes));
#if defined(__linux__) && defined(SYS_copy_file_range) && \
    (!defined(__ANDROID__) || __ANDROID_API__ >= 34)
    if (native) {
      result.status = CheckRange(source_offset + result.bytes_written, request);
      if (!result.status.ok()) {
        break;
      }
      result.status =
          CheckRange(destination_offset + result.bytes_written, request);
      if (!result.status.ok()) {
        break;
      }
      auto in = static_cast<off_t>(source_offset + result.bytes_written);
      auto out = static_cast<off_t>(destination_offset + result.bytes_written);
      const auto n = ::syscall(SYS_copy_file_range, source.descriptor(), &in,
                               destination.descriptor(), &out, request, 0);
      if (n > 0) {
        result.bytes_read += static_cast<Offset>(n);
        result.bytes_written += static_cast<Offset>(n);
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && errno != ENOSYS && errno != EXDEV && errno != EINVAL &&
          errno != EOPNOTSUPP && errno != EPERM) {
        result.status = Error("copy_file_range");
        break;
      }
      // A zero native result may indicate an unsupported virtual filesystem.
      native = false;
    }
#else
    (void)native;
#endif
    if (buffer.empty()) {
      buffer.resize(options.buffer_bytes);
    }
    auto read = source.ReadAt(source_offset + result.bytes_written,
                              MutableBytes(buffer.data(), request));
    if (!read.ok()) {
      result.status = read.status();
      break;
    }
    if (*read == 0) {
      result.eof = true;
      break;
    }
    result.bytes_read += *read;
    Bytes bytes(buffer.data(), *read);
    while (!bytes.empty()) {
      result.status = options.control.Check();
      if (!result.status.ok()) {
        break;
      }
      auto n =
          destination.WriteAt(destination_offset + result.bytes_written, bytes);
      if (!n.ok()) {
        result.status = n.status();
        break;
      }
      if (*n == 0) {
        result.status = absl::DataLossError("Write made no progress");
        break;
      }
      result.bytes_written += *n;
      bytes.remove_prefix(*n);
    }
    if (!result.status.ok()) {
      break;
    }
  }
  return result;
}
}  // namespace a11::io
