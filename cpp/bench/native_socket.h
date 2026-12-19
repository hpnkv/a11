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

#ifndef A11_BENCH_NATIVE_SOCKET_H_
#define A11_BENCH_NATIVE_SOCKET_H_

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace a11::bench {
#if defined(_WIN32)
using NativeSocket = SOCKET;
using SocketLength = int;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
constexpr int kShutdownBoth = SD_BOTH;
#else
using NativeSocket = int;
using SocketLength = socklen_t;
constexpr NativeSocket kInvalidSocket = -1;
constexpr int kShutdownBoth = SHUT_RDWR;
#endif

class NativeSocketRuntime {
 public:
  NativeSocketRuntime() {
#if defined(_WIN32)
    WSADATA data{};
    ready_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
  }

  ~NativeSocketRuntime() {
#if defined(_WIN32)
    if (ready_) {
      WSACleanup();
    }
#endif
  }

  bool ready() const { return ready_; }

 private:
  bool ready_ = true;
};

inline void SocketClose(NativeSocket socket) {
#if defined(_WIN32)
  closesocket(socket);
#else
  ::close(socket);
#endif
}

inline int SocketOption(NativeSocket socket, int level, int name, int value) {
  return setsockopt(socket, level, name, reinterpret_cast<const char*>(&value),
                    sizeof(value));
}

inline std::int64_t SocketRead(NativeSocket socket, char* bytes, size_t size) {
  return recv(socket, bytes, static_cast<int>(std::min<size_t>(size, INT_MAX)),
              0);
}

inline std::int64_t SocketWrite(NativeSocket socket, const char* bytes,
                                size_t size) {
  return send(socket, bytes, static_cast<int>(std::min<size_t>(size, INT_MAX)),
              0);
}
}  // namespace a11::bench
#endif  // A11_BENCH_NATIVE_SOCKET_H_
