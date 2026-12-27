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

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

#include <absl/status/status_macros.h>

#include "a11/io/file.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__ANDROID__)
#include <android/sharedmem.h>
#elif defined(__linux__)
#include <linux/memfd.h>
#include <sys/syscall.h>
#endif
#endif
namespace a11::io {
namespace {
void CloseMemoryHandle(std::intptr_t native) {
  if (native == -1) {
    return;
  }
#if defined(_WIN32)
  CloseHandle(reinterpret_cast<HANDLE>(native));
#else
  ::close(static_cast<int>(native));
#endif
}
}  // namespace

SharedMemoryHandle::SharedMemoryHandle(SharedMemoryHandle&& other) noexcept
    : native_(std::exchange(other.native_, -1)),
      length_(std::exchange(other.length_, 0)) {}

SharedMemoryHandle& SharedMemoryHandle::operator=(
    SharedMemoryHandle&& other) noexcept {
  if (this != &other) {
    CloseMemoryHandle(native_);
    native_ = std::exchange(other.native_, -1);
    length_ = std::exchange(other.length_, 0);
  }
  return *this;
}

SharedMemoryHandle::~SharedMemoryHandle() {
  CloseMemoryHandle(native_);
}

SharedMemoryHandle SharedMemoryHandle::Adopt(std::intptr_t native,
                                             size_t length, Extent) {
  SharedMemoryHandle handle;
  handle.native_ = native;
  handle.length_ = length;
  return handle;
}

absl::StatusOr<SharedMemoryHandle> SharedMemoryHandle::Duplicate() const {
  if (native_ == -1 || length_ == 0) {
    return absl::FailedPreconditionError("No shared-memory capability");
  }
#if defined(_WIN32)
  HANDLE duplicate = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(native_),
                       GetCurrentProcess(), &duplicate, 0, FALSE,
                       DUPLICATE_SAME_ACCESS)) {
    return absl::ResourceExhaustedError("DuplicateHandle failed: " +
                                        std::to_string(GetLastError()));
  }
  return Adopt(reinterpret_cast<std::intptr_t>(duplicate), length_,
               Extent::kGuaranteedStable);
#else
  const int duplicate = ::fcntl(static_cast<int>(native_), F_DUPFD_CLOEXEC, 0);
  if (duplicate < 0) {
    return absl::ErrnoToStatus(errno, "duplicate shared memory");
  }
  return Adopt(duplicate, length_, Extent::kGuaranteedStable);
#endif
}

SharedMemory::SharedMemory(SharedMemory&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      handle_(std::move(other.handle_)) {}

SharedMemory& SharedMemory::operator=(SharedMemory&& other) noexcept {
  if (this != &other) {
    SharedMemory old(std::move(*this));
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
    handle_ = std::move(other.handle_);
  }
  return *this;
}

SharedMemory::~SharedMemory() {
  if (data_ != nullptr) {
#if defined(_WIN32)
    UnmapViewOfFile(data_);
#else
    ::munmap(data_, size_);
#endif
  }
}

absl::StatusOr<SharedMemory> SharedMemory::Import(SharedMemoryHandle handle) {
  if (handle.get() == -1 || handle.size() == 0 ||
      handle.size() > static_cast<size_t>(INT64_MAX)) {
    return absl::InvalidArgumentError("Invalid shared-memory capability");
  }
#if defined(_WIN32)
  void* data = MapViewOfFile(reinterpret_cast<HANDLE>(handle.get()),
                             FILE_MAP_ALL_ACCESS, 0, 0, handle.size());
  if (data == nullptr) {
    return absl::PermissionDeniedError("MapViewOfFile failed: " +
                                       std::to_string(GetLastError()));
  }
#else
  if (handle.get() < 0 || handle.get() > INT_MAX) {
    return absl::InvalidArgumentError("Invalid shared-memory descriptor");
  }
#if defined(__ANDROID__)
  const size_t ashmem_size = ASharedMemory_getSize(static_cast<int>(handle.get()));
  if (ashmem_size > 0) {
    if (ashmem_size < handle.size()) {
      return absl::OutOfRangeError(
          "Shared-memory backing size=" + std::to_string(ashmem_size) +
          " requested=" + std::to_string(handle.size()));
    }
  } else {
    struct stat info{};
    if (::fstat(static_cast<int>(handle.get()), &info) != 0) {
      return absl::ErrnoToStatus(errno, "shared-memory fstat");
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<Offset>(info.st_size) < handle.size()) {
      return absl::OutOfRangeError(
          "Shared-memory backing size=" + std::to_string(info.st_size) +
          " mode=" + std::to_string(info.st_mode) +
          " requested=" + std::to_string(handle.size()));
    }
  }
#else
  struct stat info{};
  if (::fstat(static_cast<int>(handle.get()), &info) != 0) {
    return absl::ErrnoToStatus(errno, "shared-memory fstat");
  }
  bool storage = S_ISREG(info.st_mode);
#if defined(__APPLE__)
  // Darwin omits file-type bits for POSIX shared-memory descriptors.
  storage = storage || (info.st_mode & S_IFMT) == 0;
#endif
  if (!storage || info.st_size < 0 ||
      static_cast<Offset>(info.st_size) < handle.size()) {
    return absl::OutOfRangeError(
        "Shared-memory backing size=" + std::to_string(info.st_size) +
        " mode=" + std::to_string(info.st_mode) +
        " requested=" + std::to_string(handle.size()));
  }
#endif
  void* data = ::mmap(nullptr, handle.size(), PROT_READ | PROT_WRITE,
                      MAP_SHARED, static_cast<int>(handle.get()), 0);
  if (data == MAP_FAILED) {
    return absl::ErrnoToStatus(errno, "map shared memory");
  }
#endif
  SharedMemory memory;
  memory.data_ = static_cast<char*>(data);
  memory.size_ = handle.size();
  memory.handle_ = std::move(handle);
  return memory;
}

absl::StatusOr<SharedMemoryHandle> SharedMemory::Export() const {
  return handle_.Duplicate();
}

absl::StatusOr<SharedMemory> SharedMemory::Create(size_t length) {
  if (length == 0) {
    return SharedMemory{};
  }
  if (length > static_cast<size_t>(INT64_MAX)) {
    return absl::OutOfRangeError("Shared-memory extent exceeds native offsets");
  }
#if defined(_WIN32)
  const auto size = static_cast<Offset>(length);
  HANDLE section = CreateFileMappingW(
      INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
      static_cast<DWORD>(size >> 32U), static_cast<DWORD>(size), nullptr);
  if (section == nullptr) {
    return absl::ResourceExhaustedError("CreateFileMappingW failed: " +
                                        std::to_string(GetLastError()));
  }
  return Import(SharedMemoryHandle::Adopt(
      reinterpret_cast<std::intptr_t>(section), length,
      SharedMemoryHandle::Extent::kGuaranteedStable));
#else
#if defined(__ANDROID__)
  const int fd = ASharedMemory_create("a11-region", length);
  if (fd < 0) {
    return absl::ErrnoToStatus(errno, "ASharedMemory_create");
  }
  (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
  return Import(SharedMemoryHandle::Adopt(
      fd, length, SharedMemoryHandle::Extent::kGuaranteedStable));
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  const char* tmpdir = std::getenv("TMPDIR");
  std::string base = (tmpdir != nullptr && *tmpdir != '\0') ? tmpdir : "/tmp";
  while (base.size() > 1 && base.back() == '/') {
    base.pop_back();
  }
  static std::atomic<unsigned> sequence{0};
  int fd = -1;
  for (unsigned attempt = 0; attempt < 128; ++attempt) {
    char suffix[40]{};
    std::snprintf(suffix, sizeof(suffix), "/a11-shm-%08x-%08x",
                  static_cast<unsigned>(::getpid()), sequence.fetch_add(1));
    const std::string path = base + suffix;
    fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0) {
      ::unlink(path.c_str());
      break;
    }
    if (errno != EEXIST) {
      return absl::ErrnoToStatus(errno, "create shared memory");
    }
  }
  if (fd < 0) {
    return absl::ResourceExhaustedError("Shared-memory name collisions");
  }
  auto handle = SharedMemoryHandle::Adopt(
      fd, length, SharedMemoryHandle::Extent::kGuaranteedStable);
  if (::ftruncate(fd, static_cast<off_t>(length)) != 0) {
    return absl::ErrnoToStatus(errno, "size shared memory");
  }
  return Import(std::move(handle));
#else
  int fd = -1;
  bool seal = false;
#if defined(__linux__) && defined(SYS_memfd_create)
  fd = static_cast<int>(::syscall(SYS_memfd_create, "a11-region",
                                  MFD_CLOEXEC | MFD_ALLOW_SEALING));
  seal = fd >= 0;
#endif
  if (fd < 0) {
    static std::atomic<unsigned> sequence{0};
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
      char name[32]{};
      std::snprintf(name, sizeof(name), "/a11-%08x-%08x",
                    static_cast<unsigned>(::getpid()), sequence.fetch_add(1));
      fd = ::shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
      if (fd >= 0) {
        ::shm_unlink(name);
        break;
      }
      if (errno != EEXIST) {
        return absl::ErrnoToStatus(errno, "create shared memory");
      }
    }
    if (fd < 0) {
      return absl::ResourceExhaustedError("Shared-memory name collisions");
    }
  }
  auto handle = SharedMemoryHandle::Adopt(
      fd, length, SharedMemoryHandle::Extent::kGuaranteedStable);
  if (::ftruncate(fd, static_cast<off_t>(length)) != 0) {
    return absl::ErrnoToStatus(errno, "size shared memory");
  }
#if defined(__linux__)
  const int allocated = ::posix_fallocate(fd, 0, static_cast<off_t>(length));
  if (allocated != 0) {
    return absl::ErrnoToStatus(allocated, "reserve shared memory");
  }
  if (seal && ::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) < 0) {
    return absl::ErrnoToStatus(errno, "seal shared-memory extent");
  }
#else
  (void)seal;
#endif
  return Import(std::move(handle));
#endif
#endif
}
}  // namespace a11::io
