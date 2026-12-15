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

#include <memory>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/time/clock.h>
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "a11/net/http2.h"
#include "a11/uv/loop.h"

namespace a11::net {
namespace {

class HttpConnectCleanupTest : public testing::Test {
 protected:
  void SetUp() override {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd_, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)),
              0);
    socklen_t length = sizeof(address);
    ASSERT_EQ(getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length),
              0);
    port_ = ntohs(address.sin_port);
  }

  void TearDown() override {
    if (fd_ >= 0) {
      close(fd_);
    }
  }

  static size_t TcpHandles() {
    auto count = uv::RunOnUv<size_t>([]() -> absl::StatusOr<size_t> {
      size_t result = 0;
      uv_walk(
          uv::UvExecutor::Instance().loop()->raw(),
          [](uv_handle_t* handle, void* value) {
            if (handle->type == UV_TCP && !uv_is_closing(handle)) {
              ++*static_cast<size_t*>(value);
            }
          },
          &result);
      return result;
    });
    EXPECT_TRUE(count.ok()) << count.status();
    return count.ok() ? *count : 0;
  }

  int fd_ = -1;
  std::uint16_t port_ = 0;
};

TEST_F(HttpConnectCleanupTest, RepeatedRefusalsCloseEveryTcpHandle) {
  // Release a locally allocated port. A bound non-listening socket can leave
  // SYNs unanswered on macOS instead of refusing the connection.
  ASSERT_EQ(close(fd_), 0);
  fd_ = -1;
  const size_t before = TcpHandles();
  for (int index = 0; index < 32; ++index) {
    auto result = Http2Client::Connect("127.0.0.1", port_)
                      .Await(absl::Now() + absl::Seconds(3));
    EXPECT_EQ(result.status().code(), absl::StatusCode::kUnavailable);
    EXPECT_EQ(TcpHandles(), before);
  }
}

TEST_F(HttpConnectCleanupTest,
       SuccessfulResultDoesNotCycleThroughConnectCallback) {
  const size_t before = TcpHandles();
  auto server = Http2Server::Create(
      "127.0.0.1", 0,
      [](const HttpRequest&,
         const std::shared_ptr<Http2ResponseWriter>& response) {
        const auto status = response->SendResponse(204, {}, {});
        return status.ok() ? a11::ReadyTask() : a11::FailedTask(status);
      });
  ASSERT_TRUE(server.ok()) << server.status();
  std::weak_ptr<Http2Client> weak;
  {
    auto result = Http2Client::Connect("127.0.0.1", (*server)->port())
                      .Await(absl::Now() + absl::Seconds(3));
    ASSERT_TRUE(result.ok()) << result.status();
    weak = *result;
  }
  ASSERT_TRUE(uv::RunStatusOnUv([] { return absl::OkStatus(); }).ok());
  EXPECT_TRUE(weak.expired());
  EXPECT_TRUE((*server)->Stop().ok());
  EXPECT_EQ(TcpHandles(), before);
}

TEST_F(HttpConnectCleanupTest, CancelBeforeResolutionDoesNotLeaveAConnection) {
  const size_t before = TcpHandles();
  for (int index = 0; index < 32; ++index) {
    auto attempt = Http2Client::Connect("127.0.0.1", port_);
    EXPECT_TRUE(attempt.Cancel().ok());
    auto result = attempt.Await(absl::Now() + absl::Seconds(3));
    EXPECT_TRUE(absl::IsCancelled(result.status()) ||
                absl::IsUnavailable(result.status()))
        << result.status();
    EXPECT_EQ(TcpHandles(), before);
  }
}

TEST_F(HttpConnectCleanupTest,
       ConcurrentRefusalsAndCancellationReleaseHandles) {
  ASSERT_EQ(close(fd_), 0);
  fd_ = -1;
  const size_t before = TcpHandles();
  std::vector<a11::Future<std::shared_ptr<Http2Client>>> attempts;
  for (int index = 0; index < 32; ++index) {
    attempts.push_back(Http2Client::Connect("127.0.0.1", port_));
    if (index % 2 == 0) {
      EXPECT_TRUE(attempts.back().Cancel().ok());
    }
  }
  for (const auto& attempt : attempts) {
    const auto status = attempt.Await(absl::Now() + absl::Seconds(3)).status();
    EXPECT_TRUE(absl::IsCancelled(status) || absl::IsUnavailable(status))
        << status;
  }
  EXPECT_EQ(TcpHandles(), before);
}

TEST_F(HttpConnectCleanupTest, CancelStalledTlsHandshakeClosesConnectedHandle) {
  ASSERT_EQ(listen(fd_, 8), 0);
  const size_t before = TcpHandles();
  Http2Options options;
  options.tls.enabled = true;
  options.tls.verify_peer = false;
  auto attempt = Http2Client::Connect("127.0.0.1", port_, options);
  pollfd ready{fd_, POLLIN, 0};
  ASSERT_EQ(poll(&ready, 1, 3000), 1);
  const int accepted = accept(fd_, nullptr, nullptr);
  ASSERT_GE(accepted, 0);
  const absl::Cleanup release = [accepted] {
    close(accepted);
  };
  ASSERT_TRUE(attempt.Cancel().ok());
  EXPECT_EQ(attempt.Await(absl::Now() + absl::Seconds(3)).status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_EQ(TcpHandles(), before);
}

TEST_F(HttpConnectCleanupTest, DeadlineClosesStalledTlsHandshake) {
  ASSERT_EQ(listen(fd_, 8), 0);
  const size_t before = TcpHandles();
  Http2Options options;
  options.tls.enabled = true;
  options.tls.verify_peer = false;
  options.deadline = absl::Now() + absl::Milliseconds(100);
  auto attempt = Http2Client::Connect("127.0.0.1", port_, options);
  pollfd ready{fd_, POLLIN, 0};
  ASSERT_EQ(poll(&ready, 1, 3000), 1);
  const int accepted = accept(fd_, nullptr, nullptr);
  ASSERT_GE(accepted, 0);
  const absl::Cleanup release = [accepted] {
    close(accepted);
  };
  EXPECT_EQ(attempt.Await(absl::Now() + absl::Seconds(3)).status().code(),
            absl::StatusCode::kDeadlineExceeded);
  EXPECT_EQ(TcpHandles(), before);
}

}  // namespace
}  // namespace a11::net
