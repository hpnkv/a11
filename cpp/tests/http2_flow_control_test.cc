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

#include "a11/net/http2.h"

#ifndef _WIN32
#include <array>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <absl/status/status_macros.h>
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

namespace a11::net {
namespace {
uint32_t Load32(std::string_view value) {
  uint32_t result = 0;
  for (char byte : value) {
    result = (result << 8) | static_cast<unsigned char>(byte);
  }
  return result;
}

struct Frame {
  uint8_t type;
  uint8_t flags;
  uint32_t stream;
  std::string bytes;
};

class SettingsPeer {
 public:
  SettingsPeer() = default;
  SettingsPeer(const SettingsPeer&) = delete;
  SettingsPeer& operator=(const SettingsPeer&) = delete;

  ~SettingsPeer() {
    if (socket_ >= 0) {
      close(socket_);
    }
  }

  absl::Status Connect(uint16_t port) {
    socket_ = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_ < 0) {
      return absl::ErrnoToStatus(errno, "Create settings socket");
    }
    timeval timeout{2, 0};
    if (setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                   sizeof(timeout))) {
      return absl::ErrnoToStatus(errno, "Configure settings socket");
    }
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    if (setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
                   sizeof(enabled))) {
      return absl::ErrnoToStatus(errno, "Configure settings socket signals");
    }
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(socket_, reinterpret_cast<sockaddr*>(&address),
                sizeof(address))) {
      return absl::ErrnoToStatus(errno, "Connect settings peer");
    }
    constexpr std::string_view kPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    std::string request(kPreface);
    request.append(9, '\0');
    request[kPreface.size() + 3] = 4;
    std::string_view remaining = request;
    while (!remaining.empty()) {
#ifdef MSG_NOSIGNAL
      const auto sent =
          send(socket_, remaining.data(), remaining.size(), MSG_NOSIGNAL);
#else
      const auto sent = send(socket_, remaining.data(), remaining.size(), 0);
#endif
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent <= 0) {
        return absl::UnavailableError("Settings peer could not send preface");
      }
      remaining.remove_prefix(static_cast<size_t>(sent));
    }
    return absl::OkStatus();
  }

  absl::StatusOr<Frame> Next() {
    std::array<char, 9> header{};
    ABSL_RETURN_IF_ERROR(ReadExact(header));
    const auto length = Load32({header.data(), 3});
    if (length > 4096) {
      return absl::DataLossError("Unexpected settings frame length");
    }
    Frame frame{static_cast<uint8_t>(header[3]),
                static_cast<uint8_t>(header[4]),
                Load32({header.data() + 5, 4}) & 0x7fffffffU,
                std::string(length, '\0')};
    ABSL_RETURN_IF_ERROR(ReadExact(std::span(frame.bytes)));
    return frame;
  }

 private:
  absl::Status ReadExact(std::span<char> out) const {
    while (!out.empty()) {
      const auto received = recv(socket_, out.data(), out.size(), 0);
      if (received < 0 && errno == EINTR) {
        continue;
      }
      if (received <= 0) {
        return absl::UnavailableError(
            "Settings peer did not receive a complete frame");
      }
      out = out.subspan(static_cast<size_t>(received));
    }
    return absl::OkStatus();
  }

  int socket_ = -1;
};

TEST(Http2FlowControlTest, ServerCreditUsesConfiguredRequestBudget) {
  for (size_t request_budget : {64U * 1048576, 256U * 1024}) {
    SCOPED_TRACE(request_budget);
    Http2Options options;
    options.max_buffered_request_bytes = request_budget;
    options.max_buffered_response_bytes = 1048576;
    auto server = Http2Server::Create(
        "127.0.0.1", 0,
        [](const HttpRequest&, const std::shared_ptr<Http2ResponseWriter>&) {
          return a11::FailedTask(
              absl::InternalError("Settings peer sent a request"));
        },
        options);
    ASSERT_TRUE(server.ok()) << server.status();
    SettingsPeer peer;
    ASSERT_TRUE(peer.Connect((*server)->port()).ok());
    uint32_t stream_window = 0;
    uint32_t connection_window = 65535;
    bool settings = false;
    for (int frame_index = 0;
         frame_index < 8 && !(settings && connection_window > 65535);
         ++frame_index) {
      auto frame = peer.Next();
      ASSERT_TRUE(frame.ok()) << frame.status();
      if (frame->type == 4 && frame->flags == 0 && frame->stream == 0) {
        ASSERT_EQ(frame->bytes.size() % 6, 0);
        for (size_t i = 0; i < frame->bytes.size(); i += 6) {
          if (Load32(std::string_view(frame->bytes).substr(i, 2)) == 4) {
            stream_window =
                Load32(std::string_view(frame->bytes).substr(i + 2, 4));
            settings = true;
          }
        }
      } else if (frame->type == 8 && frame->stream == 0) {
        ASSERT_EQ(frame->bytes.size(), 4);
        connection_window += Load32(frame->bytes) & 0x7fffffffU;
      }
    }
    EXPECT_TRUE(settings);
    EXPECT_EQ(stream_window, request_budget);
    EXPECT_GE(connection_window, request_budget);
    EXPECT_TRUE((*server)->Stop().ok());
  }
}
}  // namespace
}  // namespace a11::net
#endif  // !_WIN32
