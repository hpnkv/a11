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

#include "a11/io/shm/manager.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <windows.h>

#include "a11/internal/windows_error.h"
#include "a11/io/internal/cancellation_wake.h"
#include "a11/io/internal/windows_path.h"
#include "a11/io/internal/windows_security.h"
#include "thread/boost_primitives.h"

namespace a11::io {
namespace {

constexpr std::string_view kPipePrefix = R"(\\.\pipe\)";
constexpr std::string_view kManagedPipePrefix = R"(\\.\pipe\a11-shm-)";
constexpr ULONG_PTR kWakeKey = 1;
constexpr ULONG_PTR kFirstClientKey = 2;

class UniqueHandle {
 public:
  UniqueHandle() = default;

  explicit UniqueHandle(HANDLE handle)
      : handle_(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}

  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;

  UniqueHandle(UniqueHandle&& other) noexcept
      : handle_(std::exchange(other.handle_, nullptr)) {}

  UniqueHandle& operator=(UniqueHandle&& other) noexcept {
    if (this != &other) {
      Reset();
      handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
  }

  ~UniqueHandle() { Reset(); }

  void Reset(HANDLE next = nullptr) {
    if (handle_ != nullptr) {
      CloseHandle(handle_);
    }
    handle_ = next == INVALID_HANDLE_VALUE ? nullptr : next;
  }

  [[nodiscard]] HANDLE get() const { return handle_; }

  [[nodiscard]] bool valid() const { return handle_ != nullptr; }

 private:
  HANDLE handle_ = nullptr;
};

struct UserSid {
  std::vector<std::byte> storage;

  [[nodiscard]] PSID absl_nullable sid() const {
    if (storage.empty()) {
      return nullptr;
    }
    return reinterpret_cast<const TOKEN_USER*>(storage.data())->User.Sid;
  }
};

absl::StatusOr<UserSid> ReadTokenUser(HANDLE token) {
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) {
    return a11::internal::WindowsError("Size token user identity");
  }
  UserSid result;
  result.storage.resize(size);
  if (!GetTokenInformation(token, TokenUser, result.storage.data(), size,
                           &size)) {
    return a11::internal::WindowsError("Read token user identity");
  }
  return result;
}

absl::StatusOr<UserSid> CurrentUserSid() {
  HANDLE raw_token = nullptr;
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw_token)) {
    if (GetLastError() != ERROR_NO_TOKEN ||
        !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
      return a11::internal::WindowsError("Open current user token");
    }
  }
  UniqueHandle token(raw_token);
  return ReadTokenUser(token.get());
}

absl::Status VerifyObjectOwner(HANDLE object, SE_OBJECT_TYPE type,
                               PSID absl_nonnull expected_owner,
                               std::string_view description) {
  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD code =
      GetSecurityInfo(object, type, OWNER_SECURITY_INFORMATION, &owner, nullptr,
                      nullptr, nullptr, &descriptor);
  if (code != ERROR_SUCCESS) {
    return a11::internal::WindowsError(description, code);
  }
  const bool matches = owner != nullptr && EqualSid(owner, expected_owner);
  LocalFree(descriptor);
  if (!matches) {
    return absl::PermissionDeniedError(
        absl::StrCat(description, " has a different owner"));
  }
  return absl::OkStatus();
}

absl::Status VerifyPrivateDirectory(const std::wstring& directory,
                                    PSID absl_nonnull expected_owner) {
  UniqueHandle handle(CreateFileW(
      directory.c_str(), READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr));
  if (!handle.valid()) {
    return a11::internal::WindowsError("Open manager directory");
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(handle.get(), &info)) {
    return a11::internal::WindowsError("Stat manager directory");
  }
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return absl::PermissionDeniedError(
        "Manager requires a real owner-only directory");
  }
  PSID owner = nullptr;
  PACL dacl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD code =
      GetSecurityInfo(handle.get(), SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, nullptr, &dacl, nullptr, &descriptor);
  if (code != ERROR_SUCCESS) {
    return a11::internal::WindowsError("Query manager directory ACL", code);
  }
  absl::Status status = absl::OkStatus();
  if (owner == nullptr || !EqualSid(owner, expected_owner) || dacl == nullptr) {
    status =
        absl::PermissionDeniedError("Manager requires an owner-only directory");
  } else {
    ACL_SIZE_INFORMATION acl_info{};
    if (!GetAclInformation(dacl, &acl_info, sizeof(acl_info),
                           AclSizeInformation)) {
      status = a11::internal::WindowsError("Read manager directory ACL");
    } else {
      for (DWORD index = 0; index < acl_info.AceCount; ++index) {
        LPVOID raw_ace = nullptr;
        if (!GetAce(dacl, index, &raw_ace)) {
          status = a11::internal::WindowsError("Inspect manager directory ACE");
          break;
        }
        const auto* header = static_cast<const ACE_HEADER*>(raw_ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
          continue;
        }
        const auto* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(raw_ace);
        PSID sid =
            const_cast<PSID>(reinterpret_cast<const void*>(&allowed->SidStart));
        if (!EqualSid(sid, expected_owner) &&
            !IsWellKnownSid(sid, WinLocalSystemSid) &&
            !IsWellKnownSid(sid, WinBuiltinAdministratorsSid)) {
          status = absl::PermissionDeniedError(
              "Manager requires an owner-only directory");
          break;
        }
      }
    }
  }
  LocalFree(descriptor);
  return status;
}

bool SameUserPipeClient(HANDLE pipe, PSID absl_nonnull expected_owner) {
  if (!ImpersonateNamedPipeClient(pipe)) {
    return false;
  }
  HANDLE raw_token = nullptr;
  const BOOL opened =
      OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw_token);
  const BOOL reverted = RevertToSelf();
  if (!reverted) {
    if (opened && raw_token != nullptr) {
      CloseHandle(raw_token);
    }
    return false;
  }
  if (!opened || raw_token == nullptr) {
    return false;
  }
  UniqueHandle token(raw_token);
  absl::StatusOr<UserSid> client = ReadTokenUser(token.get());
  return client.ok() && client->sid() != nullptr &&
         EqualSid(client->sid(), expected_owner);
}

absl::StatusOr<std::string> RandomHex(size_t bytes) {
  std::vector<unsigned char> entropy(bytes);
  const NTSTATUS status = BCryptGenRandom(nullptr, entropy.data(),
                                          static_cast<ULONG>(entropy.size()),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  if (status != 0) {
    return absl::InternalError("Failed to generate random shared-memory name");
  }
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(bytes * 2);
  for (unsigned char byte : entropy) {
    encoded.push_back(kHex[byte >> 4U]);
    encoded.push_back(kHex[byte & 15U]);
  }
  return encoded;
}

bool IsValidPipeEndpoint(std::string_view endpoint) {
  if (!absl::StartsWith(endpoint, kPipePrefix)) {
    return false;
  }
  const std::string_view leaf = endpoint.substr(kPipePrefix.size());
  if (leaf.empty() || leaf.size() > 200 ||
      leaf.find_first_of("\\/\0") != std::string_view::npos ||
      absl::StrContains(leaf, "..")) {
    return false;
  }
  return std::ranges::all_of(leaf, [](char raw_ch) {
    const auto ch = static_cast<unsigned char>(raw_ch);
    return ch >= 0x20 && ch < 0x7f;
  });
}

bool IsValidRegionName(std::string_view name) {
  return name.starts_with("/a11-") && name.size() == 29 &&
         name.find_first_not_of("0123456789abcdef", 5) ==
             std::string_view::npos;
}

std::wstring SectionNameFromRegion(std::string_view name) {
  std::wstring wide = L"Local\\";
  wide.reserve(wide.size() + name.size() - 1);
  for (size_t index = 1; index < name.size(); ++index) {
    wide.push_back(static_cast<wchar_t>(name[index]));
  }
  return wide;
}

DWORD RemainingMillis(absl::Time deadline) {
  if (deadline == absl::InfiniteFuture()) {
    return INFINITE;
  }
  const absl::Duration remaining = deadline - absl::Now();
  if (remaining <= absl::ZeroDuration()) {
    return 0;
  }
  const std::int64_t millis =
      absl::ToInt64Milliseconds(absl::Ceil(remaining, absl::Milliseconds(1)));
  return static_cast<DWORD>(std::clamp<std::int64_t>(
      millis, 1, static_cast<std::int64_t>(INFINITE - 1)));
}

absl::Status WriteAllOverlapped(HANDLE pipe, HANDLE event,
                                std::string_view bytes, absl::Time deadline,
                                bool suppress_iocp = false) {
  HANDLE overlapped_event =
      suppress_iocp ? reinterpret_cast<HANDLE>(
                          reinterpret_cast<std::uintptr_t>(event) | 1U)
                    : event;
  while (!bytes.empty()) {
    ResetEvent(event);
    OVERLAPPED overlapped{};
    overlapped.hEvent = overlapped_event;
    DWORD written = 0;
    const BOOL ok =
        WriteFile(pipe, bytes.data(), static_cast<DWORD>(bytes.size()),
                  &written, &overlapped);
    if (!ok) {
      const DWORD error = GetLastError();
      if (error != ERROR_IO_PENDING) {
        if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA) {
          return absl::UnavailableError("Manager disconnected");
        }
        return a11::internal::WindowsError("Write shared memory manager pipe",
                                           error);
      }
      const DWORD wait = WaitForSingleObject(event, RemainingMillis(deadline));
      if (wait == WAIT_TIMEOUT) {
        CancelIoEx(pipe, &overlapped);
        GetOverlappedResult(pipe, &overlapped, &written, TRUE);
        return absl::DeadlineExceededError("Manager write timed out");
      }
      if (wait != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &overlapped);
        GetOverlappedResult(pipe, &overlapped, &written, TRUE);
        return a11::internal::WindowsError("Wait for manager write");
      }
      if (!GetOverlappedResult(pipe, &overlapped, &written, FALSE)) {
        const DWORD io_error = GetLastError();
        if (io_error == ERROR_BROKEN_PIPE || io_error == ERROR_NO_DATA) {
          return absl::UnavailableError("Manager disconnected");
        }
        return a11::internal::WindowsError("Complete manager write", io_error);
      }
    }
    if (written == 0) {
      return absl::UnavailableError("Manager disconnected");
    }
    bytes.remove_prefix(written);
  }
  return absl::OkStatus();
}

absl::StatusOr<char> ReadByteOverlapped(HANDLE pipe, HANDLE event,
                                        absl::Time deadline) {
  ResetEvent(event);
  OVERLAPPED overlapped{};
  overlapped.hEvent = event;
  char byte = 0;
  DWORD read = 0;
  const BOOL ok = ReadFile(pipe, &byte, 1, &read, &overlapped);
  if (!ok) {
    const DWORD error = GetLastError();
    if (error != ERROR_IO_PENDING) {
      if (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF) {
        return absl::UnavailableError("Manager disconnected");
      }
      return a11::internal::WindowsError("Read shared memory manager pipe",
                                         error);
    }
    const DWORD wait = WaitForSingleObject(event, RemainingMillis(deadline));
    if (wait == WAIT_TIMEOUT) {
      CancelIoEx(pipe, &overlapped);
      GetOverlappedResult(pipe, &overlapped, &read, TRUE);
      return absl::DeadlineExceededError("Manager read timed out");
    }
    if (wait != WAIT_OBJECT_0) {
      CancelIoEx(pipe, &overlapped);
      GetOverlappedResult(pipe, &overlapped, &read, TRUE);
      return a11::internal::WindowsError("Wait for manager read");
    }
    if (!GetOverlappedResult(pipe, &overlapped, &read, FALSE)) {
      const DWORD io_error = GetLastError();
      if (io_error == ERROR_BROKEN_PIPE || io_error == ERROR_HANDLE_EOF) {
        return absl::UnavailableError("Manager disconnected");
      }
      return a11::internal::WindowsError("Complete manager read", io_error);
    }
  }
  if (read == 0) {
    return absl::UnavailableError("Manager disconnected");
  }
  return byte;
}

absl::StatusOr<std::wstring> ResolveClientPipeName(
    std::string_view endpoint, PSID absl_nonnull expected_owner) {
  if (endpoint.empty() || absl::StrContains(endpoint, '\0')) {
    return absl::InvalidArgumentError("Invalid manager endpoint");
  }
  if (absl::StartsWith(endpoint, kPipePrefix)) {
    if (!IsValidPipeEndpoint(endpoint)) {
      return absl::InvalidArgumentError("Invalid manager pipe endpoint");
    }
    return internal::ToWindowsPath(endpoint);
  }
  ABSL_ASSIGN_OR_RETURN(std::wstring path, internal::ToWindowsPath(endpoint));
  UniqueHandle file(CreateFileW(
      path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!file.valid()) {
    return a11::internal::WindowsError("Open manager endpoint");
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(file.get(), &info)) {
    return a11::internal::WindowsError("Stat manager endpoint");
  }
  if ((info.dwFileAttributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
      info.nFileSizeHigh != 0 || info.nFileSizeLow == 0 ||
      info.nFileSizeLow > 256) {
    return absl::PermissionDeniedError("Invalid manager endpoint file");
  }
  ABSL_RETURN_IF_ERROR(VerifyObjectOwner(
      file.get(), SE_FILE_OBJECT, expected_owner, "Manager endpoint file"));
  std::string pipe_utf8(info.nFileSizeLow, '\0');
  DWORD read = 0;
  if (!ReadFile(file.get(), pipe_utf8.data(), info.nFileSizeLow, &read,
                nullptr) ||
      read != info.nFileSizeLow) {
    return a11::internal::WindowsError("Read manager endpoint");
  }
  while (!pipe_utf8.empty() &&
         (pipe_utf8.back() == '\n' || pipe_utf8.back() == '\r')) {
    pipe_utf8.pop_back();
  }
  if (!absl::StartsWith(pipe_utf8, kManagedPipePrefix) ||
      !IsValidPipeEndpoint(pipe_utf8)) {
    return absl::DataLossError("Corrupt manager endpoint file");
  }
  return internal::ToWindowsPath(pipe_utf8);
}

struct RegionInfo {
  UniqueHandle section;
  size_t size = 0;
  Offset allocation = 0;
  size_t leases = 0;
};

struct Session {
  std::uint64_t id = 0;
  UniqueHandle pipe;
  UniqueHandle write_event;
  OVERLAPPED read_overlapped{};
  std::array<char, 256> read_buffer{};
  bool read_pending = false;
  bool closing = false;
  std::string pending;
  absl::flat_hash_map<std::string, size_t> leases;
};

struct AcceptSlot {
  std::uint64_t id = 0;
  UniqueHandle pipe;
  OVERLAPPED overlapped{};
  bool pending = false;
};

struct Server {
  explicit Server(internal::CreationSecurity* absl_nonnull security)
      : owner_security(security) {}

  UniqueHandle iocp;
  internal::CreationSecurity* absl_nonnull owner_security;
  UserSid self_sid;
  std::wstring pipe_name;
  std::wstring rendezvous_file;
  AcceptSlot accept;
  std::uint64_t next_id = kFirstClientKey;
  absl::flat_hash_map<std::uint64_t, std::unique_ptr<Session>> clients;
  absl::flat_hash_map<std::string, RegionInfo> regions;
  Offset bytes = 0;
  Offset page_size = 4096;

  ~Server() {
    if (accept.pipe.valid()) {
      if (accept.pending) {
        CancelIoEx(accept.pipe.get(), &accept.overlapped);
      }
      accept.pipe.Reset();
    }
    for (auto& [id, client] : clients) {
      (void)id;
      if (client->pipe.valid()) {
        if (client->read_pending) {
          CancelIoEx(client->pipe.get(), &client->read_overlapped);
        }
        DisconnectNamedPipe(client->pipe.get());
        client->pipe.Reset();
      }
    }
    // Drain cancelled IOCP packets before releasing OVERLAPPED storage.
    if (iocp.valid()) {
      while (accept.pending || HasPendingReads()) {
        DWORD transferred = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED completed = nullptr;
        GetQueuedCompletionStatus(iocp.get(), &transferred, &key, &completed,
                                  INFINITE);
        if (completed == &accept.overlapped) {
          accept.pending = false;
        } else if (key >= kFirstClientKey) {
          const auto found = clients.find(key);
          if (found != clients.end() &&
              completed == &found->second->read_overlapped) {
            found->second->read_pending = false;
          }
        }
      }
    }
    clients.clear();
    regions.clear();
    if (!rendezvous_file.empty()) {
      DeleteFileW(rendezvous_file.c_str());
    }
  }

  [[nodiscard]] bool HasPendingReads() const {
    return std::ranges::any_of(
        clients, [](const auto& entry) { return entry.second->read_pending; });
  }

  [[nodiscard]] size_t ActiveClientCount() const {
    size_t count = 0;
    for (const auto& [id, client] : clients) {
      (void)id;
      if (!client->closing) {
        ++count;
      }
    }
    return count;
  }

  void Drop(const std::string& name, size_t count) {
    const auto region = regions.find(name);
    if (region == regions.end()) {
      return;
    }
    region->second.leases -= count;
    if (region->second.leases == 0) {
      // Closing the manager's handle removes the name from Local\ while
      // leaving existing MapViewOfFile mappings valid until unmapped.
      bytes -= region->second.allocation;
      regions.erase(region);
    }
  }

  void ReleaseClientLeases(Session* absl_nonnull client) {
    for (const auto& [name, count] : client->leases) {
      Drop(name, count);
    }
    client->leases.clear();
  }

  void BeginDisconnect(std::uint64_t id) {
    const auto found = clients.find(id);
    if (found == clients.end()) {
      return;
    }
    Session& client = *found->second;
    client.closing = true;
    ReleaseClientLeases(&client);
    if (client.pipe.valid()) {
      if (client.read_pending) {
        CancelIoEx(client.pipe.get(), &client.read_overlapped);
      }
      DisconnectNamedPipe(client.pipe.get());
      client.pipe.Reset();
    }
    if (!client.read_pending) {
      clients.erase(found);
    }
  }

  absl::Status StartAccept(bool first_instance) {
    DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
    if (first_instance) {
      open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    }
    UniqueHandle pipe(CreateNamedPipeW(
        pipe_name.c_str(), open_mode,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, owner_security->get()));
    if (!pipe.valid()) {
      return a11::internal::WindowsError("Create shared memory manager pipe");
    }
    const std::uint64_t id = next_id++;
    if (CreateIoCompletionPort(pipe.get(), iocp.get(),
                               static_cast<ULONG_PTR>(id), 0) == nullptr) {
      return a11::internal::WindowsError(
          "Associate manager pipe with completion port");
    }
    accept.id = id;
    accept.pipe = std::move(pipe);
    accept.overlapped = OVERLAPPED{};
    accept.pending = true;
    const BOOL connected =
        ConnectNamedPipe(accept.pipe.get(), &accept.overlapped);
    if (connected) {
      return absl::OkStatus();
    }
    const DWORD error = GetLastError();
    if (error == ERROR_IO_PENDING) {
      return absl::OkStatus();
    }
    if (error == ERROR_PIPE_CONNECTED) {
      if (!PostQueuedCompletionStatus(iocp.get(), 0, static_cast<ULONG_PTR>(id),
                                      &accept.overlapped)) {
        accept.pending = false;
        return a11::internal::WindowsError("Post connected pipe completion");
      }
      return absl::OkStatus();
    }
    accept.pending = false;
    accept.pipe.Reset();
    return a11::internal::WindowsError("Listen on shared memory manager pipe",
                                       error);
  }

  static bool ArmRead(Session* absl_nonnull client) {
    client->read_overlapped = OVERLAPPED{};
    client->read_pending = true;
    const BOOL ok = ReadFile(client->pipe.get(), client->read_buffer.data(),
                             static_cast<DWORD>(client->read_buffer.size()),
                             nullptr, &client->read_overlapped);
    if (ok) {
      return true;
    }
    const DWORD error = GetLastError();
    if (error == ERROR_IO_PENDING) {
      return true;
    }
    client->read_pending = false;
    return false;
  }

  absl::StatusOr<std::string> Request(
      Session* absl_nonnull client, std::string_view request,
      const SharedMemoryManagerOptions& options) {
    const size_t space = request.find(' ');
    if (space == std::string_view::npos) {
      return absl::InvalidArgumentError("Malformed request");
    }
    const std::string_view command = request.substr(0, space);
    const std::string argument(request.substr(space + 1));
    if (command == "CREATE") {
      Offset length = 0;
      if (!absl::SimpleAtoi(argument, &length) || length == 0 ||
          length > static_cast<Offset>(INT64_MAX) ||
          length > std::numeric_limits<size_t>::max()) {
        return absl::InvalidArgumentError("Invalid region size");
      }
      const Offset padding = (page_size - length % page_size) % page_size;
      if (padding > std::numeric_limits<Offset>::max() - length) {
        return absl::OutOfRangeError("Shared memory allocation overflow");
      }
      const Offset allocation = length + padding;
      if (regions.size() >= options.max_regions || bytes > options.max_bytes ||
          allocation > options.max_bytes - bytes) {
        return absl::ResourceExhaustedError("Manager region budget exhausted");
      }
      ABSL_ASSIGN_OR_RETURN(std::string suffix, RandomHex(12));
      std::string name = absl::StrCat("/a11-", suffix);
      const std::wstring section_name = SectionNameFromRegion(name);
      UniqueHandle section(
          CreateFileMappingW(INVALID_HANDLE_VALUE, owner_security->get(),
                             PAGE_READWRITE, static_cast<DWORD>(length >> 32U),
                             static_cast<DWORD>(length), section_name.c_str()));
      if (!section.valid()) {
        return a11::internal::WindowsError("Create managed shared memory");
      }
      if (GetLastError() == ERROR_ALREADY_EXISTS) {
        return absl::AlreadyExistsError("Managed shared memory name collision");
      }
      regions.emplace(name, RegionInfo{.section = std::move(section),
                                       .size = static_cast<size_t>(length),
                                       .allocation = allocation,
                                       .leases = 1});
      client->leases[name] = 1;
      bytes += allocation;
      return absl::StrCat("OK ", name, " ", length, "\n");
    }
    const auto region = regions.find(argument);
    if (region == regions.end()) {
      return absl::NotFoundError("Unknown managed region");
    }
    if (command == "ATTACH") {
      if (region->second.leases == std::numeric_limits<size_t>::max()) {
        return absl::ResourceExhaustedError("Lease count overflow");
      }
      ++region->second.leases;
      ++client->leases[argument];
      return absl::StrCat("OK ", argument, " ", region->second.size, "\n");
    }
    if (command == "DROP") {
      const auto lease = client->leases.find(argument);
      if (lease == client->leases.end()) {
        return absl::PermissionDeniedError("Client does not own this lease");
      }
      if (--lease->second == 0) {
        client->leases.erase(lease);
      }
      Drop(argument, 1);
      return std::string("OK\n");
    }
    return absl::InvalidArgumentError("Unknown manager command");
  }
};

}  // namespace

struct SharedMemoryClient::Impl {
  UniqueHandle pipe;
  UniqueHandle io_event;
  UserSid self_sid;
  absl::Duration timeout = absl::Seconds(5);
  thread::Mutex mu;

  absl::StatusOr<std::string> Exchange(std::string_view request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (!pipe.valid()) {
      return absl::UnavailableError("Manager connection is closed");
    }
    const absl::Time deadline = absl::Now() + timeout;
    std::string outgoing(request);
    outgoing.push_back('\n');
    absl::Status sent =
        WriteAllOverlapped(pipe.get(), io_event.get(), outgoing, deadline);
    if (!sent.ok()) {
      pipe.Reset();
      return sent;
    }
    std::string response;
    while (response.size() < 128) {
      absl::StatusOr<char> byte =
          ReadByteOverlapped(pipe.get(), io_event.get(), deadline);
      if (!byte.ok()) {
        pipe.Reset();
        return byte.status();
      }
      if (*byte == '\n') {
        if (response.starts_with("ERR ")) {
          int code = 0;
          if (!absl::SimpleAtoi(std::string_view(response).substr(4), &code) ||
              code <= 0 || code > 16) {
            return absl::DataLossError("Invalid manager error");
          }
          return absl::Status(static_cast<absl::StatusCode>(code),
                              "Shared memory manager rejected request");
        }
        return response;
      }
      response.push_back(*byte);
    }
    pipe.Reset();
    return absl::DataLossError("Oversized manager response");
  }
};

struct ManagedRegion::State {
  std::shared_ptr<SharedMemoryClient> client;
  std::string name;
  char* absl_nullable data = nullptr;
  size_t size = 0;

  ~State() {
    if (data != nullptr) {
      UnmapViewOfFile(data);
    }
    client->Release(name);
  }
};

MutableBytes ManagedRegion::bytes() const {
  return state_ ? MutableBytes(state_->data, state_->size) : MutableBytes{};
}

std::string_view ManagedRegion::name() const {
  return state_ ? std::string_view(state_->name) : std::string_view{};
}

SharedMemoryClient::SharedMemoryClient(std::string_view endpoint,
                                       absl::Duration timeout)
    : pending_(PendingConnect{.endpoint = endpoint, .timeout = timeout}) {}

SharedMemoryClient::~SharedMemoryClient() = default;

absl::StatusOr<std::shared_ptr<SharedMemoryClient>> SharedMemoryClient::Connect(
    std::string_view endpoint, absl::Duration timeout) {
  return CreateShared(endpoint, timeout);
}

absl::Status SharedMemoryClient::Initialize() {
  const PendingConnect params = *pending_;
  pending_.reset();
  if (params.timeout <= absl::ZeroDuration() ||
      params.timeout > absl::Hours(1)) {
    return absl::InvalidArgumentError(
        "Manager timeout must be positive and at most one hour");
  }
  ABSL_ASSIGN_OR_RETURN(UserSid self_sid, CurrentUserSid());
  ABSL_ASSIGN_OR_RETURN(std::wstring pipe_name,
                        ResolveClientPipeName(params.endpoint, self_sid.sid()));

  const absl::Time deadline = absl::Now() + params.timeout;
  UniqueHandle pipe;
  while (true) {
    pipe.Reset(CreateFileW(
        pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr));
    if (pipe.valid()) {
      break;
    }
    const DWORD error = GetLastError();
    if (error != ERROR_PIPE_BUSY) {
      return a11::internal::WindowsError("Connect shared memory manager",
                                         error);
    }
    const DWORD wait_ms = RemainingMillis(deadline);
    if (wait_ms == 0 || !WaitNamedPipeW(pipe_name.c_str(), wait_ms)) {
      const DWORD wait_error = GetLastError();
      if (wait_ms == 0 || wait_error == ERROR_SEM_TIMEOUT) {
        return absl::DeadlineExceededError(
            "Timed out waiting for shared memory manager");
      }
      return a11::internal::WindowsError("Wait for shared memory manager pipe",
                                         wait_error);
    }
  }
  ABSL_RETURN_IF_ERROR(VerifyObjectOwner(
      pipe.get(), SE_KERNEL_OBJECT, self_sid.sid(), "Shared memory manager"));
  UniqueHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!event.valid()) {
    return a11::internal::WindowsError("Create manager I/O event");
  }
  impl_ = std::make_unique<Impl>();
  impl_->pipe = std::move(pipe);
  impl_->io_event = std::move(event);
  impl_->self_sid = std::move(self_sid);
  impl_->timeout = params.timeout;
  return absl::OkStatus();
}

absl::StatusOr<ManagedRegion> SharedMemoryClient::Create(size_t bytes) {
  return Acquire(absl::StrCat("CREATE ", bytes));
}

absl::StatusOr<ManagedRegion> SharedMemoryClient::Attach(
    std::string_view name) {
  if (!IsValidRegionName(name)) {
    return absl::InvalidArgumentError("Invalid managed region name");
  }
  return Acquire(absl::StrCat("ATTACH ", name));
}

absl::StatusOr<ManagedRegion> SharedMemoryClient::Acquire(
    std::string_view request) {
  auto state = std::make_shared<ManagedRegion::State>();
  state->client = shared_from_this();
  {
    thread::MutexLock lock(&impl_->mu);
    ABSL_ASSIGN_OR_RETURN(std::string response, impl_->Exchange(request));
    if (!response.starts_with("OK ")) {
      return absl::DataLossError("Invalid manager response");
    }
    const size_t space = response.find(' ', 3);
    if (space == std::string::npos ||
        !absl::SimpleAtoi(std::string_view(response).substr(space + 1),
                          &state->size) ||
        state->size == 0) {
      return absl::DataLossError("Invalid managed region size");
    }
    state->name = response.substr(3, space - 3);
  }
  if (!IsValidRegionName(state->name)) {
    return absl::DataLossError("Invalid managed region name");
  }
  const std::wstring section_name = SectionNameFromRegion(state->name);
  UniqueHandle section(
      OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE | READ_CONTROL, FALSE,
                       section_name.c_str()));
  if (!section.valid()) {
    return a11::internal::WindowsError("Open managed shared memory");
  }
  ABSL_RETURN_IF_ERROR(VerifyObjectOwner(section.get(), SE_KERNEL_OBJECT,
                                         impl_->self_sid.sid(),
                                         "Managed shared memory"));
  void* data = MapViewOfFile(section.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0,
                             0, state->size);
  if (data == nullptr) {
    return a11::internal::WindowsError("Map managed shared memory");
  }
  // Closing the client's section handle leaves only the manager's handle
  // keeping the Local\ name alive while the mapped view remains valid.
  section.Reset();
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery(data, &mbi, sizeof(mbi)) == 0 ||
      mbi.RegionSize < state->size) {
    UnmapViewOfFile(data);
    return absl::DataLossError("Managed region size changed");
  }
  state->data = static_cast<char*>(data);
  return ManagedRegion(std::move(state));
}

void SharedMemoryClient::Release(std::string_view name) {
  if (name.empty()) {
    return;
  }
  thread::MutexLock lock(&impl_->mu);
  impl_->Exchange(absl::StrCat("DROP ", name)).IgnoreError();
}

absl::Status RunSharedMemoryManager(const SharedMemoryManagerOptions& options) {
  if (options.max_clients == 0 || options.max_clients > 4096 ||
      options.max_regions == 0 ||
      options.idle_timeout <= absl::ZeroDuration()) {
    return absl::InvalidArgumentError("Invalid shared memory manager limits");
  }
  if (options.endpoint.empty() || absl::StrContains(options.endpoint, '\0')) {
    return absl::InvalidArgumentError("Invalid manager endpoint");
  }

  A11_CREATE_OR_RETURN(auto owner_security,
                       internal::CreationSecurity::Create(0600U));
  Server server(&*owner_security);
  SYSTEM_INFO system_info{};
  GetSystemInfo(&system_info);
  if (system_info.dwPageSize == 0) {
    return absl::InternalError("Shared memory page size unavailable");
  }
  server.page_size = static_cast<Offset>(system_info.dwPageSize);
  ABSL_ASSIGN_OR_RETURN(server.self_sid, CurrentUserSid());
  server.iocp.Reset(
      CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1));
  if (!server.iocp.valid()) {
    return a11::internal::WindowsError("Create manager completion port");
  }

  std::string pipe_utf8;
  std::wstring rendezvous_path;
  if (absl::StartsWith(options.endpoint, kPipePrefix)) {
    if (!IsValidPipeEndpoint(options.endpoint)) {
      return absl::InvalidArgumentError("Invalid manager pipe endpoint");
    }
    pipe_utf8 = options.endpoint;
    ABSL_ASSIGN_OR_RETURN(server.pipe_name, internal::ToWindowsPath(pipe_utf8));
  } else {
    ABSL_ASSIGN_OR_RETURN(rendezvous_path,
                          internal::ToWindowsPath(options.endpoint));
    const std::wstring parent =
        std::filesystem::path(rendezvous_path).parent_path().native();
    if (parent.empty()) {
      return absl::InvalidArgumentError("Invalid manager endpoint directory");
    }
    ABSL_RETURN_IF_ERROR(VerifyPrivateDirectory(parent, server.self_sid.sid()));
    ABSL_ASSIGN_OR_RETURN(std::string suffix, RandomHex(12));
    pipe_utf8 = absl::StrCat(kManagedPipePrefix, suffix);
    ABSL_ASSIGN_OR_RETURN(server.pipe_name, internal::ToWindowsPath(pipe_utf8));
  }

  ABSL_RETURN_IF_ERROR(server.StartAccept(/*first_instance=*/true));

  if (!rendezvous_path.empty()) {
    UniqueHandle file(CreateFileW(
        rendezvous_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
        server.owner_security->get(), CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.valid()) {
      return a11::internal::WindowsError("Create manager endpoint file");
    }
    server.rendezvous_file = rendezvous_path;
    DWORD written = 0;
    if (!WriteFile(file.get(), pipe_utf8.data(),
                   static_cast<DWORD>(pipe_utf8.size()), &written, nullptr) ||
        written != pipe_utf8.size()) {
      return a11::internal::WindowsError("Write manager endpoint file");
    }
  }

  internal::CancellationWake cancellation(
      options.control, [iocp_raw = server.iocp.get()] {
        PostQueuedCompletionStatus(iocp_raw, 0, kWakeKey, nullptr);
      });

  absl::Time idle_since = absl::Now();
  while (true) {
    ABSL_RETURN_IF_ERROR(options.control.Check());
    if (server.ActiveClientCount() == 0 &&
        absl::Now() - idle_since >= options.idle_timeout) {
      return absl::OkStatus();
    }

    DWORD timeout_ms = INFINITE;
    if (server.ActiveClientCount() == 0 &&
        options.idle_timeout != absl::InfiniteDuration()) {
      timeout_ms = RemainingMillis(idle_since + options.idle_timeout);
    }

    DWORD transferred = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED overlapped = nullptr;
    const BOOL ok = GetQueuedCompletionStatus(server.iocp.get(), &transferred,
                                              &key, &overlapped, timeout_ms);
    if (!ok && overlapped == nullptr) {
      const DWORD error = GetLastError();
      if (error == WAIT_TIMEOUT) {
        continue;
      }
      return a11::internal::WindowsError("Wait on manager completion port",
                                         error);
    }

    if (key == kWakeKey) {
      ABSL_RETURN_IF_ERROR(options.control.Check());
      continue;
    }

    if (overlapped == &server.accept.overlapped) {
      server.accept.pending = false;
      const std::uint64_t accepted_id = server.accept.id;
      UniqueHandle connected = std::move(server.accept.pipe);
      const absl::Status next_accept =
          server.StartAccept(/*first_instance=*/false);
      if (!next_accept.ok()) {
        return next_accept;
      }
      if (!ok || !connected.valid()) {
        continue;
      }
      if (server.ActiveClientCount() >= options.max_clients ||
          !SameUserPipeClient(connected.get(), server.self_sid.sid())) {
        DisconnectNamedPipe(connected.get());
        continue;
      }
      auto session = std::make_unique<Session>();
      session->id = accepted_id;
      session->pipe = std::move(connected);
      session->write_event.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      if (!session->write_event.valid()) {
        DisconnectNamedPipe(session->pipe.get());
        continue;
      }
      Session* raw = session.get();
      server.clients.emplace(raw->id, std::move(session));
      if (!Server::ArmRead(raw)) {
        server.BeginDisconnect(raw->id);
      }
      if (server.ActiveClientCount() != 0) {
        idle_since = absl::Now();
      }
      continue;
    }

    Session* absl_nullable client = nullptr;
    if (key >= kFirstClientKey) {
      const auto found = server.clients.find(static_cast<std::uint64_t>(key));
      if (found != server.clients.end() &&
          overlapped == &found->second->read_overlapped) {
        client = found->second.get();
      }
    }
    if (client == nullptr) {
      continue;
    }
    client->read_pending = false;
    if (client->closing) {
      server.clients.erase(client->id);
      continue;
    }
    bool disconnect = !ok || transferred == 0;
    if (!disconnect) {
      client->pending.append(client->read_buffer.data(), transferred);
      if (client->pending.size() > 256) {
        disconnect = true;
      } else {
        size_t newline = 0;
        while ((newline = client->pending.find('\n')) != std::string::npos) {
          const std::string request = client->pending.substr(0, newline);
          client->pending.erase(0, newline + 1);
          absl::StatusOr<std::string> response =
              server.Request(client, request, options);
          const std::string reply =
              response.ok()
                  ? std::move(*response)
                  : absl::StrCat("ERR ",
                                 static_cast<int>(response.status().code()),
                                 "\n");
          const absl::Status sent = WriteAllOverlapped(
              client->pipe.get(), client->write_event.get(), reply,
              absl::Now() + absl::Seconds(1), /*suppress_iocp=*/true);
          if (!sent.ok()) {
            disconnect = true;
            break;
          }
        }
      }
    }
    if (disconnect || !Server::ArmRead(client)) {
      server.BeginDisconnect(client->id);
    }
    if (server.ActiveClientCount() != 0) {
      idle_since = absl::Now();
    }
  }
}

}  // namespace a11::io
