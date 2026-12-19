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

#include "a11/net/in_process_wire_stream.h"

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "a11/concurrency/future.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"

namespace a11::net {
namespace {

struct OversizedLocalValue {};

size_t A11ApproxBytes(const OversizedLocalValue&) {
  return std::numeric_limits<size_t>::max();
}

TEST(InProcessWireStreamTest, ObjectAdmissionWeightCannotOverflow) {
  auto pair = *InProcessWireStream::CreatePair();
  auto registry = std::make_shared<data::SerializationRegistry>();
  auto chunk = data::MakeChunkObject(OversizedLocalValue{}, "test.Oversized",
                                     "application/octet-stream", registry);
  data::WireMessage message{
      .node_fragments = {{.id = "oversized", .data = std::move(chunk)}}};
  EXPECT_EQ(message.ApproxBytes(), std::numeric_limits<size_t>::max());
  EXPECT_EQ(pair.first->Send(std::move(message)).code(),
            absl::StatusCode::kOutOfRange);
}

TEST(InProcessWireStreamTest, DoneWaitsForTheTerminalMessageCallback) {
  auto pair = *InProcessWireStream::CreatePair();
  auto entered = std::make_shared<a11::Promise<a11::Unit>>();
  auto released = std::make_shared<a11::Promise<a11::Unit>>();
  absl::Cleanup unblock = [released] {
    released->SetValue(a11::Unit{}).IgnoreError();
  };
  ASSERT_TRUE(pair.first
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(pair.second
                  ->Accept(
                      [entered, released](auto message) {
                        if (!message.has_value()) {
                          entered->SetValue(a11::Unit{}).IgnoreError();
                          return released->future();
                        }
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(pair.first->HalfClose().ok());
  ASSERT_TRUE(entered->future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(pair.second->HalfClose().ok());
  ASSERT_TRUE(pair.first->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(pair.second->Done()
                .Await(absl::Now() + absl::Milliseconds(20))
                .status()
                .code(),
            absl::StatusCode::kDeadlineExceeded);
  released->SetValue(a11::Unit{}).IgnoreError();
  EXPECT_TRUE(pair.second->Done().Await(absl::Now() + absl::Seconds(5)).ok());
}

class ReleaseObservedObject final : public data::ChunkObject {
 public:
  ReleaseObservedObject(std::shared_ptr<const data::ChunkObject> value,
                        std::shared_ptr<a11::Promise<a11::Unit>> released)
      : value_(std::move(value)), released_(std::move(released)) {}

  ~ReleaseObservedObject() override {
    value_.reset();
    released_->SetValue(a11::Unit{}).IgnoreError();
  }

  [[nodiscard]] std::string_view tag() const override { return value_->tag(); }

  [[nodiscard]] std::string_view mimetype() const override {
    return value_->mimetype();
  }

  absl::StatusOr<data::Bytes> Encode() const override {
    return value_->Encode();
  }

  [[nodiscard]] size_t ApproxBytes() const override {
    return value_->ApproxBytes();
  }

  [[nodiscard]] const void* absl_nonnull address() const override {
    return value_->address();
  }

 private:
  std::shared_ptr<const data::ChunkObject> value_;
  std::shared_ptr<a11::Promise<a11::Unit>> released_;
};

class AdmissionObservedObject final : public data::ChunkObject {
 public:
  AdmissionObservedObject(std::shared_ptr<std::atomic<size_t>> observations,
                          size_t weight)
      : observations_(std::move(observations)), weight_(weight) {}

  [[nodiscard]] std::string_view tag() const override {
    return "test.AdmissionObserved";
  }

  [[nodiscard]] std::string_view mimetype() const override {
    return "application/octet-stream";
  }

  absl::StatusOr<data::Bytes> Encode() const override {
    return absl::UnimplementedError("Local object has no byte representation");
  }

  [[nodiscard]] size_t ApproxBytes() const override {
    ++*observations_;
    return weight_;
  }

  [[nodiscard]] const void* absl_nonnull address() const override {
    return this;
  }

 private:
  std::shared_ptr<std::atomic<size_t>> observations_;
  size_t weight_;
};

TEST(InProcessWireStreamTest, QueuedObjectAdmissionMeasuresEachValueOnce) {
  WireStreamOptions options;
  options.max_buffered_incoming_messages = 1;
  options.max_buffered_incoming_bytes = data::EmptyWireMessageSize();
  auto pair = *InProcessWireStream::CreatePair(options);
  auto observations = std::make_shared<std::atomic<size_t>>(0);
  data::Chunk chunk;
  chunk.object =
      std::make_shared<const AdmissionObservedObject>(observations, 1024);
  const data::WireMessage message{
      .node_fragments = {{.id = "admission", .data = std::move(chunk)}}};
  constexpr size_t kMessages = 512;
  // Before Start, one message enters the peer and the remainder stay queued.
  for (size_t index = 0; index < kMessages; ++index) {
    ASSERT_TRUE(pair.first->Send(message).ok());
  }
  EXPECT_LE(observations->load(), kMessages * 3);
}

TEST(InProcessWireStreamTest, DrainingRestoresOutgoingObjectByteAdmission) {
  WireStreamOptions options;
  options.max_buffered_incoming_messages = 1;
  options.max_buffered_incoming_bytes = data::EmptyWireMessageSize();
  auto pair = *InProcessWireStream::CreatePair(options);
  auto entered = std::make_shared<a11::Promise<a11::Unit>>();
  auto blocked = std::make_shared<a11::Promise<a11::Unit>>();
  auto drained = std::make_shared<a11::Promise<a11::Unit>>();
  auto delivered = std::make_shared<std::atomic<size_t>>(0);
  auto expected =
      std::make_shared<std::atomic<size_t>>(std::numeric_limits<size_t>::max());
  const absl::Cleanup release = [&] {
    blocked->SetValue(a11::Unit{}).IgnoreError();
    pair.first->SetDeadline(absl::InfinitePast()).IgnoreError();
    pair.second->SetDeadline(absl::InfinitePast()).IgnoreError();
  };
  ASSERT_TRUE(pair.first
                  ->Start([](const auto&) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(pair.second
                  ->Accept(
                      [entered, blocked, drained, delivered,
                       expected](const auto& message) {
                        if (message.has_value()) {
                          const size_t count = ++*delivered;
                          if (count == 1) {
                            entered->SetValue(a11::Unit{}).IgnoreError();
                            return blocked->future();
                          }
                          if (count == expected->load()) {
                            drained->SetValue(a11::Unit{}).IgnoreError();
                          }
                        }
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  auto observations = std::make_shared<std::atomic<size_t>>(0);
  data::Chunk chunk;
  chunk.object = std::make_shared<const AdmissionObservedObject>(observations,
                                                                 1024 * 1024);
  data::WireMessage message{
      .node_fragments = {{.id = "admission", .data = std::move(chunk)}}};
  ASSERT_TRUE(pair.first->Send(message).ok());
  ASSERT_TRUE(entered->future().Await(absl::Now() + absl::Seconds(3)).ok());
  size_t admitted = 1;
  absl::Status status;
  for (size_t index = 0; index < 64; ++index) {
    message.headers.insert_or_assign("index", std::to_string(index));
    status = pair.first->Send(message);
    if (!status.ok()) {
      break;
    }
    ++admitted;
  }
  EXPECT_EQ(status.code(), absl::StatusCode::kResourceExhausted);
  EXPECT_LE(admitted, 35);
  *expected = admitted;
  blocked->SetValue(a11::Unit{}).IgnoreError();
  ASSERT_TRUE(drained->future().Await(absl::Now() + absl::Seconds(3)).ok());
  ASSERT_TRUE(pair.first->Send(message).ok());
  ASSERT_TRUE(pair.first->HalfClose().ok());
  ASSERT_TRUE(pair.second->HalfClose().ok());
  EXPECT_TRUE(pair.first->Done().Await(absl::Now() + absl::Seconds(3)).ok());
  EXPECT_TRUE(pair.second->Done().Await(absl::Now() + absl::Seconds(3)).ok());
}

TEST(InProcessWireStreamTest, LocalObjectsNeedNoCodecAndRetainIdentity) {
  auto pair = *InProcessWireStream::CreatePair();
  auto observed = std::make_shared<a11::Promise<data::WireMessage>>();
  ASSERT_TRUE(pair.first
                  ->Start([](const auto&) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(pair.second
                  ->Accept(
                      [observed](auto message) {
                        if (message) {
                          observed->SetValue(std::move(*message)).IgnoreError();
                        }
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  auto registry = std::make_shared<data::SerializationRegistry>();
  auto chunk = data::MakeChunkObject(std::string("local-value"), "string",
                                     "text/plain", registry);
  auto original = chunk.object;
  ASSERT_TRUE(pair.first
                  ->Send(data::WireMessage{
                      .node_fragments = {{.id = "object-node",
                                          .data = std::move(chunk)}}})
                  .ok());
  auto received = observed->future().Await(absl::Now() + absl::Seconds(3));
  ASSERT_TRUE(received.ok()) << received.status();
  const auto& local =
      std::get<data::Chunk>(received->node_fragments.front().data);
  EXPECT_EQ(local.object, original);
  EXPECT_EQ(*data::TryTakeObject<std::string>(local, "string"), "local-value");
  pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
  pair.second->Abort(absl::CancelledError("Test finished")).IgnoreError();
}

TEST(InProcessWireStreamTest, LargeLocalObjectUsesItsOwnedStorageForAdmission) {
  WireStreamOptions options;
  options.max_single_message_size = 1024;
  auto pair = *InProcessWireStream::CreatePair(options);
  auto registry = std::make_shared<data::SerializationRegistry>();
  auto chunk = data::MakeChunkObject(std::string(4096, 'x'), "string",
                                     "text/plain", registry);
  EXPECT_GE(chunk.ApproxBytes(), 4096);
  EXPECT_EQ(pair.first
                ->Send(data::WireMessage{
                    .node_fragments = {{.id = "object-node",
                                        .data = std::move(chunk)}}})
                .code(),
            absl::StatusCode::kOutOfRange);
}

TEST(InProcessWireStreamTest,
     JsonAdmissionIncludesNestedStringsAndBinaryStorage) {
  WireStreamOptions options;
  options.max_single_message_size = 1024;
  auto pair = *InProcessWireStream::CreatePair(options);
  auto registry = std::make_shared<data::SerializationRegistry>();
  nlohmann::json value = {
      {"nested",
       {{"text", std::string(4096, 'x')},
        {"bytes",
         nlohmann::json::binary(std::vector<std::uint8_t>(4096, 0xff))}}}};
  auto chunk = data::MakeChunkObject(std::move(value), "object",
                                     "application/x-msgpack", registry);
  EXPECT_GE(chunk.ApproxBytes(), 8192);
  EXPECT_EQ(pair.first
                ->Send(data::WireMessage{
                    .node_fragments = {{.id = "json-node",
                                        .data = std::move(chunk)}}})
                .code(),
            absl::StatusCode::kOutOfRange);
}

TEST(InProcessWireStreamTest,
     SlowObjectConsumerBoundsOutgoingAdmissionAndAbortReleasesValues) {
  WireStreamOptions options;
  options.max_buffered_incoming_messages = 1;
  options.max_buffered_incoming_bytes = 1024;
  auto pair = *InProcessWireStream::CreatePair(options);
  auto blocked = std::make_shared<a11::Promise<a11::Unit>>();
  auto entered = std::make_shared<a11::Promise<a11::Unit>>();
  ASSERT_TRUE(pair.first
                  ->Start([](const auto&) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(pair.second
                  ->Accept(
                      [entered, blocked](const auto&) {
                        entered->SetValue(a11::Unit{}).IgnoreError();
                        return blocked->future();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  auto registry = std::make_shared<data::SerializationRegistry>();
  auto chunk = data::MakeChunkObject(std::string(128, 'x'), "string",
                                     "text/plain", registry);
  auto released = std::make_shared<a11::Promise<a11::Unit>>();
  chunk.object = std::make_shared<ReleaseObservedObject>(
      std::move(chunk.object), released);
  std::weak_ptr<const data::ChunkObject> weak = chunk.object;
  data::WireMessage message{
      .node_fragments = {{.id = "object-node", .data = std::move(chunk)}}};
  ASSERT_TRUE(pair.first->Send(message).ok());
  ASSERT_TRUE(entered->future().Await(absl::Now() + absl::Seconds(3)).ok());
  absl::Status status;
  for (size_t index = 0; index < 1100 && status.ok(); ++index) {
    // Distinct headers keep these independent messages from being coalesced.
    message.headers.insert_or_assign("index", std::to_string(index));
    status = pair.first->Send(message);
  }
  EXPECT_EQ(status.code(), absl::StatusCode::kResourceExhausted);
  message = {};
  pair.first->Abort(absl::CancelledError("Test finished")).IgnoreError();
  pair.second->Abort(absl::CancelledError("Test finished")).IgnoreError();
  blocked->SetValue(a11::Unit{}).IgnoreError();
  pair.first->Done()
      .Await(absl::Now() + absl::Seconds(3))
      .status()
      .IgnoreError();
  pair.second->Done()
      .Await(absl::Now() + absl::Seconds(3))
      .status()
      .IgnoreError();
  EXPECT_TRUE(released->future().Await(absl::Now() + absl::Seconds(3)).ok());
  EXPECT_TRUE(weak.expired());
}

TEST(InProcessWireStreamTest, DeliversMessagesAndOrderedHalfClose) {
  auto pair = InProcessWireStream::CreatePair();
  ASSERT_TRUE(pair.ok()) << pair.status();
  auto [first, second] = *pair;
  std::vector<std::optional<data::WireMessage>> received;
  std::atomic<bool> first_done = false;
  std::atomic<bool> second_done = false;
  ASSERT_TRUE(first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [&first_done]() {
                        first_done = true;
                        return a11::ReadyTask();
                      })
                  .Await()
                  .ok());
  ASSERT_TRUE(second
                  ->Accept(
                      [&received](std::optional<data::WireMessage> message) {
                        received.push_back(std::move(message));
                        return a11::ReadyTask();
                      },
                      [&second_done]() {
                        second_done = true;
                        return a11::ReadyTask();
                      })
                  .Await()
                  .ok());

  data::WireMessage message{.node_fragments = {{
                                .id = "node",
                                .data = data::Chunk{.data = "payload"},
                                .seq = 0,
                                .continued = false,
                            }}};
  ASSERT_TRUE(first->Send(message).ok());
  ASSERT_TRUE(first->HalfClose({{"trailer", "value"}}).ok());
  ASSERT_TRUE(second->HalfClose().ok());
  ASSERT_TRUE(first->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  ASSERT_TRUE(second->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());

  const absl::Time limit = absl::Now() + absl::Seconds(5);
  while ((!first_done || !second_done) && absl::Now() < limit) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  ASSERT_TRUE(first_done);
  ASSERT_TRUE(second_done);
  ASSERT_EQ(received.size(), 2);
  ASSERT_TRUE(received[0].has_value());
  EXPECT_FALSE(received[1].has_value());
  ASSERT_TRUE(second->GetTrailers().has_value());
  EXPECT_EQ(second->GetTrailers()->at("trailer"), "value");
}

// Order is per endpoint and holds however the message got there.
TEST(InProcessWireStreamTest, PreservesSendOrderThroughBackpressure) {
  constexpr int kMessages = 400;
  WireStreamOptions narrow;
  narrow.max_buffered_incoming_messages = 4;
  auto pair = InProcessWireStream::CreatePair(narrow);
  ASSERT_TRUE(pair.ok()) << pair.status();
  auto [sender, receiver] = *pair;

  thread::Mutex mu;
  thread::CondVar cv;
  std::vector<int> seen;
  ASSERT_TRUE(sender
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(
      receiver
          ->Accept(
              [&](std::optional<data::WireMessage> message) {
                if (message.has_value() && !message->node_fragments.empty()) {
                  thread::MutexLock lock(&mu);
                  // Every fragment, not every message:
                  for (const data::NodeFragment& fragment :
                       message->node_fragments) {
                    seen.push_back(static_cast<int>(fragment.seq.value_or(0)));
                  }
                  cv.SignalAll();
                }
                return a11::ReadyTask();
              },
              [] { return a11::ReadyTask(); })
          .Await()
          .ok());

  for (int index = 0; index < kMessages; ++index) {
    data::WireMessage message{.node_fragments = {{
                                  .id = "node",
                                  .data = data::Chunk{.data = "payload"},
                                  .seq = static_cast<std::uint32_t>(index),
                                  .continued = true,
                              }}};
    ASSERT_TRUE(sender->Send(std::move(message)).ok()) << index;
  }

  {
    thread::MutexLock lock(&mu);
    const absl::Time limit = absl::Now() + absl::Seconds(10);
    while (seen.size() < kMessages && absl::Now() < limit) {
      cv.WaitWithDeadline(&mu, limit);
    }
  }
  thread::MutexLock lock(&mu);
  ASSERT_EQ(seen.size(), kMessages);
  for (int index = 0; index < kMessages; ++index) {
    ASSERT_EQ(seen[static_cast<size_t>(index)], index) << "at " << index;
  }
}

// Concurrent senders interleave, but each one's own messages stay in order.
TEST(InProcessWireStreamTest, PreservesEachSendersOrderUnderConcurrency) {
  constexpr int kSenders = 4;
  constexpr int kPerSender = 250;
  WireStreamOptions narrow;
  narrow.max_buffered_incoming_messages = 8;
  auto pair = InProcessWireStream::CreatePair(narrow);
  ASSERT_TRUE(pair.ok()) << pair.status();
  auto [sender, receiver] = *pair;

  thread::Mutex mu;
  thread::CondVar cv;
  std::vector<std::vector<int>> seen(kSenders);
  int total = 0;
  ASSERT_TRUE(sender
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver
                  ->Accept(
                      [&](std::optional<data::WireMessage> message) {
                        if (!message.has_value()) {
                          return a11::ReadyTask();
                        }
                        thread::MutexLock lock(&mu);
                        for (const data::NodeFragment& fragment :
                             message->node_fragments) {
                          const std::uint32_t tag = fragment.seq.value_or(0);
                          seen[tag >> 24U].push_back(
                              static_cast<int>(tag & 0xFFFFFFU));
                          ++total;
                        }
                        cv.SignalAll();
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());

  std::vector<std::thread> senders;
  senders.reserve(kSenders);
  for (int index = 0; index < kSenders; ++index) {
    senders.emplace_back([&, index] {
      for (int count = 0; count < kPerSender; ++count) {
        data::WireMessage message{
            .node_fragments = {{
                .id = "node",
                .data = data::Chunk{.data = "payload"},
                .seq = static_cast<std::uint32_t>((index << 24U) | count),
                .continued = true,
            }}};
        ASSERT_TRUE(sender->Send(std::move(message)).ok());
      }
    });
  }
  for (std::thread& thread : senders) {
    thread.join();
  }

  {
    thread::MutexLock lock(&mu);
    const absl::Time limit = absl::Now() + absl::Seconds(10);
    while (total < kSenders * kPerSender && absl::Now() < limit) {
      cv.WaitWithDeadline(&mu, limit);
    }
  }
  thread::MutexLock lock(&mu);
  ASSERT_EQ(total, kSenders * kPerSender);
  for (int index = 0; index < kSenders; ++index) {
    const std::vector<int>& from = seen[static_cast<size_t>(index)];
    ASSERT_EQ(from.size(), kPerSender) << index;
    for (int count = 0; count < kPerSender; ++count) {
      ASSERT_EQ(from[static_cast<size_t>(count)], count)
          << index << " at " << count;
    }
  }
}

TEST(InProcessWireStreamTest, CommunicatesAbortStatus) {
  auto pair = *InProcessWireStream::CreatePair();
  auto first = pair.first;
  auto second = pair.second;
  std::atomic<bool> done = false;
  ASSERT_TRUE(first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(second
                  ->Accept(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [&done] {
                        done = true;
                        return a11::ReadyTask();
                      })
                  .Await()
                  .ok());
  ASSERT_TRUE(first->Abort(absl::DataLossError("corrupt")).ok());
  const absl::Time limit = absl::Now() + absl::Seconds(5);
  while (!done && absl::Now() < limit) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  ASSERT_TRUE(done);
  EXPECT_EQ(second->GetStatus().code(), absl::StatusCode::kDataLoss);
  EXPECT_EQ(first->GetStatus().code(), absl::StatusCode::kAborted);
}

}  // namespace
}  // namespace a11::net
