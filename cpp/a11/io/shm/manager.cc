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

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/status/status_macros.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "a11/io/file.h"
#include "a11/io/internal/cancellation_wake.h"
#include "thread/boost_primitives.h"

namespace a11::io {
namespace {
absl::Status Error(std::string_view operation) {
  return absl::ErrnoToStatus(errno, operation);
}

bool SameUser(int fd) {
#if defined(__APPLE__)
  uid_t uid = 0;
  gid_t gid = 0;
  return ::getpeereid(fd, &uid, &gid) == 0 && uid == ::geteuid();
#elif defined(__linux__)
  struct ucred credential{};
  socklen_t length = sizeof(credential);
  return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credential, &length) == 0 &&
         credential.uid == ::geteuid();
#else
  (void)fd;
  return false;
#endif
}

absl::StatusOr<File> Socket() {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return Error("manager socket");
  }
  File socket = File::Adopt(fd, OpenMode::kReadWrite);
  if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
    return Error("socket close-on-exec");
  }
#ifdef SO_NOSIGPIPE
  const int one = 1;
  if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) < 0) {
    return Error("socket SIGPIPE policy");
  }
#endif
  return socket;
}

absl::StatusOr<sockaddr_un> Address(std::string_view path) {
  sockaddr_un address{};
  if (path.empty() || path.size() >= sizeof(address.sun_path) ||
      absl::StrContains(path, '\0')) {
    return absl::InvalidArgumentError("Invalid manager endpoint");
  }
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.data(), path.size());
  return address;
}

ssize_t Send(int fd, const char* absl_nonnull data, size_t size,
             bool nonblocking) {
  int flags = nonblocking ? MSG_DONTWAIT : 0;
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL;
#endif
  ssize_t n;
  do {
    n = ::send(fd, data, size, flags);
  } while (n < 0 && errno == EINTR);
  return n;
}

struct RegionInfo {
  size_t size = 0;
  Offset allocation = 0;
  size_t leases = 0;
};

struct Session {
  File socket;
  std::string pending;
  absl::flat_hash_map<std::string, size_t> leases;
};

struct Server {
  File listener;
  std::string endpoint;
  absl::flat_hash_map<int, Session> clients;
  absl::flat_hash_map<std::string, RegionInfo> regions;
  Offset bytes = 0;

  ~Server() {
    for (const auto& [name, info] : regions) {
      (void)info;
      ::shm_unlink(name.c_str());
    }
    if (!endpoint.empty()) {
      ::unlink(endpoint.c_str());
    }
  }

  void Drop(const std::string& name, size_t count) {
    auto region = regions.find(name);
    if (region == regions.end()) {
      return;
    }
    region->second.leases -= count;
    if (region->second.leases == 0) {
      // Unlink retires the name; existing mappings retain their kernel storage.
      ::shm_unlink(name.c_str());
      bytes -= region->second.allocation;
      regions.erase(region);
    }
  }

  void Disconnect(int fd) {
    auto client = clients.find(fd);
    for (const auto& [name, count] : client->second.leases) {
      Drop(name, count);
    }
    clients.erase(client);
  }

  absl::StatusOr<std::string> Request(
      Session& client, std::string_view request,
      const SharedMemoryManagerOptions& options) {
    const auto space = request.find(' ');
    if (space == std::string_view::npos) {
      return absl::InvalidArgumentError("Malformed request");
    }
    const auto command = request.substr(0, space);
    const std::string argument(request.substr(space + 1));
    if (command == "CREATE") {
      Offset length = 0;
      if (!absl::SimpleAtoi(argument, &length) || length == 0 ||
          length > static_cast<Offset>(std::numeric_limits<off_t>::max()) ||
          length > std::numeric_limits<size_t>::max()) {
        return absl::InvalidArgumentError("Invalid region size");
      }
      const long native_page = ::sysconf(_SC_PAGESIZE);
      if (native_page <= 0) {
        return absl::InternalError("Shared memory page size unavailable");
      }
      const auto page = static_cast<Offset>(native_page);
      const Offset padding = (page - length % page) % page;
      if (padding > std::numeric_limits<Offset>::max() - length) {
        return absl::OutOfRangeError("Shared memory allocation overflow");
      }
      const Offset allocation = length + padding;
      if (regions.size() >= options.max_regions || bytes > options.max_bytes ||
          allocation > options.max_bytes - bytes) {
        return absl::ResourceExhaustedError("Manager region budget exhausted");
      }
      std::array<unsigned char, 12> entropy{};
      if (::getentropy(entropy.data(), entropy.size()) != 0) {
        return Error("region entropy");
      }
      constexpr std::string_view hex = "0123456789abcdef";
      std::string name = "/a11-";
      for (auto c : entropy) {
        name += hex[c >> 4U];
        name += hex[c & 15U];
      }
      const int fd = ::shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
      if (fd < 0) {
        return Error("shm_open create");
      }
      auto owner = File::Adopt(fd, OpenMode::kReadWrite);
      if (::ftruncate(fd, static_cast<off_t>(length)) != 0) {
        auto status = Error("shared memory resize");
        ::shm_unlink(name.c_str());
        return status;
      }
#if defined(__linux__)
      const int allocation_error =
          ::posix_fallocate(fd, 0, static_cast<off_t>(length));
      if (allocation_error != 0) {
        ::shm_unlink(name.c_str());
        return absl::ErrnoToStatus(allocation_error,
                                   "shared memory reservation");
      }
#endif
      regions.emplace(name,
                      RegionInfo{static_cast<size_t>(length), allocation, 1});
      client.leases[name] = 1;
      bytes += allocation;
      return absl::StrCat("OK ", name, " ", length, "\n");
    }
    auto region = regions.find(argument);
    if (region == regions.end()) {
      return absl::NotFoundError("Unknown managed region");
    }
    if (command == "ATTACH") {
      if (region->second.leases == std::numeric_limits<size_t>::max()) {
        return absl::ResourceExhaustedError("Lease count overflow");
      }
      ++region->second.leases;
      ++client.leases[argument];
      return absl::StrCat("OK ", argument, " ", region->second.size, "\n");
    }
    if (command == "DROP") {
      auto lease = client.leases.find(argument);
      if (lease == client.leases.end()) {
        return absl::PermissionDeniedError("Client does not own this lease");
      }
      if (--lease->second == 0) {
        client.leases.erase(lease);
      }
      Drop(argument, 1);
      return std::string("OK\n");
    }
    return absl::InvalidArgumentError("Unknown manager command");
  }
};
}  // namespace

struct SharedMemoryClient::Impl {
  File socket;
  thread::Mutex mu;

  absl::StatusOr<std::string> Exchange(std::string_view request)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (socket.descriptor() < 0) {
      return absl::UnavailableError("Manager connection is closed");
    }
    std::string outgoing(request);
    outgoing += '\n';
    std::string_view bytes(outgoing);
    while (!bytes.empty()) {
      const ssize_t n =
          Send(socket.descriptor(), bytes.data(), bytes.size(), false);
      if (n <= 0) {
        auto status = n == 0 ? absl::UnavailableError("Manager disconnected")
                             : Error("manager send");
        socket.Close().IgnoreError();
        return status;
      }
      bytes.remove_prefix(static_cast<size_t>(n));
    }
    std::string response;
    while (response.size() < 128) {
      char byte = 0;
      ssize_t n;
      do {
        n = ::recv(socket.descriptor(), &byte, 1, 0);
      } while (n < 0 && errno == EINTR);
      if (n <= 0) {
        auto status = n == 0 ? absl::UnavailableError("Manager disconnected")
                             : Error("manager receive");
        socket.Close().IgnoreError();
        return status;
      }
      if (byte == '\n') {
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
      response += byte;
    }
    socket.Close().IgnoreError();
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
      ::munmap(data, size);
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
  ABSL_ASSIGN_OR_RETURN(auto address, Address(params.endpoint));
  ABSL_ASSIGN_OR_RETURN(auto socket, Socket());
  timeval value{};
  const auto micros =
      std::max<std::int64_t>(1, absl::ToInt64Microseconds(params.timeout));
  value.tv_sec = static_cast<decltype(value.tv_sec)>(micros / 1000000);
  value.tv_usec = static_cast<decltype(value.tv_usec)>(micros % 1000000);
  if (::setsockopt(socket.descriptor(), SOL_SOCKET, SO_RCVTIMEO, &value,
                   sizeof(value)) < 0 ||
      ::setsockopt(socket.descriptor(), SOL_SOCKET, SO_SNDTIMEO, &value,
                   sizeof(value)) < 0) {
    return Error("manager timeout");
  }
  if (::connect(socket.descriptor(),
                reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) < 0) {
    return Error("manager connect");
  }
  if (!SameUser(socket.descriptor())) {
    return absl::PermissionDeniedError("Manager peer has a different user");
  }
  impl_ = std::make_unique<Impl>();
  impl_->socket = std::move(socket);
  return absl::OkStatus();
}

absl::StatusOr<ManagedRegion> SharedMemoryClient::Create(size_t bytes) {
  return Acquire(absl::StrCat("CREATE ", bytes));
}

absl::StatusOr<ManagedRegion> SharedMemoryClient::Attach(
    std::string_view name) {
  if (!name.starts_with("/a11-") || name.size() != 29 ||
      name.find_first_not_of("0123456789abcdef", 5) != std::string_view::npos) {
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
    ABSL_ASSIGN_OR_RETURN(auto response, impl_->Exchange(request));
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
  const int fd = ::shm_open(state->name.c_str(), O_RDWR, 0);
  if (fd < 0) {
    return Error("shm_open attach");
  }
  auto owner = File::Adopt(fd, OpenMode::kReadWrite);
  struct stat info{};
  if (::fstat(fd, &info) < 0) {
    return Error("shared region stat");
  }
  if (info.st_size < 0 || static_cast<Offset>(info.st_size) < state->size ||
      info.st_uid != ::geteuid()) {
    return absl::DataLossError("Managed region size or owner changed");
  }
  void* data =
      ::mmap(nullptr, state->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    return Error("managed region mmap");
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
  ABSL_ASSIGN_OR_RETURN(auto address, Address(options.endpoint));
  const auto parent =
      std::filesystem::path(options.endpoint).parent_path().string();
  struct stat directory{};
  if (::lstat(parent.c_str(), &directory) < 0) {
    return Error("manager directory stat");
  }
  if (!S_ISDIR(directory.st_mode) || directory.st_uid != ::geteuid() ||
      (directory.st_mode & 0077) != 0) {
    return absl::PermissionDeniedError(
        "Manager requires an owner-only directory");
  }
  Server server;
  ABSL_ASSIGN_OR_RETURN(server.listener, Socket());
  if (::bind(server.listener.descriptor(),
             reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) < 0) {
    return Error("manager bind");
  }
  server.endpoint = options.endpoint;
  if (::chmod(options.endpoint.c_str(), 0600) < 0 ||
      ::listen(server.listener.descriptor(), 32) < 0 ||
      ::fcntl(server.listener.descriptor(), F_SETFL, O_NONBLOCK) < 0) {
    return Error("manager listen");
  }
  int wake[2];
  if (::pipe(wake) != 0) {
    return Error("manager wake pipe");
  }
  auto wake_reader = File::Adopt(wake[0], OpenMode::kRead);
  auto wake_writer = File::Adopt(wake[1], OpenMode::kReadWrite);
  for (int fd : wake) {
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
      return Error("manager wake pipe flags");
    }
  }
  internal::CancellationWake cancellation(options.control, [&] {
    const char byte = 1;
    ssize_t written;
    do {
      written = ::write(wake_writer.descriptor(), &byte, 1);
    } while (written < 0 && errno == EINTR);
  });
  auto idle_since = absl::Now();
  while (true) {
    ABSL_RETURN_IF_ERROR(options.control.Check());
    if (server.clients.empty() &&
        absl::Now() - idle_since >= options.idle_timeout) {
      return absl::OkStatus();
    }
    std::vector<pollfd> descriptors{{server.listener.descriptor(), POLLIN, 0},
                                    {wake_reader.descriptor(), POLLIN, 0}};
    for (const auto& [fd, client] : server.clients) {
      (void)client;
      descriptors.push_back({fd, POLLIN, 0});
    }
    int timeout = -1;
    if (server.clients.empty() &&
        options.idle_timeout != absl::InfiniteDuration()) {
      const auto remaining = options.idle_timeout - (absl::Now() - idle_since);
      timeout = static_cast<int>(
          std::clamp<std::int64_t>(absl::ToInt64Milliseconds(absl::Ceil(
                                       remaining, absl::Milliseconds(1))),
                                   0, INT_MAX));
    }
    int ready;
    do {
      ready = ::poll(descriptors.data(),
                     static_cast<nfds_t>(descriptors.size()), timeout);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) {
      return Error("manager poll");
    }
    if (descriptors[1].revents != 0) {
      ABSL_RETURN_IF_ERROR(options.control.Check());
    }
    if ((descriptors[0].revents & POLLIN) != 0) {
      const int fd = ::accept(server.listener.descriptor(), nullptr, nullptr);
      if (fd >= 0) {
        auto socket = File::Adopt(fd, OpenMode::kReadWrite);
        if (server.clients.size() < options.max_clients && SameUser(fd) &&
            ::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
            ::fcntl(fd, F_SETFL, O_NONBLOCK) == 0) {
#ifdef SO_NOSIGPIPE
          const int one = 1;
          ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
          server.clients.emplace(fd, Session{std::move(socket), {}, {}});
        }
      } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        return Error("manager accept");
      }
    }
    for (size_t i = 2; i < descriptors.size(); ++i) {
      const int fd = descriptors[i].fd;
      if (descriptors[i].revents == 0) {
        continue;
      }
      auto& client = server.clients.find(fd)->second;
      std::array<char, 256> incoming{};
      const ssize_t n = ::recv(fd, incoming.data(), incoming.size(), 0);
      bool disconnect = n == 0 || (n < 0 && errno != EAGAIN &&
                                   errno != EWOULDBLOCK && errno != EINTR);
      if (n > 0) {
        client.pending.append(incoming.data(), static_cast<size_t>(n));
        if (client.pending.size() > 256) {
          disconnect = true;
        } else {
          size_t newline;
          while ((newline = client.pending.find('\n')) != std::string::npos) {
            const std::string request = client.pending.substr(0, newline);
            client.pending.erase(0, newline + 1);
            auto response = server.Request(client, request, options);
            const std::string reply =
                response.ok()
                    ? std::move(*response)
                    : absl::StrCat("ERR ",
                                   static_cast<int>(response.status().code()),
                                   "\n");
            if (Send(fd, reply.data(), reply.size(), true) !=
                static_cast<ssize_t>(reply.size())) {
              disconnect = true;
              break;
            }
          }
        }
      }
      if ((descriptors[i].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        disconnect = true;
      }
      if (disconnect) {
        server.Disconnect(fd);
      }
    }
    if (!server.clients.empty()) {
      idle_since = absl::Now();
    }
  }
}
}  // namespace a11::io
