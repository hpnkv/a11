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

#include "a11/io/native_transfer.h"
#if defined(_WIN32)
#include <winsock2.h>

#include "a11/io/internal/cancellation_wake.h"
#endif

#include <algorithm>
#include <cerrno>
#include <limits>
#include <vector>

#include <absl/status/status_macros.h>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <mswsock.h>
#include <windows.h>

#include "a11/io/internal/windows_path.h"
#else
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "a11/io/internal/sigpipe.h"
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/sendfile.h>
#elif defined(__APPLE__)
#include <sys/clonefile.h>
#endif
#endif
namespace a11::io {
absl::Status CopyNewFile(std::string_view source, std::string_view destination,
                         const TransferOptions& options) {
  ABSL_RETURN_IF_ERROR(options.control.Check());
  ABSL_ASSIGN_OR_RETURN(auto from, File::Open(source));
  ABSL_ASSIGN_OR_RETURN(auto info, from.Stat());
  if (info.size > options.max_bytes) {
    return absl::ResourceExhaustedError("Copy exceeds byte budget");
  }
  const bool whole = options.max_bytes == std::numeric_limits<Offset>::max();
#if defined(_WIN32) && defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0602
  if (whole) {
    ABSL_ASSIGN_OR_RETURN(auto wide_from, internal::ToWindowsPath(source));
    ABSL_ASSIGN_OR_RETURN(auto wide_to, internal::ToWindowsPath(destination));
    using Copy2 =
        HRESULT(WINAPI*)(PCWSTR, PCWSTR, COPYFILE2_EXTENDED_PARAMETERS*);
    const auto copy = reinterpret_cast<Copy2>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CopyFile2"));
    if (copy != nullptr) {
      COPYFILE2_EXTENDED_PARAMETERS settings{};
      settings.dwSize = sizeof(settings);
      settings.dwCopyFlags = COPY_FILE_FAIL_IF_EXISTS;
      settings.pvCallbackContext = const_cast<Control*>(&options.control);
      settings.pProgressRoutine =
          [](const COPYFILE2_MESSAGE*,
             PVOID context) -> COPYFILE2_MESSAGE_ACTION {
        return static_cast<const Control*>(context)->Check().ok()
                   ? COPYFILE2_PROGRESS_CONTINUE
                   : COPYFILE2_PROGRESS_CANCEL;
      };
      const HRESULT result =
          copy(wide_from.c_str(), wide_to.c_str(), &settings);
      if (SUCCEEDED(result)) {
        return absl::OkStatus();
      }
      if (result != HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) &&
          result != HRESULT_FROM_WIN32(ERROR_CALL_NOT_IMPLEMENTED)) {
        ABSL_RETURN_IF_ERROR(options.control.Check());
        return absl::Status(
            result == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) ||
                    result == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)
                ? absl::StatusCode::kAlreadyExists
                : absl::StatusCode::kUnknown,
            "CopyFile2 failed: " + std::to_string(result));
      }
    }
  }
#elif defined(__APPLE__)
  if (whole) {
    const std::string target(destination);
    if (target.empty() || target.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError("Invalid copy destination");
    }
    const size_t slash = target.rfind('/');
    const std::string parent = slash == std::string::npos ? "."
                               : slash == 0               ? "/"
                                            : target.substr(0, slash);
    const std::string name =
        slash == std::string::npos ? target : target.substr(slash + 1);
    const int directory =
        ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
      return absl::ErrnoToStatus(errno, "open clone directory");
    }
    const int cloned = ::fclonefileat(from.descriptor(), directory,
                                      name.c_str(), CLONE_NOFOLLOW);
    const int error = errno;
    ::close(directory);
    if (cloned == 0) {
      return options.control.Check();
    }
    if (error != EXDEV && error != ENOTSUP && error != EINVAL &&
        error != ENOSYS) {
      return absl::ErrnoToStatus(error, "fclonefileat");
    }
  }
#else
  (void)whole;
#endif
  ABSL_ASSIGN_OR_RETURN(auto to,
                        File::Open(destination, OpenMode::kCreateExclusive));
#if defined(__linux__) && defined(FICLONE)
  if (whole) {
    if (::ioctl(to.descriptor(), FICLONE, from.descriptor()) == 0) {
      return options.control.Check();
    }
    if (errno != EXDEV && errno != EOPNOTSUPP && errno != EINVAL &&
        errno != ENOTTY && errno != ENOSYS && errno != EACCES &&
        errno != EPERM) {
      return absl::ErrnoToStatus(errno, "FICLONE");
    }
  }
#endif
  const auto copied = CopyFileRange(from, 0, to, 0, info.size, options);
  ABSL_RETURN_IF_ERROR(copied.status);
  if (copied.bytes_written != info.size) {
    return absl::AbortedError("Source shortened while copying");
  }
  return absl::OkStatus();
}

TransferResult SendFileToSocket(const File& file, Offset offset,
                                std::uintptr_t socket, Offset length,
                                const TransferOptions& options) {
  TransferResult result;
  if (file.descriptor() < 0) {
    result.status = absl::FailedPreconditionError("File is closed");
    return result;
  }
  if (options.buffer_bytes == 0 || options.buffer_bytes > 16 * 1024 * 1024 ||
      offset > static_cast<Offset>(INT64_MAX) ||
      length > static_cast<Offset>(INT64_MAX) - offset) {
    result.status =
        absl::InvalidArgumentError("Invalid socket transfer bounds");
    return result;
  }
#if !defined(_WIN32)
  if (socket > static_cast<std::uintptr_t>(INT_MAX)) {
    result.status = absl::InvalidArgumentError("Invalid socket descriptor");
    return result;
  }
  internal::SigpipeScope no_sigpipe;
#endif
  const Offset maximum = std::min(length, options.max_bytes);
  bool native = true;
  std::vector<char> buffer;
  while (result.bytes_written < maximum) {
    result.status = options.control.Check();
    if (!result.status.ok()) {
      break;
    }
    const size_t want = static_cast<size_t>(
        std::min<Offset>(maximum - result.bytes_written, 1024 * 1024));
    size_t sent = 0;
    if (native) {
#if defined(__linux__)
      off_t position = static_cast<off_t>(offset + result.bytes_written);
      const auto n = ::sendfile(static_cast<int>(socket), file.descriptor(),
                                &position, want);
      if (n < 0) {
        const int error = errno;
        if (error == EINTR) {
          continue;
        }
        if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP ||
            error == EACCES || error == EPERM) {
          native = false;
          continue;
        }
        result.status = absl::ErrnoToStatus(error, "sendfile");
        break;
      }
      sent = static_cast<size_t>(n);
#elif defined(__APPLE__)
      off_t n = static_cast<off_t>(want);
      const int code = ::sendfile(
          file.descriptor(), static_cast<int>(socket),
          static_cast<off_t>(offset + result.bytes_written), &n, nullptr, 0);
      sent = static_cast<size_t>(n);
      if (code != 0) {
        const int error = errno;
        result.bytes_written += sent;
        result.bytes_read += sent;
        if (error == EINTR) {
          continue;
        }
        if (error == EINVAL || error == ENOTSUP || error == ENOSYS) {
          native = false;
          continue;
        }
        result.status = absl::ErrnoToStatus(error, "sendfile");
        break;
      }
#elif defined(_WIN32)
      HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (event == nullptr) {
        result.status = absl::ResourceExhaustedError("CreateEvent failed");
        break;
      }
      OVERLAPPED operation{};
      operation.Offset = static_cast<DWORD>(offset + result.bytes_written);
      operation.OffsetHigh =
          static_cast<DWORD>((offset + result.bytes_written) >> 32U);
      // The low event bit suppresses packets on a caller-owned completion port.
      operation.hEvent = reinterpret_cast<HANDLE>(
          reinterpret_cast<std::uintptr_t>(event) | 1U);
      const auto sock = static_cast<SOCKET>(socket);
      const auto handle =
          reinterpret_cast<HANDLE>(_get_osfhandle(file.descriptor()));
      const BOOL ready = TransmitFile(sock, handle, static_cast<DWORD>(want), 0,
                                      &operation, nullptr, 0);
      int error = ready ? 0 : WSAGetLastError();
      if (ready || error == WSA_IO_PENDING) {
        internal::CancellationWake cancellation(options.control, [&] {
          CancelIoEx(reinterpret_cast<HANDLE>(sock), &operation);
        });
        WaitForSingleObject(event, INFINITE);
        const auto stopped = options.control.Check();
        if (!stopped.ok()) {
          result.status = stopped;
        }
        DWORD bytes = 0, flags = 0;
        error = WSAGetOverlappedResult(sock, &operation, &bytes, FALSE, &flags)
                    ? 0
                    : WSAGetLastError();
        sent = bytes;
      }
      CloseHandle(event);
      if (error != 0) {
        if (result.status.ok() &&
            (error == WSAEOPNOTSUPP || error == WSAEINVAL)) {
          native = false;
          continue;
        }
        result.bytes_written += sent;
        result.bytes_read += sent;
        if (result.status.ok()) {
          result.status = absl::UnknownError("TransmitFile failed: " +
                                             std::to_string(error));
        }
        break;
      }
#else
      native = false;
      continue;
#endif
      result.bytes_written += sent;
      result.bytes_read += sent;
      if (!sent) {
        result.eof = true;
        break;
      }
      if (!result.status.ok()) {
        break;
      }
      continue;
    }
    if (buffer.empty()) {
      buffer.resize(options.buffer_bytes);
    }
    auto n = file.ReadAt(offset + result.bytes_written,
                         {buffer.data(), std::min(buffer.size(), want)});
    if (!n.ok()) {
      result.status = n.status();
      break;
    }
    result.bytes_read += *n;
    if (*n == 0) {
      result.eof = true;
      break;
    }
    size_t consumed = 0;
    while (consumed < *n) {
      result.status = options.control.Check();
      if (!result.status.ok()) {
        return result;
      }
#if defined(_WIN32)
      const int wrote =
          ::send(static_cast<SOCKET>(socket), buffer.data() + consumed,
                 static_cast<int>(*n - consumed), 0);
      if (wrote == SOCKET_ERROR) {
        result.status = absl::UnknownError("send failed: " +
                                           std::to_string(WSAGetLastError()));
        return result;
      }
#else
      const auto wrote = ::send(static_cast<int>(socket),
                                buffer.data() + consumed, *n - consumed, 0);
      if (wrote < 0) {
        if (errno == EINTR) {
          continue;
        }
        result.status = absl::ErrnoToStatus(errno, "send");
        return result;
      }
#endif
      if (wrote == 0) {
        result.status = absl::DataLossError("Socket made no progress");
        return result;
      }
      consumed += static_cast<size_t>(wrote);
      result.bytes_written += static_cast<size_t>(wrote);
    }
  }
  return result;
}
}  // namespace a11::io
