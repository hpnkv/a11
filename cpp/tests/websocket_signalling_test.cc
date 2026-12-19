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

#include "a11/net/websocket_signalling.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/future.h"
#include "a11/net/http2.h"
#include "a11/net/signalling.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

TEST(WebSocketSignallingTest, BridgesNetworkClientToProgrammaticService) {
  auto service = SignallingService::Create();
  WebSocketSignallingServerOptions options;
  options.bind_address = "127.0.0.1";
  options.port = 0;
  auto server = WebSocketSignallingServer::Create(service, options);
  ASSERT_TRUE(server.ok()) << server.status();
  ASSERT_NE((*server)->port(), 0);
  auto delivered = std::make_shared<a11::Promise<SignallingMessage>>();
  auto receiver =
      service->Connect("receiver", [delivered](SignallingMessage message) {
        (void)delivered->SetValue(std::move(message));
        return a11::ReadyTask();
      });
  ASSERT_TRUE(receiver.ok()) << receiver.status();

  auto client =
      WebSocketSignallingClient::Connect(
          "ws://127.0.0.1:" + std::to_string((*server)->port()), "client")
          .Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(client.ok()) << client.status() << " port=" << (*server)->port();
  ASSERT_TRUE(
      (*client)
          ->Send(SignallingMessage{
              .type = SignallingMessageType::kCandidate,
              .recipient = "receiver",
              .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
              .mid = "0"})
          .ok());
  auto message = delivered->future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(message.ok()) << message.status();
  EXPECT_EQ(message->sender, "client");
  EXPECT_EQ(message->recipient, "receiver");
  EXPECT_EQ(message->mid, "0");
  EXPECT_TRUE((*client)->Close().ok());
  EXPECT_TRUE((*server)->Stop().ok());
}

TEST(WebSocketSignallingTest, RetainsTrafficUntilTheCallbackIsInstalled) {
  auto service = SignallingService::Create();
  auto server = WebSocketSignallingServer::Create(service);
  ASSERT_TRUE(server.ok()) << server.status();
  auto client =
      WebSocketSignallingClient::Connect(
          "ws://127.0.0.1:" + std::to_string((*server)->port()), "late")
          .Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(client.ok()) << client.status();
  const absl::Cleanup close = [&] {
    (*client)->Close().IgnoreError();
    (*server)->Stop().IgnoreError();
  };
  for (int index = 0; index < 2; ++index) {
    ASSERT_TRUE(
        service
            ->Deliver(SignallingMessage{
                .type = SignallingMessageType::kCandidate,
                .sender = "sender",
                .recipient = "late",
                .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
                .mid = std::to_string(index)})
            .ok());
  }
  // Let the initial traffic arrive during the callback installation gap.
  // Completion below still waits on a notification, with no receive polling.
  absl::SleepFor(absl::Milliseconds(50));
  auto received = std::make_shared<std::vector<std::string>>();
  auto delivered = std::make_shared<a11::Promise<std::vector<std::string>>>();
  ASSERT_TRUE(
      (*client)
          ->SetOnMessage([received, delivered](SignallingMessage message) {
            received->push_back(std::move(message.mid));
            if (received->size() == 2) {
              delivered->SetValue(*received).IgnoreError();
            }
            return a11::ReadyTask();
          })
          .ok());
  auto result = delivered->future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(*result, (std::vector<std::string>{"0", "1"}));
}

void ExpectPendingLimitEnforced(
    const WebSocketSignallingClientOptions& client_options, int requests) {
  auto service = SignallingService::Create();
  auto departed = std::make_shared<a11::Promise<a11::Unit>>();
  WebSocketSignallingServerOptions options;
  options.on_departed = [departed](std::string) {
    departed->SetValue(a11::Unit{}).IgnoreError();
  };
  auto server = WebSocketSignallingServer::Create(service, options);
  ASSERT_TRUE(server.ok()) << server.status();
  auto client = WebSocketSignallingClient::Connect(
                    "ws://127.0.0.1:" + std::to_string((*server)->port()),
                    "late", {}, client_options)
                    .Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(client.ok()) << client.status();
  const absl::Cleanup close = [&] {
    (*client)->Close().IgnoreError();
    (*server)->Stop().IgnoreError();
  };
  for (int index = 0; index < requests; ++index) {
    ASSERT_TRUE(
        service
            ->Deliver(SignallingMessage{
                .type = SignallingMessageType::kCandidate,
                .sender = "sender",
                .recipient = "late",
                .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
                .mid = std::to_string(index)})
            .ok());
  }
  ASSERT_TRUE(departed->future().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(absl::IsResourceExhausted((*client)->GetStatus()));
}

TEST(WebSocketSignallingTest, BoundsTrafficBeforeCallbackInstallation) {
  WebSocketSignallingClientOptions options;
  options.max_pending_messages = 2;
  ExpectPendingLimitEnforced(options, 3);
}

TEST(WebSocketSignallingTest, BoundsQueuedBytesBeforeCallbackInstallation) {
  WebSocketSignallingClientOptions options;
  options.max_pending_bytes = 1;
  ExpectPendingLimitEnforced(options, 1);
}

TEST(WebSocketSignallingTest,
     DeliversMessagesSentBeforeServerChannelOpenCompletes) {
  constexpr int kIterations = 25;
  auto service = SignallingService::Create();
  auto admit_mu = std::make_shared<thread::Mutex>();
  auto admit_gate =
      std::make_shared<std::shared_ptr<a11::Promise<a11::Unit>>>();
  WebSocketSignallingServerOptions options;
  options.on_admit = [admit_mu, admit_gate](const SignallingAdmission&) {
    std::shared_ptr<a11::Promise<a11::Unit>> gate;
    {
      thread::MutexLock lock(admit_mu.get());
      gate = *admit_gate;
    }
    if (gate != nullptr) {
      gate->SetValue(a11::Unit{}).IgnoreError();
    }
    return a11::ReadyTask();
  };
  auto server = WebSocketSignallingServer::Create(service, options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (*server)->Stop().IgnoreError();
    service->Stop().IgnoreError();
  };
  const std::string url = "ws://127.0.0.1:" + std::to_string((*server)->port());

  for (int iteration = 0; iteration < kIterations; ++iteration) {
    const std::string identity = "early-" + std::to_string(iteration);
    auto admitting = std::make_shared<a11::Promise<a11::Unit>>();
    {
      thread::MutexLock lock(admit_mu.get());
      *admit_gate = admitting;
    }
    auto stop_probe = std::make_shared<std::atomic<bool>>(false);
    auto probe_delivered = std::make_shared<a11::Promise<absl::Status>>();
    std::thread sender(
        [service, identity, admitting, stop_probe, probe_delivered]() {
          if (!admitting->future().Await(absl::Now() + absl::Seconds(5)).ok()) {
            probe_delivered
                ->SetValue(absl::DeadlineExceededError("on_admit did not fire"))
                .IgnoreError();
            return;
          }
          absl::Status status = absl::NotFoundError("not yet visible");
          while (!stop_probe->load(std::memory_order_acquire)) {
            status = service->Deliver(SignallingMessage{
                .type = SignallingMessageType::kCandidate,
                .sender = "peer",
                .recipient = identity,
                .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
                .mid = "early"});
            if (!absl::IsNotFound(status)) {
              break;
            }
            std::this_thread::yield();
          }
          probe_delivered->SetValue(status).IgnoreError();
        });
    const absl::Cleanup join_sender = [&] {
      stop_probe->store(true, std::memory_order_release);
      if (sender.joinable()) {
        sender.join();
      }
    };

    auto received_mu = std::make_shared<thread::Mutex>();
    auto received = std::make_shared<std::vector<std::string>>();
    auto two_received = std::make_shared<a11::Promise<a11::Unit>>();
    auto client =
        WebSocketSignallingClient::Connect(
            url, identity,
            [received_mu, received, two_received](SignallingMessage message) {
              thread::MutexLock lock(received_mu.get());
              received->push_back(std::move(message.mid));
              if (received->size() == 2) {
                two_received->SetValue(a11::Unit{}).IgnoreError();
              }
              return a11::ReadyTask();
            })
            .Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(client.ok())
        << "iteration=" << iteration << " " << client.status();
    const absl::Cleanup close_client = [&] {
      (*client)->Close().IgnoreError();
    };

    auto deliver_status =
        probe_delivered->future().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(deliver_status.ok())
        << "iteration=" << iteration << " " << deliver_status.status();
    ASSERT_TRUE(deliver_status->ok())
        << "iteration=" << iteration << " " << *deliver_status;

    EXPECT_TRUE(service->Contains(identity))
        << "iteration=" << iteration
        << " endpoint was disconnected during early delivery";
    ASSERT_TRUE(
        service
            ->Deliver(SignallingMessage{
                .type = SignallingMessageType::kCandidate,
                .sender = "peer",
                .recipient = identity,
                .candidate = "candidate:2 1 UDP 1 127.0.0.1 1235 typ host",
                .mid = "after"})
            .ok())
        << "iteration=" << iteration;

    auto waited = two_received->future().Await(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(waited.ok())
        << "iteration=" << iteration << " " << waited.status();
    {
      thread::MutexLock lock(received_mu.get());
      EXPECT_EQ(*received, (std::vector<std::string>{"early", "after"}))
          << "iteration=" << iteration;
    }
  }
}

TEST(WebSocketSignallingTest, StopDuringRegistrationDoesNotHangEarlyDelivery) {
  auto service = SignallingService::Create();
  auto admit_entered = std::make_shared<a11::Promise<a11::Unit>>();
  auto allow_admit = std::make_shared<a11::Promise<a11::Unit>>();
  WebSocketSignallingServerOptions options;
  options.on_admit = [admit_entered, allow_admit](const SignallingAdmission&) {
    admit_entered->SetValue(a11::Unit{}).IgnoreError();
    return allow_admit->future();
  };
  auto server = WebSocketSignallingServer::Create(service, options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_service = [&] {
    (*server)->Stop().IgnoreError();
    service->Stop().IgnoreError();
  };
  const std::string url = "ws://127.0.0.1:" + std::to_string((*server)->port());

  auto connect_future = WebSocketSignallingClient::Connect(url, "stopping");
  ASSERT_TRUE(
      admit_entered->future().Await(absl::Now() + absl::Seconds(5)).ok());

  auto stop_probe = std::make_shared<std::atomic<bool>>(false);
  std::thread sender([service, stop_probe]() {
    while (!stop_probe->load(std::memory_order_acquire)) {
      const absl::Status status = service->Deliver(SignallingMessage{
          .type = SignallingMessageType::kCandidate,
          .sender = "peer",
          .recipient = "stopping",
          .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
          .mid = "0"});
      if (!absl::IsNotFound(status)) {
        break;
      }
      std::this_thread::yield();
    }
  });
  const absl::Cleanup join_sender = [&] {
    stop_probe->store(true, std::memory_order_release);
    if (sender.joinable()) {
      sender.join();
    }
  };

  allow_admit->SetValue(a11::Unit{}).IgnoreError();
  ASSERT_TRUE((*server)->Stop().ok());
  stop_probe->store(true, std::memory_order_release);

  auto client = connect_future.Await(absl::Now() + absl::Seconds(5));
  if (client.ok()) {
    (*client)->Close().IgnoreError();
  }
  EXPECT_FALSE(service->Contains("stopping"));
}

TEST(WebSocketSignallingTest,
     ReplaceExistingDuringEarlyTrafficDeliversToReplacement) {
  auto service = SignallingService::Create();
  auto admit_mu = std::make_shared<thread::Mutex>();
  auto admit_gate =
      std::make_shared<std::shared_ptr<a11::Promise<a11::Unit>>>();
  WebSocketSignallingServerOptions options;
  options.replace_existing = true;
  options.on_admit = [admit_mu, admit_gate](const SignallingAdmission&) {
    std::shared_ptr<a11::Promise<a11::Unit>> gate;
    {
      thread::MutexLock lock(admit_mu.get());
      gate = *admit_gate;
    }
    if (gate != nullptr) {
      gate->SetValue(a11::Unit{}).IgnoreError();
    }
    return a11::ReadyTask();
  };
  auto server = WebSocketSignallingServer::Create(service, options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_all = [&] {
    (*server)->Stop().IgnoreError();
    service->Stop().IgnoreError();
  };
  const std::string url = "ws://127.0.0.1:" + std::to_string((*server)->port());

  auto first = WebSocketSignallingClient::Connect(
                   url, "replaced",
                   [](const SignallingMessage&) { return a11::ReadyTask(); })
                   .Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(first.ok()) << first.status();
  const absl::Cleanup close_first = [&] {
    (*first)->Close().IgnoreError();
  };

  auto admitting = std::make_shared<a11::Promise<a11::Unit>>();
  {
    thread::MutexLock lock(admit_mu.get());
    *admit_gate = admitting;
  }
  auto stop_probe = std::make_shared<std::atomic<bool>>(false);
  std::thread sender([service, admitting, stop_probe]() {
    if (!admitting->future().Await(absl::Now() + absl::Seconds(5)).ok()) {
      return;
    }
    for (int index = 0;
         index < 10 && !stop_probe->load(std::memory_order_acquire); ++index) {
      (void)service->Deliver(SignallingMessage{
          .type = SignallingMessageType::kCandidate,
          .sender = "peer",
          .recipient = "replaced",
          .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
          .mid = "burst-" + std::to_string(index)});
      std::this_thread::yield();
    }
  });
  const absl::Cleanup join_sender = [&] {
    stop_probe->store(true, std::memory_order_release);
    if (sender.joinable()) {
      sender.join();
    }
  };

  auto replacement_delivered = std::make_shared<a11::Promise<std::string>>();
  auto second =
      WebSocketSignallingClient::Connect(
          url, "replaced",
          [replacement_delivered](const SignallingMessage& message) {
            if (message.mid == "final") {
              replacement_delivered->SetValue(message.mid).IgnoreError();
            }
            return a11::ReadyTask();
          })
          .Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(second.ok()) << second.status();
  const absl::Cleanup close_second = [&] {
    (*second)->Close().IgnoreError();
  };
  stop_probe->store(true, std::memory_order_release);
  sender.join();

  EXPECT_TRUE(service->Contains("replaced"));
  ASSERT_TRUE(
      service
          ->Deliver(SignallingMessage{
              .type = SignallingMessageType::kCandidate,
              .sender = "peer",
              .recipient = "replaced",
              .candidate = "candidate:2 1 UDP 1 127.0.0.1 1235 typ host",
              .mid = "final"})
          .ok());
  auto final_msg =
      replacement_delivered->future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(final_msg.ok()) << final_msg.status();
  EXPECT_EQ(*final_msg, "final");
}

TEST(WebSocketSignallingTest, OpenFailureCleansUpRegistrationAndEarlyDelivery) {
  auto service = SignallingService::Create();
  auto admit_entered = std::make_shared<a11::Promise<a11::Unit>>();
  auto allow_admit = std::make_shared<a11::Promise<a11::Unit>>();
  WebSocketSignallingServerOptions options;
  options.on_admit = [admit_entered, allow_admit](const SignallingAdmission&) {
    admit_entered->SetValue(a11::Unit{}).IgnoreError();
    return allow_admit->future();
  };
  auto server = WebSocketSignallingServer::Create(service, options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_all = [&] {
    (*server)->Stop().IgnoreError();
    service->Stop().IgnoreError();
  };

  auto h2_client = Http2Client::Connect("127.0.0.1", (*server)->port())
                       .Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(h2_client.ok()) << h2_client.status();
  auto duplex = (*h2_client)->ExtendedConnect("websocket", "/aborted");
  ASSERT_TRUE(duplex.ok()) << duplex.status();
  ASSERT_TRUE(
      admit_entered->future().Await(absl::Now() + absl::Seconds(5)).ok());

  // Abort the HTTP/2 stream and close the client before Register calls Open().
  (*duplex)->Abort(absl::CancelledError("client aborted")).IgnoreError();
  (*h2_client)->Close().IgnoreError();

  auto stop_probe = std::make_shared<std::atomic<bool>>(false);
  std::thread sender([service, stop_probe]() {
    while (!stop_probe->load(std::memory_order_acquire)) {
      const absl::Status status = service->Deliver(SignallingMessage{
          .type = SignallingMessageType::kCandidate,
          .sender = "peer",
          .recipient = "aborted",
          .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
          .mid = "0"});
      if (!absl::IsNotFound(status)) {
        break;
      }
      std::this_thread::yield();
    }
  });
  const absl::Cleanup join_sender = [&] {
    stop_probe->store(true, std::memory_order_release);
    if (sender.joinable()) {
      sender.join();
    }
  };

  allow_admit->SetValue(a11::Unit{}).IgnoreError();

  // A healthy client can subsequently register the same identity once the
  // failed open cleans up its registration.
  const std::string url = "ws://127.0.0.1:" + std::to_string((*server)->port());
  absl::StatusOr<std::shared_ptr<WebSocketSignallingClient>> recovered;
  const absl::Time deadline = absl::Now() + absl::Seconds(5);
  while (absl::Now() < deadline) {
    if (!service->Contains("aborted")) {
      recovered = WebSocketSignallingClient::Connect(url, "aborted")
                      .Await(absl::Now() + absl::Seconds(5));
      if (recovered.ok()) {
        break;
      }
    }
    std::this_thread::yield();
  }
  stop_probe->store(true, std::memory_order_release);
  ASSERT_TRUE(recovered.ok()) << recovered.status();
  (*recovered)->Close().IgnoreError();
}

}  // namespace
}  // namespace a11::net
