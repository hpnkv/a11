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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/wire_stream.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::net {
namespace {

enum class End { kNone, kHalfClose, kAbort };

constexpr size_t kMaxQueuedMessages = 1024;
constexpr size_t kMaxQueuedBytes = kMaxSingleMessageSize;
// Merged frames stay small on purpose.
constexpr size_t kMergeCeilingBytes = 64 * 1024;

absl::Status InvokeMessageCallback(const OnMessage& callback,
                                   std::optional<data::WireMessage> message) {
  // Unguarded on purpose: StartEndpoint adopts both callbacks through
  // net/internal/exception_guarded_callbacks.h, so by the time either is
  // invoked a raised exception has already become the failed Task this awaits.
  a11::Task task = callback(std::move(message));
  return task.Await().status();
}

absl::Status InvokeDoneCallback(const OnDone& callback) {
  a11::Task task = callback();
  return task.Await().status();
}

}  // namespace

struct InProcessWireStream::State {
  struct Outbound {
    data::WireMessage message;
    size_t bytes = 0;
    End end = End::kNone;
  };

  State(WireStreamOptions stream_options, std::string stream_id)
      : options(stream_options),
        id(std::move(stream_id)),
        deadline(options.deadline),
        terminal_future(terminal_promise.future()),
        done_future(done_promise.future()) {}

  ~State() {
    terminal_promise.Abandon();
    done_promise.Abandon();
  }

  const WireStreamOptions options;
  const std::string id;
  // Wired once by CreatePair before either endpoint is published.
  std::weak_ptr<State> peer;
  mutable thread::Mutex mu;
  // One condition variable per thing that is waited for, rather than one per
  // endpoint. Split, each change reaches only the fiber whose predicate it can
  // make true.
  thread::CondVar outbound_cv;  // Sender, for something to send.
  thread::CondVar incoming_cv;  // Receiver, for something to deliver.
  thread::CondVar room_cv;      // The peer's Sender, for buffer room.
  stores::internal::CompactFifo<Outbound> outbound ABSL_GUARDED_BY(mu);
  size_t outbound_bytes ABSL_GUARDED_BY(mu) = 0;

  struct Incoming {
    data::WireMessage value;
    size_t bytes = 0;

    [[nodiscard]] size_t size() const { return bytes; }
  };

  stores::internal::SmallFifo<Incoming, 1> incoming ABSL_GUARDED_BY(mu);
  size_t incoming_bytes ABSL_GUARDED_BY(mu) = 0;
  // Set while somebody is delivering a message that is no longer in `outbound`:
  // either Sender, or the thread that called Send and took the fast path.
  bool sending ABSL_GUARDED_BY(mu) = false;
  // Set once the lazy Sender fiber has been spawned. Sender runs at most once
  // per endpoint lifetime and only exits when the stream is finished or no
  // further outbound delivery is possible.
  bool sender_running ABSL_GUARDED_BY(mu) = false;

  bool started ABSL_GUARDED_BY(mu) = false;
  bool transport_finished ABSL_GUARDED_BY(mu) = false;
  End local_end ABSL_GUARDED_BY(mu) = End::kNone;
  End local_end_sent ABSL_GUARDED_BY(mu) = End::kNone;
  bool half_close_requested ABSL_GUARDED_BY(mu) = false;
  bool remote_half_closed ABSL_GUARDED_BY(mu) = false;
  bool remote_half_close_delivered ABSL_GUARDED_BY(mu) = false;
  bool remote_aborted ABSL_GUARDED_BY(mu) = false;
  bool implementation_aborted ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  std::optional<data::ByteMap> trailers ABSL_GUARDED_BY(mu);
  OnMessage on_message ABSL_GUARDED_BY(mu);
  OnDone on_done ABSL_GUARDED_BY(mu);
  bool done_called ABSL_GUARDED_BY(mu) = false;

  absl::Time deadline ABSL_GUARDED_BY(mu);
  absl::Time last_activity ABSL_GUARDED_BY(mu) = absl::InfinitePast();
  thread::Timer timing_timer ABSL_GUARDED_BY(mu);
  absl::Time armed_wake ABSL_GUARDED_BY(mu) = absl::InfiniteFuture();
  uint64_t timer_generation ABSL_GUARDED_BY(mu) = 0;
  const a11::SharedPromise<a11::Unit> terminal_promise;
  const a11::Task terminal_future;
  const a11::SharedPromise<a11::Unit> done_promise;
  const a11::Task done_future;
  // Span covering this endpoint. Both endpoints share the stream id, so its
  // trace groups the two sides of the stream.
  obs::Span span ABSL_GUARDED_BY(mu);

  bool MaybeClaimSenderLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (!started || transport_finished || sender_running || outbound.empty()) {
      return false;
    }
    sender_running = true;
    return true;
  }
};

absl::StatusOr<InProcessWireStream::Pair> InProcessWireStream::CreatePair(
    std::optional<WireStreamOptions> options,
    std::optional<WireStreamOptions> first_options,
    std::optional<WireStreamOptions> second_options,
    std::string preassigned_id) {
  if (options.has_value() &&
      (first_options.has_value() || second_options.has_value())) {
    return absl::InvalidArgumentError(
        "Supply shared options or endpoint-specific options, not both");
  }
  if (options.has_value()) {
    first_options = options;
    second_options = options;
  }
  first_options = first_options.value_or(WireStreamOptions{});
  second_options = second_options.value_or(WireStreamOptions{});
  ABSL_RETURN_IF_ERROR(first_options->Validate());
  ABSL_RETURN_IF_ERROR(second_options->Validate());
  const std::string id =
      preassigned_id.empty() ? NewStreamId() : std::move(preassigned_id);
  auto first_state = std::make_shared<State>(*first_options, id);
  auto second_state = std::make_shared<State>(*second_options, id);
  first_state->peer = second_state;
  second_state->peer = first_state;
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<InProcessWireStream> first,
                        CreateShared(first_state));
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<InProcessWireStream> second,
                        CreateShared(second_state));
  if (first_options->deadline <= absl::Now()) {
    ForceAbort(first_state,
               absl::DeadlineExceededError("WireStream deadline exceeded"));
  }
  if (second_options->deadline <= absl::Now()) {
    ForceAbort(second_state,
               absl::DeadlineExceededError("WireStream deadline exceeded"));
  }
  return Pair{std::move(first), std::move(second)};
}

absl::Status InProcessWireStream::Send(data::WireMessage message) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  const size_t message_bytes = message.ApproxBytes();
  if (message_bytes > state_->options.max_single_message_size) {
    return absl::OutOfRangeError(
        "Outgoing local WireMessage exceeds the size limit");
  }
  bool claimed = false;
  bool queued = false;
  bool spawn_sender = false;
  if (const std::shared_ptr<State> peer = state_->peer.lock()) {
    thread::MutexLock peer_lock(&peer->mu);
    if (peer->local_end == End::kAbort) {
      return absl::FailedPreconditionError(
          "The opposite side has aborted the stream");
    }
  }

  End end = End::kNone;
  if (data::IsHalfCloseMessage(message)) {
    ABSL_ASSIGN_OR_RETURN(data::ByteMap headers,
                          NormalizeWireHeaders(std::move(message.headers)));
    message.headers = std::move(headers);
    end = message.headers.find(kAbortStatusHeader) != message.headers.end()
              ? End::kAbort
              : End::kHalfClose;
  }
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->remote_aborted) {
      return absl::FailedPreconditionError(
          "The opposite side has aborted the stream");
    }
    if (state_->local_end != End::kNone) {
      return absl::FailedPreconditionError(
          "This endpoint has already half-closed or aborted");
    }
    if (state_->transport_finished) {
      return absl::FailedPreconditionError("The transport has finished");
    }
    const bool can_coalesce_back =
        end == End::kNone && !state_->outbound.empty() &&
        state_->outbound.back().end == End::kNone &&
        state_->outbound.back().message.headers == message.headers &&
        state_->outbound.back().bytes < kMergeCeilingBytes &&
        message_bytes <= kMergeCeilingBytes - state_->outbound.back().bytes;
    if (end == End::kNone && (!state_->outbound.empty() || state_->sending)) {
      if (!can_coalesce_back && state_->outbound.size() >= kMaxQueuedMessages) {
        return absl::ResourceExhaustedError(
            "Local WireStream outgoing message limit exceeded");
      }
      const size_t remaining =
          kMaxQueuedBytes - std::min(kMaxQueuedBytes, state_->outbound_bytes);
      if (message_bytes > remaining) {
        return absl::ResourceExhaustedError(
            "Local WireStream outgoing byte limit exceeded");
      }
    }
    if (state_->deadline <= absl::Now()) {
      // Abort outside the lock below.
    } else {
      state_->local_end = end;
      if (end == End::kHalfClose) {
        state_->half_close_requested = true;
      }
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
             {"a11.wire.bytes", absl::StrCat(message_bytes)}});
      }
      // Deliver on this thread when there is nothing to get in the way. The
      // Sender fiber exists for the two things a caller of Send must not do:
      if (end == End::kNone && state_->outbound.empty() && !state_->sending) {
        state_->sending = true;
        claimed = true;
      } else if (can_coalesce_back) {
        State::Outbound& back = state_->outbound.back();
        auto& fragments = back.message.node_fragments;
        fragments.insert(
            fragments.end(),
            std::make_move_iterator(message.node_fragments.begin()),
            std::make_move_iterator(message.node_fragments.end()));
        auto& actions = back.message.actions;
        actions.insert(actions.end(),
                       std::make_move_iterator(message.actions.begin()),
                       std::make_move_iterator(message.actions.end()));
        back.bytes += message_bytes;
        state_->outbound_bytes += message_bytes;
        queued = true;
        spawn_sender = state_->MaybeClaimSenderLocked();
      } else {
        state_->outbound.push_back(State::Outbound{
            .message = std::move(message), .bytes = message_bytes, .end = end});
        state_->outbound_bytes += message_bytes;
        queued = true;
        spawn_sender = state_->MaybeClaimSenderLocked();
      }
    }
  }
  if (queued) {
    if (spawn_sender) {
      a11::Schedule([state = state_]() { Sender(state); });
    } else {
      state_->outbound_cv.SignalAll();
    }
    return absl::OkStatus();
  }
  if (claimed) {
    // `claimed` and `queued` are mutually exclusive; only the queueing arm
    // moves `message`. NOLINTNEXTLINE(bugprone-use-after-move)
    DeliverClaimed(state_, std::move(message));
    return absl::OkStatus();
  }
  ForceAbort(state_,
             absl::DeadlineExceededError("WireStream deadline exceeded"));
  return absl::FailedPreconditionError("WireStream deadline exceeded");
}

void InProcessWireStream::DeliverClaimed(const std::shared_ptr<State>& state,
                                         data::WireMessage message) {
  // Everything that can fail or has to wait puts the message back and lets
  // Sender do it: it is the only place that may block, and the only place that
  // turns a delivery failure into an abort.
  bool delivered = false;
  std::shared_ptr<State> peer;
  const size_t bytes = message.ApproxBytes();
  peer = state->peer.lock();
  if (peer != nullptr) {
    thread::MutexLock peer_lock(&peer->mu);
    if (!peer->transport_finished &&
        peer->incoming.size() < peer->options.max_buffered_incoming_messages &&
        (peer->incoming_bytes == 0 ||
         (peer->incoming_bytes <= peer->options.max_buffered_incoming_bytes &&
          bytes <= peer->options.max_buffered_incoming_bytes -
                       peer->incoming_bytes))) {
      peer->incoming_bytes += bytes;
      peer->incoming.push_back(State::Incoming{std::move(message), bytes});
      message = {};
      delivered = true;
    }
  }
  if (delivered) {
    peer->incoming_cv.SignalAll();
  }
  bool wake_outbound = false;
  bool spawn_sender = false;
  {
    thread::MutexLock lock(&state->mu);
    state->sending = false;
    if (!delivered) {
      // The front, not the back: this message was ahead of anything queued
      // while the claim was held.
      state->outbound.push_front(State::Outbound{
          .message = std::move(message), .bytes = bytes, .end = End::kNone});
      state->outbound_bytes += bytes;
    }
    spawn_sender = state->MaybeClaimSenderLocked();
    wake_outbound = !spawn_sender && !state->outbound.empty();
  }
  if (spawn_sender) {
    a11::Schedule([state]() { Sender(state); });
  } else if (wake_outbound) {
    state->outbound_cv.SignalAll();
  }
  if (delivered) {
    MarkActivity(state, peer);
  }
}

a11::Task InProcessWireStream::Start(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(std::move(on_message), std::move(on_done));
}

a11::Task InProcessWireStream::Accept(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(std::move(on_message), std::move(on_done));
}

a11::Task InProcessWireStream::StartEndpoint(OnMessage on_message,
                                             OnDone on_done) {
  if (!on_message || !on_done) {
    return a11::FailedTask(
        absl::InvalidArgumentError("on_message and on_done must be callable"));
  }
  bool expired = false;
  bool spawn_sender = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->started) {
      return a11::FailedTask(
          absl::FailedPreconditionError("The stream has already been started"));
    }
    state_->started = true;
    // Guarded on the way in, so the Receiver fiber can invoke them without a
    // try of its own -- see net/internal/exception_guarded_callbacks.h.
    state_->on_message = internal::GuardOnMessage(std::move(on_message));
    state_->on_done = internal::GuardOnDone(std::move(on_done));
    state_->last_activity = absl::Now();
    expired = state_->deadline <= absl::Now();
    state_->span = obs::Tracer::StartRootSpan(
        "a11.wire_stream", obs::SpanKind::kInternal, state_->id);
    if (state_->span.IsRecording()) {
      state_->span.SetAttribute("a11.stream.id", state_->id);
    }
    spawn_sender = state_->MaybeClaimSenderLocked();
  }
  if (spawn_sender) {
    a11::Schedule([state = state_]() { Sender(state); });
  }
  a11::Schedule([state = state_]() { Receiver(state); });
  if (expired) {
    ForceAbort(state_,
               absl::DeadlineExceededError("WireStream deadline exceeded"));
  } else {
    ArmTimingTimer(state_);
  }
  return a11::ReadyTask();
}

absl::Status InProcessWireStream::HalfClose(data::ByteMap trailers) {
  ABSL_ASSIGN_OR_RETURN(data::ByteMap normalized,
                        NormalizeWireHeaders(std::move(trailers)));
  bool queued = false;
  bool spawn_sender = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->deadline <= absl::Now()) {
      // Force the deadline abort after releasing the lock.
    } else if (state_->local_end != End::kNone || state_->remote_aborted ||
               state_->transport_finished) {
      return absl::OkStatus();
    } else {
      state_->local_end = End::kHalfClose;
      state_->half_close_requested = true;
      auto message = data::MakeHalfCloseMessage(std::move(normalized));
      const size_t bytes = message.ApproxBytes();
      state_->outbound.push_back(State::Outbound{.message = std::move(message),
                                                 .bytes = bytes,
                                                 .end = End::kHalfClose});
      state_->outbound_bytes += bytes;
      queued = true;
      spawn_sender = state_->MaybeClaimSenderLocked();
    }
  }
  if (queued) {
    if (spawn_sender) {
      a11::Schedule([state = state_]() { Sender(state); });
    } else {
      state_->outbound_cv.SignalAll();
    }
    return absl::OkStatus();
  }
  ForceAbort(state_,
             absl::DeadlineExceededError("WireStream deadline exceeded"));
  return absl::OkStatus();
}

a11::Task InProcessWireStream::DrainOutgoingMessages() {
  thread::MutexLock lock(&state_->mu);
  if (!state_->half_close_requested) {
    return a11::FailedTask(absl::FailedPreconditionError(
        "DrainOutgoingMessages requires HalfClose first"));
  }
  if (state_->local_end_sent == End::kHalfClose) {
    return a11::ReadyTask();
  }
  if (!state_->started) {
    return a11::FailedTask(absl::FailedPreconditionError(
        "The stream must be started before drain"));
  }
  return state_->terminal_future;
}

absl::Status InProcessWireStream::Abort(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Abort status must be non-OK");
  }
  ABSL_ASSIGN_OR_RETURN(std::string encoded, data::PackStatus(status));
  bool queued = false;
  bool spawn_sender = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->deadline <= absl::Now()) {
      // Force deadline status below.
    } else if (state_->local_end != End::kNone || state_->remote_aborted ||
               state_->transport_finished) {
      return absl::OkStatus();
    } else {
      state_->status = absl::AbortedError(std::string(status.message()));
      state_->local_end = End::kAbort;
      data::WireMessage message;
      message.headers.emplace(std::string(kAbortStatusHeader),
                              std::move(encoded));
      const size_t bytes = message.ApproxBytes();
      state_->outbound.push_back(State::Outbound{
          .message = std::move(message), .bytes = bytes, .end = End::kAbort});
      state_->outbound_bytes += bytes;
      queued = true;
      spawn_sender = state_->MaybeClaimSenderLocked();
    }
  }
  if (queued) {
    if (spawn_sender) {
      a11::Schedule([state = state_]() { Sender(state); });
    } else {
      state_->outbound_cv.SignalAll();
    }
    return absl::OkStatus();
  }
  ForceAbort(state_,
             absl::DeadlineExceededError("WireStream deadline exceeded"));
  return absl::OkStatus();
}

absl::Status InProcessWireStream::SetDeadline(absl::Time deadline) {
  bool expired = false;
  bool started = false;
  {
    thread::MutexLock lock(&state_->mu);
    state_->deadline = deadline;
    started = state_->started && !state_->transport_finished;
    expired = deadline <= absl::Now();
  }
  if (expired) {
    ForceAbort(state_,
               absl::DeadlineExceededError("WireStream deadline exceeded"));
  } else if (started) {
    ArmTimingTimer(state_);
  }
  return absl::OkStatus();
}

a11::Task InProcessWireStream::Done() const {
  return state_->done_future;
}

absl::Time InProcessWireStream::deadline() const {
  thread::MutexLock lock(&state_->mu);
  return state_->deadline;
}

absl::Status InProcessWireStream::GetStatus() const {
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    expired = state_->deadline <= absl::Now() &&
              state_->local_end == End::kNone && !state_->transport_finished;
  }
  if (expired) {
    ForceAbort(state_,
               absl::DeadlineExceededError("WireStream deadline exceeded"));
  }
  thread::MutexLock lock(&state_->mu);
  return state_->status;
}

std::optional<data::ByteMap> InProcessWireStream::GetTrailers() const {
  thread::MutexLock lock(&state_->mu);
  return state_->trailers;
}

std::string InProcessWireStream::GetId() const {
  return state_->id;
}

void* absl_nullable InProcessWireStream::GetImpl() const {
  return nullptr;
}

void InProcessWireStream::Sender(const std::shared_ptr<State>& state) {
  // Holds `State::sending` while this Sender is delivering one message, and
  // wakes Sender again on the way out if more arrived meanwhile. Local, because
  // State is this class's own business.
  class Claim {
   public:
    explicit Claim(const std::shared_ptr<State>& state) : state_(state) {}

    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;

    ~Claim() {
      bool wake = false;
      {
        thread::MutexLock lock(&state_->mu);
        state_->sending = false;
        wake = !state_->outbound.empty();
      }
      if (wake) {
        state_->outbound_cv.SignalAll();
      }
    }

   private:
    const std::shared_ptr<State>& state_;
  };

  while (true) {
    State::Outbound outbound;
    {
      thread::MutexLock lock(&state->mu);
      // `sending` means a Send is delivering the message that was at the front,
      // and popping the next one now would put it on the wire first.
      while ((state->outbound.empty() || state->sending) &&
             !state->transport_finished) {
        state->outbound_cv.Wait(&state->mu);
      }
      if (state->transport_finished) {
        return;
      }
      outbound = std::move(state->outbound.front());
      state->outbound.pop_front();
      state->outbound_bytes -= outbound.bytes;
      if (state->implementation_aborted && outbound.end != End::kAbort) {
        continue;
      }

      // Fold in whatever is already waiting behind it. An action costs `3 + 2 x
      // ports` wire messages and most carry three bytes of status -- a dispatch
      // status, a completion status, one `a11-close` marker per output port.
      if (outbound.end == End::kNone && outbound.bytes < kMergeCeilingBytes) {
        size_t approximate = outbound.bytes;
        while (!state->outbound.empty()) {
          const State::Outbound& next = state->outbound.front();
          if (next.end != End::kNone ||
              next.message.headers != outbound.message.headers) {
            break;
          }
          const size_t addition = next.bytes;
          if (approximate + addition > kMergeCeilingBytes) {
            break;
          }
          approximate += addition;
          State::Outbound merged = std::move(state->outbound.front());
          state->outbound.pop_front();
          state->outbound_bytes -= addition;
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
      // Claimed as the last thing under the lock: from here until the release
      // below, no Send may deliver ahead of this message. See Send.
      state->sending = true;
    }
    // Releases the claim however this iteration ends -- delivered, abandoned on
    // an encode failure, or returning for good.
    const Claim claim(state);

    const size_t bytes = outbound.message.ApproxBytes();
    State::Incoming payload{std::move(outbound.message), bytes};
    std::shared_ptr<State> peer = state->peer.lock();
    if (peer == nullptr) {
      ForceAbort(state, absl::InternalError("In-process stream has no peer"));
      return;
    }
    absl::Status send_status;
    {
      thread::MutexLock peer_lock(&peer->mu);
      while (
          !peer->transport_finished &&
          (peer->incoming.size() >=
               peer->options.max_buffered_incoming_messages ||
           (peer->incoming_bytes != 0 &&
            (peer->incoming_bytes > peer->options.max_buffered_incoming_bytes ||
             payload.size() > peer->options.max_buffered_incoming_bytes -
                                  peer->incoming_bytes)))) {
        peer->room_cv.Wait(&peer->mu);
      }
      if (peer->transport_finished) {
        send_status = absl::UnavailableError("In-process peer has closed");
      } else {
        peer->incoming_bytes += payload.size();
        peer->incoming.push_back(std::move(payload));
      }
    }
    if (!send_status.ok()) {
      ForceAbort(state, send_status);
      return;
    }
    peer->incoming_cv.SignalAll();
    MarkActivity(state, peer);

    if (outbound.end != End::kNone) {
      {
        thread::MutexLock lock(&state->mu);
        state->local_end_sent = outbound.end;
      }
      a11::ResolveTask(&state->terminal_promise, absl::OkStatus())
          .IgnoreError();
      MaybeFinish(state);
      return;
    }
  }
}

void InProcessWireStream::Receiver(const std::shared_ptr<State>& state) {
  while (true) {
    State::Incoming payload;
    {
      thread::MutexLock lock(&state->mu);
      while (state->incoming.empty() && !state->transport_finished) {
        state->incoming_cv.Wait(&state->mu);
      }
      if (state->transport_finished) {
        return;
      }
      payload = std::move(state->incoming.front());
      state->incoming.pop_front();
      state->incoming_bytes -= payload.size();
    }
    state->room_cv.SignalAll();
    if (payload.size() > state->options.max_single_message_size) {
      ForceAbort(state, absl::OutOfRangeError(
                            "Incoming WireMessage exceeds the size limit"));
      return;
    }
    data::WireMessage message = std::move(payload.value);
    MarkActivity(state, state->peer.lock());
    if (!data::IsHalfCloseMessage(message)) {
      OnMessage callback;
      bool data_after_terminal = false;
      {
        thread::MutexLock lock(&state->mu);
        if (state->remote_half_closed || state->remote_aborted) {
          data_after_terminal = true;
        } else {
          callback = state->on_message;
        }
      }
      if (data_after_terminal) {
        ForceAbort(state, absl::FailedPreconditionError(
                              "Peer sent data after a terminal message"));
        return;
      }
      const absl::Status callback_status =
          InvokeMessageCallback(callback, std::move(message));
      if (!callback_status.ok()) {
        ForceAbort(state, callback_status);
        return;
      }
      continue;
    }

    absl::StatusOr<data::ByteMap> headers =
        NormalizeWireHeaders(std::move(message.headers));
    if (!headers.ok()) {
      ForceAbort(state, headers.status());
      return;
    }
    const auto abort = headers->find(kAbortStatusHeader);
    if (abort != headers->end()) {
      absl::StatusOr<absl::Status> remote_status =
          data::UnpackStatus(abort->second);
      absl::Status recorded =
          remote_status.ok() ? *remote_status : remote_status.status();
      if (recorded.ok()) {
        recorded = absl::AbortedError(std::string(recorded.message()));
      }
      {
        thread::MutexLock lock(&state->mu);
        state->remote_aborted = true;
        state->trailers.reset();
        if (state->status.ok()) {
          state->status = recorded;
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
        InvokeMessageCallback(callback, std::nullopt);
    if (!callback_status.ok()) {
      ForceAbort(state, callback_status);
      return;
    }
    {
      thread::MutexLock lock(&state->mu);
      state->remote_half_close_delivered = true;
    }
    MaybeFinish(state);
    return;
  }
}

void InProcessWireStream::ArmTimingTimer(const std::shared_ptr<State>& state) {
  thread::Timer old_timer;
  absl::Time wake = absl::InfiniteFuture();
  uint64_t generation = 0;
  bool should_arm = false;
  bool expired = false;
  bool deadline_is_first = false;
  {
    thread::MutexLock lock(&state->mu);
    if (!state->started || state->transport_finished) {
      old_timer = std::move(state->timing_timer);
      state->armed_wake = absl::InfiniteFuture();
      ++state->timer_generation;
      return;
    }
    const absl::Time inactivity =
        state->options.message_timeout == absl::InfiniteDuration()
            ? absl::InfiniteFuture()
            : state->last_activity + state->options.message_timeout;
    wake = std::min(state->deadline, inactivity);
    deadline_is_first = state->deadline <= inactivity;
    if (wake == absl::InfiniteFuture()) {
      old_timer = std::move(state->timing_timer);
      state->armed_wake = absl::InfiniteFuture();
      ++state->timer_generation;
      return;
    }
    if (wake <= absl::Now()) {
      old_timer = std::move(state->timing_timer);
      state->armed_wake = absl::InfiniteFuture();
      ++state->timer_generation;
      expired = true;
    } else if (!state->timing_timer.Active() || wake != state->armed_wake) {
      old_timer = std::move(state->timing_timer);
      state->armed_wake = wake;
      generation = ++state->timer_generation;
      should_arm = true;
    }
  }
  old_timer.Cancel();

  if (expired) {
    const absl::Status status =
        deadline_is_first
            ? absl::DeadlineExceededError("WireStream deadline exceeded")
            : absl::DeadlineExceededError(
                  "Timed out waiting for WireStream activity");
    ForceAbort(state, status);
    return;
  }
  if (!should_arm) {
    return;
  }

  std::weak_ptr<State> weak_state = state;
  thread::Timer new_timer = thread::ScheduleAt(
      wake, [weak_state = std::move(weak_state), generation] {
        OnTimingFired(weak_state, generation);
      });
  {
    thread::MutexLock lock(&state->mu);
    if (!state->transport_finished && state->timer_generation == generation) {
      state->timing_timer = std::move(new_timer);
    }
  }
  // If superseded or finished concurrently, ~Timer() cancels `new_timer`
  // outside `state->mu`.
}

void InProcessWireStream::OnTimingFired(const std::weak_ptr<State>& weak_state,
                                        uint64_t generation) {
  const std::shared_ptr<State> state = weak_state.lock();
  if (state == nullptr) {
    return;
  }
  bool expired = false;
  bool rearm = false;
  bool deadline_is_first = false;
  thread::Timer old_timer;
  {
    thread::MutexLock lock(&state->mu);
    if (state->transport_finished || state->timer_generation != generation) {
      return;
    }
    old_timer = std::move(state->timing_timer);
    state->armed_wake = absl::InfiniteFuture();
    const absl::Time inactivity =
        state->options.message_timeout == absl::InfiniteDuration()
            ? absl::InfiniteFuture()
            : state->last_activity + state->options.message_timeout;
    const absl::Time wake = std::min(state->deadline, inactivity);
    deadline_is_first = state->deadline <= inactivity;
    if (wake == absl::InfiniteFuture()) {
      return;
    }
    if (wake <= absl::Now()) {
      expired = true;
    } else {
      rearm = true;
    }
  }
  old_timer.Cancel();

  if (expired) {
    const absl::Status status =
        deadline_is_first
            ? absl::DeadlineExceededError("WireStream deadline exceeded")
            : absl::DeadlineExceededError(
                  "Timed out waiting for WireStream activity");
    ForceAbort(state, status);
    return;
  }
  if (rearm) {
    ArmTimingTimer(state);
  }
}

void InProcessWireStream::MarkActivity(const std::shared_ptr<State>& first,
                                       const std::shared_ptr<State>& second) {
  // Only an endpoint with a message timeout has anybody to tell.
  const bool wanted =
      (first && first->options.message_timeout != absl::InfiniteDuration()) ||
      (second && second->options.message_timeout != absl::InfiniteDuration());
  if (!wanted) {
    return;
  }
  const absl::Time now = absl::Now();
  if (first && first->options.message_timeout != absl::InfiniteDuration()) {
    thread::MutexLock lock(&first->mu);
    first->last_activity = now;
  }
  if (second && second != first &&
      second->options.message_timeout != absl::InfiniteDuration()) {
    thread::MutexLock lock(&second->mu);
    second->last_activity = now;
  }
}

bool InProcessWireStream::ForceAbort(const std::shared_ptr<State>& state,
                                     absl::Status status) {
  if (status.ok()) {
    status = absl::InternalError("Invalid OK transport abort");
  }
  absl::StatusOr<std::string> encoded = data::PackStatus(status);
  if (!encoded.ok()) {
    status = encoded.status();
    encoded = data::PackStatus(status);
    if (!encoded.ok()) {
      return false;
    }
  }
  bool spawn_sender = false;
  {
    thread::MutexLock lock(&state->mu);
    if (state->transport_finished || state->remote_aborted ||
        state->local_end == End::kAbort) {
      return false;
    }
    state->status = status;
    state->trailers.reset();
    state->local_end = End::kAbort;
    state->implementation_aborted = true;
    if (state->local_end_sent == End::kNone) {
      state->outbound.clear();
      state->outbound_bytes = 0;
      data::WireMessage message;
      message.headers.emplace(std::string(kAbortStatusHeader),
                              std::move(*encoded));
      const size_t bytes = message.ApproxBytes();
      state->outbound.push_back(State::Outbound{
          .message = std::move(message), .bytes = bytes, .end = End::kAbort});
      state->outbound_bytes = bytes;
    }
    spawn_sender = state->MaybeClaimSenderLocked();
  }
  if (spawn_sender) {
    a11::Schedule([state]() { Sender(state); });
  } else {
    state->outbound_cv.SignalAll();
  }
  return true;
}

void InProcessWireStream::MaybeFinish(const std::shared_ptr<State>& state) {
  bool finish = false;
  {
    thread::MutexLock lock(&state->mu);
    finish = state->remote_aborted || state->local_end_sent == End::kAbort ||
             (state->local_end_sent == End::kHalfClose &&
              state->remote_half_close_delivered);
  }
  if (finish) {
    Finish(state);
  }
}

void InProcessWireStream::Finish(const std::shared_ptr<State>& state) {
  OnDone callback;
  obs::Span span;
  absl::Status span_status;
  thread::Timer timing_timer;
  {
    thread::MutexLock lock(&state->mu);
    if (state->transport_finished) {
      return;
    }
    state->transport_finished = true;
    ++state->timer_generation;
    state->armed_wake = absl::InfiniteFuture();
    timing_timer = std::move(state->timing_timer);
    state->outbound.clear();
    state->outbound_bytes = 0;
    state->incoming.clear();
    state->incoming_bytes = 0;
    if (!state->done_called && state->on_done) {
      state->done_called = true;
      callback = state->on_done;
    }
    span = std::move(state->span);
    span_status = state->status;
  }
  timing_timer.Cancel();
  state->outbound_cv.SignalAll();
  state->incoming_cv.SignalAll();
  state->room_cv.SignalAll();
  if (span.IsRecording()) {
    span.SetStatus(span_status);
    span.End();
  }
  const absl::Status callback_status =
      callback ? InvokeDoneCallback(callback) : absl::OkStatus();
  if (!callback_status.ok()) {
    thread::MutexLock lock(&state->mu);
    if (state->status.ok()) {
      state->status = callback_status;
    }
  }
  a11::ResolveTask(&state->done_promise, callback_status).IgnoreError();
}

}  // namespace a11::net
