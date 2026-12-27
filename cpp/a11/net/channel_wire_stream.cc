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

#include "a11/net/channel_wire_stream.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <absl/base/thread_annotations.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/net/byte_chunking.h"
#include "a11/net/internal/binary_channel.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/wire_compact.h"
#include "a11/net/wire_stream.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"
#include "a11/status.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

enum class End { kNone, kHalfClose, kAbort };

}  // namespace

struct ChannelWireStream::State {
  struct Outbound {
    // The message, not its bytes.
    data::WireMessage message;
    End end = End::kNone;
    std::uint64_t message_id = 0;
  };

  State(std::shared_ptr<internal::BinaryChannel> value_channel,
        std::string value_id, ChannelEndpointRole value_role,
        OpenOperation operation, WireStreamOptions value_options,
        ChannelFramingOptions value_framing)
      : channel(std::move(value_channel)),
        id(std::move(value_id)),
        role(value_role),
        open_operation(std::move(operation)),
        options(value_options),
        framing(value_framing),
        reassembler(ByteChunkingOptions{
            .packet_size = value_framing.split_size,
            .max_message_size = value_options.max_single_message_size,
            .max_pending_messages = value_framing.max_pending_messages,
            .max_pending_bytes = value_framing.max_pending_bytes}),
        deadline(value_options.deadline),
        startup_future(startup_promise.future()),
        drain_future(drain_promise.future()) {}

  ~State() {
    startup_promise.Abandon();
    drain_promise.Abandon();
    outbound_cv.SignalAll();
    incoming_cv.SignalAll();
    timing_cv.SignalAll();
    flush_cv.SignalAll();
    room_cv.SignalAll();
  }

  mutable thread::Mutex mu;
  thread::CondVar outbound_cv;
  thread::CondVar incoming_cv;
  thread::CondVar timing_cv;
  thread::CondVar flush_cv;
  thread::CondVar room_cv;
  const std::shared_ptr<internal::BinaryChannel> channel;
  const std::string id;
  const ChannelEndpointRole role;
  const OpenOperation open_operation;
  const WireStreamOptions options;
  const ChannelFramingOptions framing;
  ByteReassembler reassembler;
  // Serialized by `sending == true` across DeliverClaimed and Sender.
  CompactWireEncoder compact_encoder;
  // Owned exclusively by the single Receiver fiber.
  CompactWireDecoder compact_decoder;
  absl::Time deadline ABSL_GUARDED_BY(mu);
  absl::Time last_activity ABSL_GUARDED_BY(mu) = absl::Now();
  OnMessage on_message ABSL_GUARDED_BY(mu);
  OnDone on_done ABSL_GUARDED_BY(mu);
  bool started ABSL_GUARDED_BY(mu) = false;
  bool open ABSL_GUARDED_BY(mu) = false;
  // Set while somebody is writing a message that is no longer in `outgoing`:
  // either Sender, or the thread that called Send and took the fast path.
  bool sending ABSL_GUARDED_BY(mu) = false;
  size_t send_batch_depth ABSL_GUARDED_BY(mu) = 0;
  std::uint64_t buffered_low_generation ABSL_GUARDED_BY(mu) = 0;
  std::uint64_t flush_generation ABSL_GUARDED_BY(mu) = 0;
  bool channel_closed ABSL_GUARDED_BY(mu) = false;
  bool finished ABSL_GUARDED_BY(mu) = false;
  bool done_called ABSL_GUARDED_BY(mu) = false;
  End local_end ABSL_GUARDED_BY(mu) = End::kNone;
  End local_end_sent ABSL_GUARDED_BY(mu) = End::kNone;
  bool remote_half_closed ABSL_GUARDED_BY(mu) = false;
  bool remote_aborted ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  std::optional<absl::Status> pending_transport_error ABSL_GUARDED_BY(mu);
  std::optional<data::ByteMap> trailers ABSL_GUARDED_BY(mu);
  stores::internal::CompactFifo<Outbound> outgoing ABSL_GUARDED_BY(mu);
  stores::internal::SmallFifo<std::string, 1> incoming ABSL_GUARDED_BY(mu);
  size_t incoming_bytes ABSL_GUARDED_BY(mu) = 0;
  std::uint64_t next_outgoing_message_id ABSL_GUARDED_BY(mu) = 1;
  const a11::SharedPromise<a11::Unit> startup_promise;
  const a11::Task startup_future;
  const a11::SharedPromise<a11::Unit> drain_promise;
  const a11::Task drain_future;
  // Span covering this endpoint; its trace is pinned to the stream id.
  obs::Span span ABSL_GUARDED_BY(mu);
};

absl::Status ChannelFramingOptions::Validate() const {
  if (split_size < 18 || split_size > 1024 * 1024) {
    return absl::InvalidArgumentError(
        "channel split_size must be in [18, 1048576]");
  }
  if (max_pending_messages == 0 || max_pending_bytes == 0) {
    return absl::InvalidArgumentError(
        "channel pending reassembly limits must be positive");
  }
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<ChannelWireStream::State>>
ChannelWireStream::MakeState(std::shared_ptr<internal::BinaryChannel> channel,
                             std::string id, ChannelEndpointRole role,
                             OpenOperation open_operation,
                             WireStreamOptions options,
                             ChannelFramingOptions framing) {
  if (channel == nullptr) {
    return absl::InvalidArgumentError("channel must not be null");
  }
  if (id.empty()) {
    return absl::InvalidArgumentError("id must not be empty");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_RETURN_IF_ERROR(framing.Validate());
  ABSL_RETURN_IF_ERROR(
      (ByteChunkingOptions{.packet_size = framing.split_size,
                           .max_message_size = options.max_single_message_size,
                           .max_pending_messages = framing.max_pending_messages,
                           .max_pending_bytes = framing.max_pending_bytes}
           .Validate()));
  return std::make_shared<State>(std::move(channel), std::move(id), role,
                                 std::move(open_operation), options, framing);
}

ChannelWireStream::~ChannelWireStream() {
  // Callbacks first: nothing inbound may run against a half-destroyed stream.
  (void)state_->channel->ResetCallbacks();
  // Then *abort*, not Close().
  (void)state_->channel->Abort(
      absl::CancelledError("WireStream released without an explicit close"));
}

void ChannelWireStream::Notify(const std::shared_ptr<State>& state) {
  state->outbound_cv.SignalAll();
  state->incoming_cv.SignalAll();
  state->timing_cv.SignalAll();
  state->flush_cv.SignalAll();
  state->room_cv.SignalAll();
}

absl::Status ChannelWireStream::Send(data::WireMessage message) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  return SendValidated(std::move(message));
}

absl::Status ChannelWireStream::SendValidated(data::WireMessage message) {
  bool claimed = false;
  std::uint64_t claimed_id = 0;
  End end = End::kNone;
  if (data::IsHalfCloseMessage(message)) {
    ABSL_ASSIGN_OR_RETURN(data::ByteMap headers,
                          NormalizeWireHeaders(std::move(message.headers)));
    message.headers = std::move(headers);
    end = message.headers.find(kAbortStatusHeader) != message.headers.end()
              ? End::kAbort
              : End::kHalfClose;
  }
  bool queued = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->remote_aborted) {
      return absl::FailedPreconditionError("The peer aborted the stream");
    }
    if (state_->local_end != End::kNone || state_->finished) {
      return absl::FailedPreconditionError(
          "This endpoint has already terminated");
    }
    if (state_->deadline != absl::InfiniteFuture() &&
        state_->deadline <= absl::Now()) {
      // Abort after releasing the mutex.
    } else {
      state_->local_end = end;
      if (end == End::kAbort) {
        state_->status =
            absl::AbortedError("The stream was aborted by this endpoint");
      }
      if (state_->span.IsRecording()) {
        state_->span.AddEvent(
            "a11.wire.send",
            {{"a11.wire.action_messages", absl::StrCat(message.actions.size())},
             {"a11.wire.node_fragments",
              absl::StrCat(message.node_fragments.size())},
             {"a11.wire.bytes", absl::StrCat(message.ApproxBytes())}});
      }
      const std::uint64_t message_id = state_->next_outgoing_message_id++;
      // Write it here rather than waking the Sender fiber to do it. The message
      // id is still allocated here, under the lock, so ids stay in send order
      // however the message travels. While inside a SendBatch, queue instead so
      // EndSendBatch merges the burst into one framed channel write.
      if (end == End::kNone && state_->send_batch_depth == 0 &&
          state_->outgoing.empty() && !state_->sending && state_->started &&
          state_->open) {
        state_->sending = true;
        claimed = true;
        claimed_id = message_id;
      } else {
        state_->outgoing.push_back(
            State::Outbound{.message = std::move(message),
                            .end = end,
                            .message_id = message_id});
        queued = (state_->send_batch_depth == 0 && !state_->sending) ||
                 end != End::kNone;
      }
    }
  }
  if (claimed) {
    // `claimed` and `queued` are the two arms of one if/else above, and only
    // the queueing arm moves the message: whichever of them ran, the message is
    // moved exactly once. NOLINTNEXTLINE(bugprone-use-after-move)
    DeliverClaimed(state_, std::move(message), claimed_id);
    return absl::OkStatus();
  }
  if (queued) {
    state_->outbound_cv.SignalAll();
    return absl::OkStatus();
  }
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->deadline == absl::InfiniteFuture() ||
        state_->deadline > absl::Now()) {
      return absl::OkStatus();
    }
  }
  ForceAbort(state_,
             absl::DeadlineExceededError("WireStream deadline exceeded"),
             false);
  return absl::FailedPreconditionError("WireStream deadline exceeded");
}

void ChannelWireStream::BeginSendBatch() {
  BeginSendBatchState(state_);
}

void ChannelWireStream::EndSendBatch() {
  EndSendBatchState(state_);
}

void ChannelWireStream::BeginSendBatchState(
    const std::shared_ptr<State>& state) {
  thread::MutexLock lock(&state->mu);
  ++state->send_batch_depth;
}

void ChannelWireStream::EndSendBatchState(const std::shared_ptr<State>& state) {
  std::optional<State::Outbound> claimed;
  bool wake = false;
  {
    thread::MutexLock lock(&state->mu);
    if (state->send_batch_depth > 0) {
      --state->send_batch_depth;
    }
    if (state->send_batch_depth == 0 && !state->finished && state->started &&
        state->open && !state->sending && !state->outgoing.empty()) {
      if (state->outgoing.front().end == End::kNone) {
        claimed.emplace(std::move(state->outgoing.front()));
        state->outgoing.pop_front();
        state->sending = true;
      } else {
        wake = true;
      }
    }
  }
  if (claimed.has_value()) {
    DeliverClaimed(state, std::move(claimed->message), claimed->message_id);
    return;
  }
  if (wake) {
    state->outbound_cv.SignalAll();
  }
}

a11::Task ChannelWireStream::Start(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(false, std::move(on_message), std::move(on_done));
}

a11::Task ChannelWireStream::Accept(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(true, std::move(on_message), std::move(on_done));
}

a11::Task ChannelWireStream::StartEndpoint(bool accept, OnMessage on_message,
                                           OnDone on_done) {
  if (!on_message || !on_done) {
    return a11::FailedTask(
        absl::InvalidArgumentError("on_message and on_done must be callable"));
  }
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->started) {
      return a11::FailedTask(
          absl::FailedPreconditionError("WireStream is already started"));
    }
    if ((accept && state_->role == ChannelEndpointRole::kClient) ||
        (!accept && state_->role == ChannelEndpointRole::kServer)) {
      return a11::FailedTask(absl::UnimplementedError(
          accept ? "This WireStream cannot accept"
                 : "This WireStream cannot start as a client"));
    }
    state_->started = true;
    // Guarded on the way in, so the Receiver and Finish paths below can invoke
    // them from A11's own fibers without a try of their own. See
    // net/internal/exception_guarded_callbacks.h.
    state_->on_message = internal::GuardOnMessage(std::move(on_message));
    state_->on_done = internal::GuardOnDone(std::move(on_done));
    state_->last_activity = absl::Now();
    state_->span = obs::Tracer::StartRootSpan(
        "a11.wire_stream", obs::SpanKind::kInternal, state_->id);
    if (state_->span.IsRecording()) {
      state_->span.SetAttribute("a11.stream.id", state_->id);
      state_->span.SetAttribute(
          "a11.stream.role",
          state_->role == ChannelEndpointRole::kClient ? "client" : "server");
    }
  }
  std::weak_ptr<State> weak = state_;
  internal::BinaryChannelCallbacks callbacks{
      .on_open =
          [weak]() {
            if (std::shared_ptr<State> state = weak.lock(); state != nullptr) {
              {
                thread::MutexLock lock(&state->mu);
                state->open = true;
                state->last_activity = absl::Now();
              }
              state->outbound_cv.SignalAll();
              (void)a11::ResolveTask(&state->startup_promise, absl::OkStatus());
            }
          },
      .on_message =
          [weak](std::string packet) {
            std::shared_ptr<State> state = weak.lock();
            if (state == nullptr) {
              return;
            }
            absl::Status status =
                ReceivePacket(state, std::move(packet), false);
            if (!status.ok()) {
              ForceAbort(state, std::move(status));
            }
          },
      .on_error =
          [weak](absl::Status error) {
            if (std::shared_ptr<State> state = weak.lock(); state != nullptr) {
              bool defer = false;
              {
                thread::MutexLock lock(&state->mu);
                if (!state->finished && !state->incoming.empty()) {
                  if (!state->pending_transport_error.has_value()) {
                    state->pending_transport_error = std::move(error);
                  }
                  defer = true;
                }
              }
              if (defer) {
                state->incoming_cv.SignalAll();
              } else {
                ChannelWireStream::Finish(state, std::move(error));
              }
            }
          },
      .on_closed =
          [weak]() {
            std::shared_ptr<State> state = weak.lock();
            if (state == nullptr) {
              return;
            }
            bool expected = false;
            bool defer = false;
            {
              thread::MutexLock lock(&state->mu);
              state->channel_closed = true;
              expected = state->finished || state->remote_aborted ||
                         state->local_end_sent == End::kAbort ||
                         (state->local_end_sent == End::kHalfClose &&
                          state->remote_half_closed);
              if (!expected && !state->incoming.empty()) {
                if (!state->pending_transport_error.has_value()) {
                  state->pending_transport_error = absl::UnavailableError(
                      "Channel closed before A11 termination");
                }
                defer = true;
              }
            }
            if (defer) {
              state->incoming_cv.SignalAll();
            } else if (!expected) {
              ChannelWireStream::Finish(
                  state, absl::UnavailableError(
                             "Channel closed before A11 termination"));
            } else {
              ChannelWireStream::MaybeFinish(state);
            }
            ChannelWireStream::Notify(state);
          },
      .on_buffered_amount_low =
          [weak]() {
            if (std::shared_ptr<State> state = weak.lock(); state != nullptr) {
              {
                thread::MutexLock lock(&state->mu);
                ++state->buffered_low_generation;
                ++state->flush_generation;
              }
              state->outbound_cv.SignalAll();
              state->flush_cv.SignalAll();
            }
          },
      .on_message_async = [weak](std::string packet) -> a11::Task {
        const auto state = weak.lock();
        if (state == nullptr) {
          return a11::ReadyTask();
        }
        const auto status = ReceivePacket(state, std::move(packet), true);
        if (!status.ok()) {
          ForceAbort(state, status);
          return a11::FailedTask(status);
        }
        return a11::ReadyTask();
      }};
  absl::Status configured = state_->channel->SetCallbacks(std::move(callbacks));
  if (!configured.ok()) {
    Finish(state_, configured);
    return a11::FailedTask(configured);
  }

  a11::Schedule([state = state_]() { Sender(state); });
  a11::Schedule([state = state_]() { Receiver(state); });
  a11::Schedule([state = state_]() { WatchTiming(state); });

  absl::StatusOr<bool> already_open = state_->channel->IsOpen();
  if (!already_open.ok()) {
    Finish(state_, already_open.status());
    return a11::FailedTask(already_open.status());
  }
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    expired =
        state_->deadline <= absl::Now() || state_->local_end == End::kAbort;
    if (*already_open) {
      state_->open = true;
    }
  }
  if (*already_open) {
    state_->outbound_cv.SignalAll();
    (void)a11::ResolveTask(&state_->startup_promise, absl::OkStatus());
  }
  if (expired) {
    ForceAbort(state_,
               absl::DeadlineExceededError("WireStream deadline exceeded"),
               false);
    Finish(state_);
    (void)a11::ResolveTask(&state_->startup_promise, absl::OkStatus());
    return state_->startup_future;
  }
  if (state_->open_operation) {
    // The open operation belongs to the transport that built this stream --
    // websocket_wire_stream.cc, webrtc_wire_stream.cc -- and reports through
    // its Status like the rest of A11.
    const absl::Status opened = state_->open_operation();
    if (!opened.ok()) {
      Finish(state_, opened);
      (void)a11::ResolveTask(&state_->startup_promise, opened);
      return state_->startup_future;
    }
  }
  absl::Status opened = state_->channel->Open();
  if (!opened.ok()) {
    Finish(state_, opened);
    (void)a11::ResolveTask(&state_->startup_promise, opened);
  }
  return state_->startup_future;
}

absl::Status ChannelWireStream::HalfClose(data::ByteMap trailers) {
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->local_end != End::kNone || state_->finished) {
      return absl::OkStatus();
    }
  }
  ABSL_ASSIGN_OR_RETURN(data::ByteMap normalized,
                        NormalizeWireHeaders(std::move(trailers)));
  return Send(data::MakeHalfCloseMessage(std::move(normalized)));
}

a11::Task ChannelWireStream::DrainOutgoingMessages() {
  thread::MutexLock lock(&state_->mu);
  if (state_->local_end != End::kHalfClose) {
    return a11::FailedTask(absl::FailedPreconditionError(
        "DrainOutgoingMessages requires HalfClose first"));
  }
  if (state_->local_end_sent == End::kHalfClose) {
    return a11::ReadyTask();
  }
  return state_->drain_future;
}

a11::Task ChannelWireStream::FlushOutgoingMessages() {
  return a11::SubmitTask([state = state_]() -> absl::Status {
    {
      thread::MutexLock lock(&state->mu);
      if (!state->started) {
        return absl::FailedPreconditionError("WireStream has not started");
      }
    }
    for (;;) {
      std::uint64_t generation = 0;
      {
        thread::MutexLock lock(&state->mu);
        const thread::WaitResult waited =
            state->flush_cv.WaitUntil(&state->mu, [&]() {
              state->mu.AssertHeld();
              return state->finished ||
                     (!state->sending && state->outgoing.empty());
            });
        if (waited == thread::WaitResult::kCancelled) {
          return absl::CancelledError("WireStream flush waiter cancelled");
        }
        if (state->finished) {
          return state->status;
        }
        generation = state->flush_generation;
      }
      ABSL_ASSIGN_OR_RETURN(const size_t buffered,
                            state->channel->BufferedAmount());
      if (buffered == 0) {
        return absl::OkStatus();
      }
      thread::MutexLock lock(&state->mu);
      const thread::WaitResult waited =
          state->flush_cv.WaitUntil(&state->mu, [&]() {
            state->mu.AssertHeld();
            return state->finished || state->flush_generation != generation;
          });
      if (waited == thread::WaitResult::kCancelled) {
        return absl::CancelledError("WireStream flush waiter cancelled");
      }
    }
  });
}

absl::Status ChannelWireStream::AbortLocal(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("AbortLocal status must be non-OK");
  }
  a11::Schedule([state = state_, status = std::move(status)]() mutable {
    ForceAbort(state, std::move(status), false);
  });
  return absl::OkStatus();
}

absl::Status ChannelWireStream::Abort(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Abort status must be non-OK");
  }
  bool upgrade = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->finished || state_->local_end == End::kAbort) {
      return absl::OkStatus();
    }
    // Aborting an already half-closed stream
    upgrade = state_->local_end == End::kHalfClose;
  }
  if (upgrade) {
    // On a fiber, not here. The ordinary abort path never did that on the
    // caller's thread: it queues a message and the *sender* fiber finishes.
    std::shared_ptr<State> state = state_;
    a11::Schedule([state = std::move(state), status = std::move(status)]() {
      ForceAbort(state, status, /*can_communicate=*/false);
    });
    return absl::OkStatus();
  }
  ABSL_ASSIGN_OR_RETURN(std::string packed, data::PackStatus(status));
  data::WireMessage message;
  message.headers.emplace(std::string(kAbortStatusHeader), std::move(packed));
  return Send(std::move(message));
}

absl::Status ChannelWireStream::SetDeadline(absl::Time deadline) {
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    state_->deadline = deadline;
    expired = deadline <= absl::Now() && !state_->finished;
  }
  state_->timing_cv.SignalAll();
  if (expired) {
    ForceAbort(state_,
               absl::DeadlineExceededError("WireStream deadline exceeded"),
               true);
  }
  return absl::OkStatus();
}

absl::Time ChannelWireStream::deadline() const {
  thread::MutexLock lock(&state_->mu);
  return state_->deadline;
}

absl::Status ChannelWireStream::GetStatus() const {
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    expired = state_->deadline <= absl::Now() && !state_->finished;
  }
  if (expired) {
    ForceAbort(state_,
               absl::DeadlineExceededError("WireStream deadline exceeded"),
               true);
  }
  thread::MutexLock lock(&state_->mu);
  return state_->status;
}

std::optional<data::ByteMap> ChannelWireStream::GetTrailers() const {
  thread::MutexLock lock(&state_->mu);
  return state_->trailers;
}

std::string ChannelWireStream::GetId() const {
  thread::MutexLock lock(&state_->mu);
  return state_->id;
}

void* absl_nullable ChannelWireStream::GetImpl() const {
  return state_->channel->GetImpl();
}

// Merged frames stay small on purpose.
constexpr size_t kMergeCeilingBytes = 64 * 1024;

void ChannelWireStream::Sender(const std::shared_ptr<State>& state) {
  // Holds `State::sending` while this Sender writes one message, and wakes it
  // again on the way out if more arrived meanwhile.
  class Claim {
   public:
    explicit Claim(const std::shared_ptr<State>& state) : state_(state) {}

    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;

    ~Claim() {
      bool wake_outbound = false;
      {
        thread::MutexLock lock(&state_->mu);
        state_->sending = false;
        ++state_->flush_generation;
        wake_outbound = !state_->outgoing.empty();
      }
      if (wake_outbound) {
        state_->outbound_cv.SignalAll();
      }
      state_->flush_cv.SignalAll();
    }

   private:
    const std::shared_ptr<State>& state_;
  };

  while (true) {
    State::Outbound outbound;
    {
      thread::MutexLock lock(&state->mu);
      while (!state->finished &&
             !(state->started && state->open && !state->outgoing.empty() &&
               !state->sending &&
               (state->send_batch_depth == 0 ||
                state->outgoing.front().end != End::kNone))) {
        state->outbound_cv.Wait(&state->mu);
      }
      if (state->finished) {
        return;
      }
      outbound = std::move(state->outgoing.front());
      state->outgoing.pop_front();
      state->sending = true;
      // Fold in whatever is already waiting behind it.
      if (outbound.end == End::kNone &&
          outbound.message.ApproxBytes() < kMergeCeilingBytes) {
        size_t approximate = outbound.message.ApproxBytes();
        while (!state->outgoing.empty()) {
          const State::Outbound& next = state->outgoing.front();
          if (next.end != End::kNone ||
              next.message.headers != outbound.message.headers) {
            break;
          }
          const size_t addition = next.message.ApproxBytes();
          if (approximate + addition > kMergeCeilingBytes) {
            break;
          }
          approximate += addition;
          State::Outbound merged = std::move(state->outgoing.front());
          state->outgoing.pop_front();
          auto& fragments = outbound.message.node_fragments;
          fragments.insert(
              fragments.end(),
              std::make_move_iterator(merged.message.node_fragments.begin()),
              std::make_move_iterator(merged.message.node_fragments.end()));
          auto& actions = outbound.message.actions;
          actions.insert(
              actions.end(),
              std::make_move_iterator(merged.message.actions.begin()),
              std::make_move_iterator(merged.message.actions.end()));
        }
      }
    }
    // Releases the claim however this iteration ends -- written, abandoned on
    // an encode failure, or returning for good.
    const Claim claim(state);
    {
      // An encode failure here aborts the stream, the same way a framing
      // failure below does. Structural problems were already rejected
      // synchronously by Validate() in Send(); anything left is internal.
      absl::StatusOr<std::string> encoded =
          state->framing.compact_envelopes
              ? state->compact_encoder.Encode(outbound.message)
              : outbound.message.ToMsgpack();
      if (!encoded.ok()) {
        Finish(state, encoded.status());
        return;
      }
      absl::StatusOr<absl::InlinedVector<std::string, 1>> packets =
          SplitOwnedBytesIntoPacketsInline(std::move(*encoded),
                                           outbound.message_id,
                                           state->framing.split_size);
      if (!packets.ok()) {
        Finish(state, packets.status());
        return;
      }
      for (std::string& packet : *packets) {
        absl::Status sent = state->channel->Send(std::move(packet));
        if (!sent.ok()) {
          Finish(state, std::move(sent));
          return;
        }
      }
    }
    MarkActivity(state);
    if (outbound.end != End::kNone) {
      // Send only accepts packets into a transport queue. Wait for that queue
      // to drain before publishing the terminal message as sent.
      while (true) {
        std::uint64_t low_generation = 0;
        {
          thread::MutexLock lock(&state->mu);
          if (state->finished) {
            return;
          }
          low_generation = state->buffered_low_generation;
        }
        absl::StatusOr<size_t> buffered_amount =
            state->channel->BufferedAmount();
        if (!buffered_amount.ok()) {
          Finish(state, buffered_amount.status());
          return;
        }
        if (*buffered_amount == 0) {
          break;
        }
        thread::MutexLock lock(&state->mu);
        if (state->finished) {
          return;
        }
        if (state->buffered_low_generation == low_generation) {
          state->outbound_cv.Wait(&state->mu);
        }
      }
      {
        thread::MutexLock lock(&state->mu);
        state->local_end_sent = outbound.end;
      }
      if (outbound.end == End::kHalfClose) {
        (void)a11::ResolveTask(&state->drain_promise, absl::OkStatus());
      }
      MaybeFinish(state);
      return;
    }
  }
}

absl::Status ChannelWireStream::ReceivePacket(
    const std::shared_ptr<State>& state, std::string packet, bool can_wait) {
  std::optional<std::string> complete;
  {
    thread::MutexLock lock(&state->mu);
    if (state->finished) {
      return absl::OkStatus();
    }
    ABSL_ASSIGN_OR_RETURN(complete, state->reassembler.Feed(std::move(packet)));
  }
  if (!complete) {
    return absl::OkStatus();
  }
  if (complete->size() > state->options.max_single_message_size) {
    return absl::OutOfRangeError(
        "Incoming WireMessage exceeds max_single_message_size");
  }
  {
    thread::MutexLock lock(&state->mu);
    const auto has_room = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(state->mu) {
      return state->incoming.size() <
                 state->options.max_buffered_incoming_messages &&
             (state->incoming.empty() ||
              (state->incoming_bytes <=
                   state->options.max_buffered_incoming_bytes &&
               complete->size() <= state->options.max_buffered_incoming_bytes -
                                       state->incoming_bytes));
    };
    if (!can_wait) {
      if (state->finished) {
        return state->status;
      }
      if (!has_room()) {
        return absl::ResourceExhaustedError(
            "Incoming WireMessage buffer capacity was exceeded");
      }
    } else {
      // One reassembled message is retained by this reader. Await capacity
      // cooperatively; the transport stops reading instead of growing a queue
      // or dropping the connection when application dispatch is slower.
      const thread::WaitResult waited =
          state->room_cv.WaitUntil(&state->mu, [&]() {
            state->mu.AssertHeld();
            return state->finished || has_room();
          });
      if (waited == thread::WaitResult::kCancelled) {
        return absl::CancelledError("WireStream receive admission cancelled");
      }
      if (state->finished) {
        return state->status;
      }
    }
    state->incoming_bytes += complete->size();
    state->incoming.push_back(std::move(*complete));
    if (state->options.message_timeout != absl::InfiniteDuration()) {
      state->last_activity = absl::Now();
    }
  }
  state->incoming_cv.SignalAll();
  return absl::OkStatus();
}

void ChannelWireStream::Receiver(const std::shared_ptr<State>& state) {
  absl::InlinedVector<std::string, 8> batch;
  while (true) {
    batch.clear();
    std::optional<absl::Status> deferred_error;
    {
      thread::MutexLock lock(&state->mu);
      while (state->incoming.empty() && !state->finished &&
             !state->pending_transport_error.has_value()) {
        state->incoming_cv.Wait(&state->mu);
      }
      if (state->finished) {
        return;
      }
      if (state->incoming.empty() &&
          state->pending_transport_error.has_value()) {
        deferred_error = std::move(*state->pending_transport_error);
        state->pending_transport_error.reset();
      } else {
        while (!state->incoming.empty()) {
          batch.push_back(std::move(state->incoming.front()));
          state->incoming.pop_front();
        }
        state->incoming_bytes = 0;
      }
    }
    if (deferred_error.has_value()) {
      Finish(state, std::move(*deferred_error));
      return;
    }
    // Capacity changes must also wake a transport waiting to admit a packet.
    state->room_cv.SignalAll();
    const bool can_batch_actions = batch.size() > 1;
    bool batch_open = false;
    size_t dispatched_in_batch = 0;
    for (size_t i = 0; i < batch.size(); ++i) {
      std::string& bytes = batch[i];
      absl::StatusOr<data::WireMessage> message =
          state->framing.compact_envelopes
              ? state->compact_decoder.Decode(bytes)
              : data::WireMessage::FromMsgpack(bytes);
      if (!message.ok()) {
        if (batch_open) {
          EndSendBatchState(state);
          batch_open = false;
        }
        ForceAbort(state, message.status());
        break;
      }
      MarkActivity(state);
      if (!data::IsHalfCloseMessage(*message)) {
        OnMessage callback;
        bool invalid = false;
        {
          thread::MutexLock lock(&state->mu);
          invalid = state->remote_half_closed || state->remote_aborted;
          callback = state->on_message;
        }
        if (invalid) {
          if (batch_open) {
            EndSendBatchState(state);
            batch_open = false;
          }
          ForceAbort(state, absl::FailedPreconditionError(
                                "Peer sent data after a terminal message"));
          break;
        }
        if (can_batch_actions && !message->actions.empty()) {
          if (!batch_open) {
            BeginSendBatchState(state);
            batch_open = true;
            dispatched_in_batch = 0;
          }
        } else if (batch_open) {
          EndSendBatchState(state);
          batch_open = false;
          dispatched_in_batch = 0;
        }
        const absl::Status callback_status =
            callback(std::move(*message)).Await().status();
        if (!callback_status.ok()) {
          if (batch_open) {
            EndSendBatchState(state);
            batch_open = false;
          }
          ForceAbort(state, callback_status);
          break;
        }
        if (batch_open) {
          ++dispatched_in_batch;
          if (dispatched_in_batch >= 32 && i + 1 < batch.size()) {
            EndSendBatchState(state);
            batch_open = false;
            dispatched_in_batch = 0;
          }
        }
        continue;
      }

      if (batch_open) {
        EndSendBatchState(state);
        batch_open = false;
      }
      absl::StatusOr<data::ByteMap> headers =
          NormalizeWireHeaders(std::move(message->headers));
      if (!headers.ok()) {
        ForceAbort(state, headers.status());
        break;
      }
      const auto abort = headers->find(kAbortStatusHeader);
      if (abort != headers->end()) {
        absl::StatusOr<absl::Status> decoded =
            data::UnpackStatus(abort->second);
        absl::Status status = decoded.ok() ? *decoded : decoded.status();
        if (status.ok()) {
          status = absl::AbortedError(std::string(status.message()));
        }
        {
          thread::MutexLock lock(&state->mu);
          state->remote_aborted = true;
          state->trailers.reset();
          if (state->status.ok()) {
            state->status = status;
          }
        }
        Finish(state);
        return;
      }
      OnMessage callback;
      {
        thread::MutexLock lock(&state->mu);
        state->remote_half_closed = true;
        state->trailers = std::move(*headers);
        callback = state->on_message;
      }
      const absl::Status callback_status =
          callback(std::nullopt).Await().status();
      if (!callback_status.ok()) {
        ForceAbort(state, callback_status);
      } else {
        MaybeFinish(state);
      }
      return;
    }
    if (batch_open) {
      EndSendBatchState(state);
    }
  }
}

void ChannelWireStream::WatchTiming(const std::shared_ptr<State>& state) {
  while (true) {
    absl::Time wake;
    bool deadline_first = false;
    {
      thread::MutexLock lock(&state->mu);
      if (state->finished) {
        return;
      }
      const absl::Time inactivity =
          state->options.message_timeout == absl::InfiniteDuration()
              ? absl::InfiniteFuture()
              : state->last_activity + state->options.message_timeout;
      wake = std::min(state->deadline, inactivity);
      deadline_first = state->deadline <= inactivity;
      if (wake > absl::Now()) {
        state->timing_cv.WaitWithDeadline(&state->mu, wake);
        continue;
      }
    }
    ForceAbort(state,
               deadline_first
                   ? absl::DeadlineExceededError("WireStream deadline exceeded")
                   : absl::DeadlineExceededError(
                         "Timed out waiting for WireStream activity"),
               true);
    return;
  }
}

void ChannelWireStream::DeliverClaimed(const std::shared_ptr<State>& state,
                                       data::WireMessage message,
                                       std::uint64_t message_id) {
  // The same encode, packetise and write the Sender fiber would have done, and
  // the same treatment of a failure: abort the stream.
  absl::Status failure;
  bool wake_outbound = false;
  auto merge_queued =
      [&](data::WireMessage* current) ABSL_EXCLUSIVE_LOCKS_REQUIRED(state->mu) {
        size_t approximate = current->ApproxBytes();
        if (approximate >= kMergeCeilingBytes) {
          return;
        }
        while (!state->outgoing.empty()) {
          const State::Outbound& next = state->outgoing.front();
          if (next.end != End::kNone ||
              next.message.headers != current->headers) {
            break;
          }
          const size_t addition = next.message.ApproxBytes();
          if (approximate + addition > kMergeCeilingBytes) {
            break;
          }
          approximate += addition;
          State::Outbound merged = std::move(state->outgoing.front());
          state->outgoing.pop_front();
          auto& fragments = current->node_fragments;
          fragments.insert(
              fragments.end(),
              std::make_move_iterator(merged.message.node_fragments.begin()),
              std::make_move_iterator(merged.message.node_fragments.end()));
          auto& actions = current->actions;
          actions.insert(
              actions.end(),
              std::make_move_iterator(merged.message.actions.begin()),
              std::make_move_iterator(merged.message.actions.end()));
        }
      };
  {
    thread::MutexLock lock(&state->mu);
    if (!state->outgoing.empty()) {
      merge_queued(&message);
    }
  }
  while (true) {
    absl::StatusOr<std::string> encoded;
    if (state->framing.compact_envelopes) {
      std::string out;
      if (absl::Status s =
              state->compact_encoder.EncodeIntoValidated(message, &out);
          !s.ok()) {
        encoded = std::move(s);
      } else {
        encoded = std::move(out);
      }
    } else {
      auto writer = data::MsgpackWriter::Create();
      if (!writer.ok()) {
        encoded = writer.status();
      } else if (!writer->Reserve(message.EncodedMsgpackSize())) {
        encoded = absl::OutOfRangeError("MessagePack record is too large");
      } else if (absl::Status s = message.ToMsgpackInto(&*writer); !s.ok()) {
        encoded = std::move(s);
      } else {
        encoded = writer->TakeBytes();
      }
    }
    if (!encoded.ok()) {
      failure = encoded.status();
    } else {
      absl::StatusOr<absl::InlinedVector<std::string, 1>> packets =
          SplitOwnedBytesIntoPacketsInline(std::move(*encoded), message_id,
                                           state->framing.split_size);
      if (!packets.ok()) {
        failure = packets.status();
      } else {
        for (std::string& packet : *packets) {
          absl::Status sent = state->channel->Send(std::move(packet));
          if (!sent.ok()) {
            failure = std::move(sent);
            break;
          }
        }
      }
    }
    if (!failure.ok()) {
      thread::MutexLock lock(&state->mu);
      state->sending = false;
      ++state->flush_generation;
      wake_outbound = !state->outgoing.empty();
      break;
    }
    MarkActivity(state);
    bool have_next = false;
    {
      thread::MutexLock lock(&state->mu);
      if (!state->finished && state->send_batch_depth == 0 &&
          !state->outgoing.empty() &&
          state->outgoing.front().end == End::kNone) {
        State::Outbound next = std::move(state->outgoing.front());
        state->outgoing.pop_front();
        message = std::move(next.message);
        message_id = next.message_id;
        if (!state->outgoing.empty()) {
          merge_queued(&message);
        }
        have_next = true;
      } else {
        state->sending = false;
        ++state->flush_generation;
        wake_outbound = !state->outgoing.empty() &&
                        (state->send_batch_depth == 0 ||
                         state->outgoing.front().end != End::kNone);
      }
    }
    if (!have_next) {
      break;
    }
  }
  if (wake_outbound) {
    state->outbound_cv.SignalAll();
  }
  state->flush_cv.SignalAll();
  if (!failure.ok()) {
    // Run this off-thread because Finish invokes the stream's on_done callback,
    // which is user code, and on the fiber path it never ran on a caller of
    // Send.
    a11::Schedule([state, failure = std::move(failure)]() mutable {
      Finish(state, std::move(failure));
    });
    return;
  }
}

void ChannelWireStream::MarkActivity(const std::shared_ptr<State>& state) {
  // Only a stream with a message timeout has anybody to tell.
  if (state->options.message_timeout == absl::InfiniteDuration()) {
    return;
  }
  {
    thread::MutexLock lock(&state->mu);
    state->last_activity = absl::Now();
  }
  // No Notify even then.
}

void ChannelWireStream::ForceAbort(const std::shared_ptr<State>& state,
                                   absl::Status status, bool can_communicate) {
  if (status.ok()) {
    status = absl::InternalError("Invalid OK stream abort");
  }
  absl::StatusOr<std::string> packed = data::PackStatus(status);
  bool finish_now = false;
  {
    thread::MutexLock lock(&state->mu);
    if (state->finished ||
        (can_communicate &&
         (state->remote_aborted || state->local_end == End::kAbort))) {
      return;
    }
    state->status = status;
    state->trailers.reset();
    state->local_end = End::kAbort;
    state->outgoing.clear();
    if (can_communicate && state->open && packed.ok()) {
      data::WireMessage message;
      message.headers.emplace(std::string(kAbortStatusHeader),
                              std::move(*packed));
      // Encoded here only to find out whether it can be, since failing to
      // build the abort frame means there is nothing to send and the stream
      // should just finish. The sender encodes it again for real.
      const bool encodable = state->framing.compact_envelopes
                                 ? message.Validate().ok()
                                 : message.ToMsgpack().ok();
      if (encodable) {
        state->outgoing.push_back(
            State::Outbound{.message = std::move(message),
                            .end = End::kAbort,
                            .message_id = state->next_outgoing_message_id++});
      } else {
        finish_now = true;
      }
    } else {
      finish_now = true;
    }
  }
  Notify(state);
  if (finish_now) {
    Finish(state);
  }
}

void ChannelWireStream::MaybeFinish(const std::shared_ptr<State>& state) {
  bool finish = false;
  {
    thread::MutexLock lock(&state->mu);
    finish =
        state->remote_aborted || state->local_end_sent == End::kAbort ||
        (state->local_end_sent == End::kHalfClose && state->remote_half_closed);
  }
  if (finish) {
    Finish(state);
  }
}

void ChannelWireStream::Finish(const std::shared_ptr<State>& state,
                               std::optional<absl::Status> terminal_error) {
  OnDone callback;
  bool close_channel = terminal_error.has_value();
  obs::Span span;
  absl::Status span_status;
  {
    thread::MutexLock lock(&state->mu);
    if (state->finished) {
      return;
    }
    state->finished = true;
    if (terminal_error.has_value() && state->status.ok()) {
      state->status = *terminal_error;
    }
    close_channel = close_channel || !state->status.ok();
    state->incoming.clear();
    state->incoming_bytes = 0;
    if (!state->done_called && state->on_done) {
      state->done_called = true;
      callback = state->on_done;
    }
    span = std::move(state->span);
    span_status = state->status;
  }
  if (span.IsRecording()) {
    span.SetStatus(span_status);
    span.End();
  }
  (void)a11::ResolveTask(&state->startup_promise,
                         terminal_error.value_or(absl::OkStatus()));
  Notify(state);
  // A clean bidirectional A11 half-close is not itself an acknowledgement that
  // the peer has received our final transport packets.
  if (close_channel) {
    // `close_channel` is only ever set because the status is non-OK, so this is
    // the abort path and a graceful close is the wrong operation: over HTTP it
    // half-closes a connection whose other half the peer still holds, and the.
    (void)state->channel->Abort(span_status.ok()
                                    ? absl::CancelledError("WireStream aborted")
                                    : span_status);
  }
  if (callback) {
    const absl::Status callback_status = callback().Await().status();
    if (!callback_status.ok()) {
      thread::MutexLock lock(&state->mu);
      if (state->status.ok()) {
        state->status = callback_status;
      }
    }
  }
}

}  // namespace a11::net
