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

#include "a11/stores/redis_chunk_store.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_set.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "a11/stores/redis_chunk_store_script.h"
#include "redis/client.h"
#include "redis/key.h"
#include "redis/reply.h"
#include "redis/script.h"
#include "thread/boost_primitives.h"

namespace a11::stores {
namespace {

constexpr size_t kMaximumLuaNextBatch = 1024;
constexpr std::string_view kTombstoneReference = "__tombstone__";

const redis::TrustedScript& ChunkStoreScript() {
  static const absl::NoDestructor<redis::TrustedScript> script(
      redis::TrustedScript::FromConstexprView<internal::kRedisChunkStoreScript>(
          {.name = "a11_redis_chunk_store",
           .replay_policy = redis::ReplayPolicy::kSafeBeforeExecution,
           .read_only = false,
           .expected_key_count = 6}));
  return *script;
}

absl::Status ProtocolError(std::string_view message) {
  return absl::DataLossError(
      absl::StrCat("Invalid RedisChunkStore reply: ", message));
}

absl::Status ScriptFailure(std::string_view code, std::string_view message) {
  absl::StatusCode status_code = absl::StatusCode::kUnknown;
  if (code == "CANCELLED") {
    status_code = absl::StatusCode::kCancelled;
  } else if (code == "UNKNOWN") {
    status_code = absl::StatusCode::kUnknown;
  } else if (code == "INVALID_ARGUMENT") {
    status_code = absl::StatusCode::kInvalidArgument;
  } else if (code == "DEADLINE_EXCEEDED") {
    status_code = absl::StatusCode::kDeadlineExceeded;
  } else if (code == "NOT_FOUND") {
    status_code = absl::StatusCode::kNotFound;
  } else if (code == "ALREADY_EXISTS") {
    status_code = absl::StatusCode::kAlreadyExists;
  } else if (code == "PERMISSION_DENIED") {
    status_code = absl::StatusCode::kPermissionDenied;
  } else if (code == "RESOURCE_EXHAUSTED") {
    status_code = absl::StatusCode::kResourceExhausted;
  } else if (code == "FAILED_PRECONDITION") {
    status_code = absl::StatusCode::kFailedPrecondition;
  } else if (code == "ABORTED") {
    status_code = absl::StatusCode::kAborted;
  } else if (code == "OUT_OF_RANGE") {
    status_code = absl::StatusCode::kOutOfRange;
  } else if (code == "UNIMPLEMENTED") {
    status_code = absl::StatusCode::kUnimplemented;
  } else if (code == "INTERNAL") {
    status_code = absl::StatusCode::kInternal;
  } else if (code == "UNAVAILABLE") {
    status_code = absl::StatusCode::kUnavailable;
  } else if (code == "DATA_LOSS") {
    status_code = absl::StatusCode::kDataLoss;
  } else if (code == "UNAUTHENTICATED") {
    status_code = absl::StatusCode::kUnauthenticated;
  } else {
    return ProtocolError(absl::StrCat("unknown script status code ", code));
  }
  return {status_code, std::string(message)};
}

absl::StatusOr<std::string_view> StringAt(
    const std::vector<redis::Reply>& values, size_t index) {
  if (index >= values.size()) {
    return ProtocolError("a required array element is missing");
  }
  absl::StatusOr<std::string_view> value = values[index].AsStringView();
  if (!value.ok()) {
    return ProtocolError(
        absl::StrCat("array element ", index, " is not a string"));
  }
  return *value;
}

absl::StatusOr<const std::vector<redis::Reply>*> ResultElements(
    const redis::Reply& reply) {
  absl::StatusOr<const std::vector<redis::Reply>*> elements =
      reply.AsElements();
  if (!elements.ok()) {
    return ProtocolError("top-level value is not an array");
  }
  if ((*elements)->empty()) {
    return ProtocolError("top-level array is empty");
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view tag, StringAt(**elements, 0));
  if (tag != "error") {
    return *elements;
  }
  if ((*elements)->size() != 3) {
    return ProtocolError("script error does not have three fields");
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view code, StringAt(**elements, 1));
  ABSL_ASSIGN_OR_RETURN(std::string_view message, StringAt(**elements, 2));
  return ScriptFailure(code, message);
}

template <typename T>
absl::StatusOr<T> ParseUnsigned(std::string_view value,
                                std::string_view field) {
  static_assert(std::is_integral_v<T> && std::is_unsigned_v<T>);
  if (value.empty()) {
    return ProtocolError(absl::StrCat(field, " is empty"));
  }
  T parsed = 0;
  const char* first = value.data();
  const char* last = first + value.size();
  const auto result = std::from_chars(first, last, parsed);
  if (result.ec != std::errc{} || result.ptr != last) {
    return ProtocolError(absl::StrCat(field, " is not an unsigned integer"));
  }
  return parsed;
}

absl::StatusOr<std::optional<std::uint32_t>> ParseOptionalSequence(
    std::string_view value, std::string_view field) {
  if (value.empty()) {
    return std::optional<std::uint32_t>{};
  }
  ABSL_ASSIGN_OR_RETURN(std::uint32_t parsed,
                        ParseUnsigned<std::uint32_t>(value, field));
  return std::optional<std::uint32_t>(parsed);
}

absl::StatusOr<absl::Status> DecodeStoredStatus(std::string_view encoded) {
  absl::StatusOr<absl::Status> decoded = data::UnpackStatus(encoded);
  if (decoded.ok()) {
    return absl::StatusOr<absl::Status>(std::in_place, std::move(*decoded));
  }
  absl::StatusOr<absl::Status> result;
  result.AssignStatus(absl::DataLossError(
      absl::StrCat("RedisChunkStore contains an invalid terminal status: ",
                   decoded.status().message())));
  return result;
}

absl::StatusOr<data::NodeFragment> DecodeItemFields(
    const std::vector<redis::Reply>& values, size_t offset,
    std::string_view node_id) {
  if (offset > values.size() || values.size() - offset < 4) {
    return ProtocolError("chunk item is truncated");
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view seq_text, StringAt(values, offset));
  ABSL_ASSIGN_OR_RETURN(std::uint32_t seq, ParseUnsigned<std::uint32_t>(
                                               seq_text, "chunk sequence"));
  ABSL_ASSIGN_OR_RETURN(std::string_view storage, StringAt(values, offset + 1));
  ABSL_ASSIGN_OR_RETURN(std::string_view payload, StringAt(values, offset + 2));
  ABSL_ASSIGN_OR_RETURN(std::string_view final_text,
                        StringAt(values, offset + 3));
  ABSL_ASSIGN_OR_RETURN(std::optional<std::uint32_t> final_seq,
                        ParseOptionalSequence(final_text, "final sequence"));
  if (final_seq.has_value() && seq > *final_seq) {
    return ProtocolError("a stored chunk exceeds the final sequence");
  }

  if (storage == "s3") {
    return absl::UnimplementedError(absl::StrCat(
        "S3-backed chunk access is not implemented (reference: ", payload,
        ")"));
  }
  if (storage == "node_ref") {
    ABSL_ASSIGN_OR_RETURN(data::NodeRef reference,
                          data::NodeRef::FromMsgpack(payload));
    return data::NodeFragment{
        .id = std::string(node_id),
        .data = std::move(reference),
        .seq = seq,
        .continued = !final_seq.has_value() || seq < *final_seq,
    };
  }
  if (storage != "inline" && storage != "redis" && storage != "tombstone") {
    return ProtocolError(absl::StrCat("unknown chunk storage kind ", storage));
  }

  absl::StatusOr<data::Chunk> chunk = data::Chunk::FromMsgpack(payload);
  if (!chunk.ok()) {
    return absl::DataLossError(
        absl::StrCat("RedisChunkStore contains an invalid encoded Chunk: ",
                     chunk.status().message()));
  }
  if (storage == "tombstone" &&
      (chunk->ref != kTombstoneReference || !chunk->data.empty())) {
    return ProtocolError("tombstone payload is not data-free");
  }
  return data::NodeFragment{
      .id = std::string(node_id),
      .data = std::move(*chunk),
      .seq = seq,
      .continued = !final_seq.has_value() || seq < *final_seq,
  };
}

absl::StatusOr<data::NodeFragment> ParseItemReply(
    const std::vector<redis::Reply>& values, std::string_view node_id) {
  if (values.size() != 5) {
    return ProtocolError("item reply does not have five fields");
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view tag, StringAt(values, 0));
  if (tag != "item") {
    return ProtocolError(absl::StrCat("expected item reply, got ", tag));
  }
  return DecodeItemFields(values, 1, node_id);
}

enum class NextDisposition { kReady, kWait, kEnd, kClosed };

struct NextPage {
  NextDisposition disposition = NextDisposition::kWait;
  std::vector<std::optional<data::NodeFragment>> fragments;
  std::optional<absl::Status> terminal_status;
};

absl::StatusOr<NextPage> ParseNextReply(const std::vector<redis::Reply>& values,
                                        std::string_view node_id) {
  if (values.size() < 4) {
    return ProtocolError("next reply is truncated");
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view tag, StringAt(values, 0));
  if (tag != "next") {
    return ProtocolError(absl::StrCat("expected next reply, got ", tag));
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view disposition, StringAt(values, 1));
  ABSL_ASSIGN_OR_RETURN(std::string_view detail, StringAt(values, 2));
  ABSL_ASSIGN_OR_RETURN(std::string_view count_text, StringAt(values, 3));
  ABSL_ASSIGN_OR_RETURN(size_t count,
                        ParseUnsigned<size_t>(count_text, "next item count"));
  if (count > (values.size() - 4) / 4 || values.size() != 4 + count * 4) {
    return ProtocolError("next item count does not match the reply size");
  }

  NextPage page;
  page.fragments.reserve(count);
  for (size_t index = 0; index < count; ++index) {
    ABSL_ASSIGN_OR_RETURN(data::NodeFragment fragment,
                          DecodeItemFields(values, 4 + index * 4, node_id));
    page.fragments.emplace_back(std::move(fragment));
  }

  if (disposition == "ready") {
    page.disposition = NextDisposition::kReady;
  } else if (disposition == "wait") {
    page.disposition = NextDisposition::kWait;
  } else if (disposition == "end") {
    page.disposition = NextDisposition::kEnd;
  } else if (disposition == "closed") {
    page.disposition = NextDisposition::kClosed;
    ABSL_ASSIGN_OR_RETURN(absl::Status status, DecodeStoredStatus(detail));
    page.terminal_status = std::move(status);
  } else if (disposition == "data_loss") {
    return absl::DataLossError(std::string(detail));
  } else if (disposition == "s3") {
    return absl::UnimplementedError(absl::StrCat(
        "S3-backed chunk access is not implemented (reference: ", detail, ")"));
  } else {
    return ProtocolError(
        absl::StrCat("unknown next disposition ", disposition));
  }
  if (page.disposition != NextDisposition::kClosed && !detail.empty()) {
    return ProtocolError("non-terminal next reply has unexpected detail");
  }
  return page;
}

absl::Status ExpectTag(const std::vector<redis::Reply>& values,
                       std::string_view expected, size_t expected_size) {
  if (values.size() != expected_size) {
    return ProtocolError(absl::StrCat(expected, " reply has the wrong size"));
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view tag, StringAt(values, 0));
  if (tag != expected) {
    return ProtocolError(
        absl::StrCat("expected ", expected, " reply, got ", tag));
  }
  return absl::OkStatus();
}

struct ReadState final : std::enable_shared_from_this<ReadState> {
  ReadState(std::shared_ptr<redis::Client> client_in,
            std::shared_ptr<const std::vector<std::string>> script_keys_in,
            redis::Channel events_channel_in, std::string node_id_in,
            bool by_arrival_order_in, std::uint64_t value_in,
            absl::Time deadline_in)
      : client(std::move(client_in)),
        script_keys(std::move(script_keys_in)),
        events_channel(std::move(events_channel_in)),
        node_id(std::move(node_id_in)),
        by_arrival_order(by_arrival_order_in),
        value(value_in),
        kind_text(by_arrival_order_in ? "arrival" : "sequence"),
        value_text(std::to_string(value_in)),
        deadline(deadline_in) {}

  const std::shared_ptr<redis::Client> client;
  const std::shared_ptr<const std::vector<std::string>> script_keys;
  const redis::Channel events_channel;
  const std::string node_id;
  const bool by_arrival_order;
  const std::uint64_t value;
  const std::string kind_text;
  const std::string value_text;
  const absl::Time deadline;

  a11::SharedPromise<data::NodeFragment> promise;

  thread::Mutex mu;
  bool cancelled ABSL_GUARDED_BY(mu) = false;
  bool finished ABSL_GUARDED_BY(mu) = false;
  std::function<void()> cancel_active ABSL_GUARDED_BY(mu);
  std::shared_ptr<redis::Subscription> subscription;

  a11::Future<data::NodeFragment> Start() {
    a11::Future<data::NodeFragment> future = promise.future();
    std::weak_ptr<ReadState> weak_self = weak_from_this();
    promise
        .SetCancellationCallback([weak_self]() {
          if (const std::shared_ptr<ReadState> self = weak_self.lock()) {
            self->RequestCancel();
          }
        })
        .IgnoreError();
    AttemptLookup();
    return future;
  }

  void RequestCancel() {
    std::function<void()> to_cancel;
    {
      thread::MutexLock lock(&mu);
      cancelled = true;
      if (finished) {
        return;
      }
      to_cancel = std::move(cancel_active);
    }
    if (to_cancel) {
      to_cancel();
    }
  }

  bool IsCancelled() {
    thread::MutexLock lock(&mu);
    return cancelled;
  }

  template <typename T>
  void TrackActive(const a11::Future<T>& active) {
    bool cancel_now = false;
    {
      thread::MutexLock lock(&mu);
      if (finished) {
        return;
      }
      if (cancelled) {
        cancel_now = true;
        cancel_active = {};
      } else {
        cancel_active = [active]() { active.Cancel().IgnoreError(); };
      }
    }
    if (cancel_now) {
      active.Cancel().IgnoreError();
    }
  }

  void ClearActive() {
    thread::MutexLock lock(&mu);
    cancel_active = {};
  }

  void Finish(absl::StatusOr<data::NodeFragment> result) {
    {
      thread::MutexLock lock(&mu);
      if (finished) {
        return;
      }
      finished = true;
      cancel_active = {};
    }
    subscription.reset();
    promise.SetResult(std::move(result)).IgnoreError();
  }

  void AttemptLookup() {
    if (IsCancelled()) {
      Finish(absl::CancelledError("RedisChunkStore read cancelled"));
      return;
    }
    const std::uint64_t generation =
        subscription == nullptr ? 0 : subscription->generation();
    const std::uint64_t reconnect_epoch =
        subscription == nullptr ? 0 : subscription->reconnect_epoch();
    a11::Future<redis::Reply> future = client->ExecuteScript(
        ChunkStoreScript(), *script_keys,
        {"lookup", node_id, kind_text, value_text}, deadline);
    TrackActive(future);
    future.OnReady([self = shared_from_this(), generation, reconnect_epoch](
                       const absl::StatusOr<redis::Reply>& reply) {
      self->OnLookupReady(reply, generation, reconnect_epoch);
    });
  }

  void OnLookupReady(const absl::StatusOr<redis::Reply>& reply,
                     std::uint64_t generation, std::uint64_t reconnect_epoch) {
    ClearActive();
    if (!reply.ok()) {
      Finish(reply.status());
      return;
    }
    absl::StatusOr<const std::vector<redis::Reply>*> elements =
        ResultElements(*reply);
    if (!elements.ok()) {
      Finish(elements.status());
      return;
    }
    absl::StatusOr<std::string_view> tag = StringAt(**elements, 0);
    if (!tag.ok()) {
      Finish(tag.status());
      return;
    }
    if (*tag == "item") {
      Finish(ParseItemReply(**elements, node_id));
      return;
    }
    if (*tag == "closed") {
      if (absl::Status ok = ExpectTag(**elements, "closed", 2); !ok.ok()) {
        Finish(std::move(ok));
        return;
      }
      absl::StatusOr<std::string_view> encoded = StringAt(**elements, 1);
      if (!encoded.ok()) {
        Finish(encoded.status());
        return;
      }
      absl::StatusOr<absl::Status> terminal = DecodeStoredStatus(*encoded);
      if (!terminal.ok()) {
        Finish(terminal.status());
        return;
      }
      if (!terminal->ok()) {
        Finish(*terminal);
        return;
      }
      Finish(absl::NotFoundError(
          by_arrival_order
              ? absl::StrCat("Chunk store closed without arrival order ", value)
              : absl::StrCat("Chunk store closed without seq ", value)));
      return;
    }
    if (*tag != "wait" || (*elements)->size() != 4) {
      Finish(ProtocolError("lookup returned an unexpected disposition"));
      return;
    }
    absl::StatusOr<std::string_view> revision = StringAt(**elements, 1);
    if (!revision.ok()) {
      Finish(revision.status());
      return;
    }
    if (absl::StatusOr<std::uint64_t> parsed_revision =
            ParseUnsigned<std::uint64_t>(*revision, "metadata revision");
        !parsed_revision.ok()) {
      Finish(parsed_revision.status());
      return;
    }
    absl::StatusOr<std::string_view> echoed_kind = StringAt(**elements, 2);
    if (!echoed_kind.ok()) {
      Finish(echoed_kind.status());
      return;
    }
    absl::StatusOr<std::string_view> echoed_value = StringAt(**elements, 3);
    if (!echoed_value.ok()) {
      Finish(echoed_value.status());
      return;
    }
    if (*echoed_kind != kind_text || *echoed_value != value_text) {
      Finish(ProtocolError("lookup wait reply does not match its request"));
      return;
    }
    if (IsCancelled()) {
      Finish(absl::CancelledError("RedisChunkStore read cancelled"));
      return;
    }
    if (subscription == nullptr) {
      a11::Future<std::shared_ptr<redis::Subscription>> sub_future =
          client->Subscribe(events_channel, deadline);
      TrackActive(sub_future);
      sub_future.OnReady(
          [self = shared_from_this()](
              const absl::StatusOr<std::shared_ptr<redis::Subscription>>&
                  subscribed) {
            self->ClearActive();
            if (!subscribed.ok()) {
              self->Finish(subscribed.status());
              return;
            }
            self->subscription = *subscribed;
            // Re-read after the subscription acknowledgement. A mutation that
            // happened before this listener existed is then visible without
            // depending on a notification it could not have observed.
            self->AttemptLookup();
          });
      return;
    }
    // Re-read immediately if a Pub/Sub notification or reconnect gap occurred
    // while the lookup RPC was in flight.
    if (subscription->generation() != generation ||
        subscription->reconnect_epoch() != reconnect_epoch) {
      AttemptLookup();
      return;
    }
    a11::Future<std::uint64_t> wait_future =
        subscription->Wait(generation, deadline);
    TrackActive(wait_future);
    wait_future.OnReady([self = shared_from_this()](
                            const absl::StatusOr<std::uint64_t>& changed) {
      self->ClearActive();
      if (!changed.ok()) {
        self->Finish(changed.status());
        return;
      }
      self->AttemptLookup();
    });
  }
};

struct NextState final : std::enable_shared_from_this<NextState> {
  NextState(std::shared_ptr<redis::Client> client_in,
            std::shared_ptr<const std::vector<std::string>> script_keys_in,
            redis::Channel events_channel_in, std::string node_id_in,
            absl::Time deadline_in, size_t limit_in)
      : client(std::move(client_in)),
        script_keys(std::move(script_keys_in)),
        events_channel(std::move(events_channel_in)),
        node_id(std::move(node_id_in)),
        deadline(deadline_in),
        limit(limit_in) {
    fragments.reserve(std::min(limit, kMaximumLuaNextBatch) + 1);
  }

  const std::shared_ptr<redis::Client> client;
  const std::shared_ptr<const std::vector<std::string>> script_keys;
  const redis::Channel events_channel;
  const std::string node_id;
  const absl::Time deadline;
  const size_t limit;

  a11::SharedPromise<std::vector<std::optional<data::NodeFragment>>> promise;

  thread::Mutex mu;
  bool cancelled ABSL_GUARDED_BY(mu) = false;
  bool finished ABSL_GUARDED_BY(mu) = false;
  std::function<void()> cancel_active ABSL_GUARDED_BY(mu);
  std::shared_ptr<redis::Subscription> subscription;
  std::vector<std::optional<data::NodeFragment>> fragments;

  a11::Future<std::vector<std::optional<data::NodeFragment>>> Start() {
    a11::Future<std::vector<std::optional<data::NodeFragment>>> future =
        promise.future();
    std::weak_ptr<NextState> weak_self = weak_from_this();
    promise
        .SetCancellationCallback([weak_self]() {
          if (const std::shared_ptr<NextState> self = weak_self.lock()) {
            self->RequestCancel();
          }
        })
        .IgnoreError();
    AttemptNext();
    return future;
  }

  void RequestCancel() {
    std::function<void()> to_cancel;
    {
      thread::MutexLock lock(&mu);
      cancelled = true;
      if (finished) {
        return;
      }
      to_cancel = std::move(cancel_active);
    }
    if (to_cancel) {
      to_cancel();
    }
  }

  bool IsCancelled() {
    thread::MutexLock lock(&mu);
    return cancelled;
  }

  template <typename T>
  void TrackActive(const a11::Future<T>& active) {
    bool cancel_now = false;
    {
      thread::MutexLock lock(&mu);
      if (finished) {
        return;
      }
      if (cancelled) {
        cancel_now = true;
        cancel_active = {};
      } else {
        cancel_active = [active]() { active.Cancel().IgnoreError(); };
      }
    }
    if (cancel_now) {
      active.Cancel().IgnoreError();
    }
  }

  void ClearActive() {
    thread::MutexLock lock(&mu);
    cancel_active = {};
  }

  void Finish(
      absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> result) {
    {
      thread::MutexLock lock(&mu);
      if (finished) {
        return;
      }
      finished = true;
      cancel_active = {};
    }
    subscription.reset();
    promise.SetResult(std::move(result)).IgnoreError();
  }

  void FinishPartialOrStatus(absl::Status status) {
    if (!fragments.empty()) {
      Finish(std::move(fragments));
      return;
    }
    Finish(std::move(status));
  }

  void AttemptNext() {
    if (fragments.size() >= limit) {
      Finish(std::move(fragments));
      return;
    }
    if (IsCancelled()) {
      FinishPartialOrStatus(
          absl::CancelledError("RedisChunkStore Next cancelled"));
      return;
    }
    const std::uint64_t generation =
        subscription == nullptr ? 0 : subscription->generation();
    const std::uint64_t reconnect_epoch =
        subscription == nullptr ? 0 : subscription->reconnect_epoch();
    const size_t remaining = limit - fragments.size();
    const size_t page_limit = std::min(remaining, kMaximumLuaNextBatch);
    a11::Future<redis::Reply> future = client->ExecuteScript(
        ChunkStoreScript(), *script_keys,
        {"next", node_id, std::to_string(page_limit)}, deadline);
    TrackActive(future);
    future.OnReady([self = shared_from_this(), generation, reconnect_epoch](
                       const absl::StatusOr<redis::Reply>& reply) {
      self->OnNextReady(reply, generation, reconnect_epoch);
    });
  }

  void OnNextReady(const absl::StatusOr<redis::Reply>& reply,
                   std::uint64_t generation, std::uint64_t reconnect_epoch) {
    ClearActive();
    if (!reply.ok()) {
      FinishPartialOrStatus(reply.status());
      return;
    }
    absl::StatusOr<const std::vector<redis::Reply>*> elements =
        ResultElements(*reply);
    if (!elements.ok()) {
      Finish(elements.status());
      return;
    }
    absl::StatusOr<NextPage> page = ParseNextReply(**elements, node_id);
    if (!page.ok()) {
      Finish(page.status());
      return;
    }
    for (std::optional<data::NodeFragment>& fragment : page->fragments) {
      fragments.push_back(std::move(fragment));
    }

    if (page->disposition == NextDisposition::kReady) {
      if (page->fragments.empty()) {
        Finish(ProtocolError("ready next reply returned no fragments"));
        return;
      }
      if (fragments.size() >= limit) {
        Finish(std::move(fragments));
        return;
      }
      // Continue paginating across kMaximumLuaNextBatch pages until `limit`
      // is satisfied, end-of-stream/close is observed, or deadline/cancel hits.
      if (IsCancelled() ||
          (deadline != absl::InfiniteFuture() && absl::Now() >= deadline)) {
        Finish(std::move(fragments));
        return;
      }
      AttemptNext();
      return;
    }
    if (page->disposition == NextDisposition::kEnd) {
      fragments.emplace_back(std::nullopt);
      Finish(std::move(fragments));
      return;
    }
    if (page->disposition == NextDisposition::kClosed) {
      if (!page->terminal_status.has_value()) {
        Finish(ProtocolError("closed next reply has no status"));
        return;
      }
      if (page->terminal_status->ok()) {
        fragments.emplace_back(std::nullopt);
        Finish(std::move(fragments));
        return;
      }
      FinishPartialOrStatus(*page->terminal_status);
      return;
    }

    if (IsCancelled()) {
      FinishPartialOrStatus(
          absl::CancelledError("RedisChunkStore Next cancelled"));
      return;
    }
    if (subscription == nullptr) {
      a11::Future<std::shared_ptr<redis::Subscription>> sub_future =
          client->Subscribe(events_channel, deadline);
      TrackActive(sub_future);
      sub_future.OnReady(
          [self = shared_from_this()](
              const absl::StatusOr<std::shared_ptr<redis::Subscription>>&
                  subscribed) {
            self->ClearActive();
            if (!subscribed.ok()) {
              self->FinishPartialOrStatus(subscribed.status());
              return;
            }
            self->subscription = *subscribed;
            // Re-run the atomic claim after acknowledgement so a write or
            // close racing subscription setup cannot be missed.
            self->AttemptNext();
          });
      return;
    }
    // Re-read immediately if a Pub/Sub notification or reconnect gap occurred
    // while the next RPC was in flight.
    if (subscription->generation() != generation ||
        subscription->reconnect_epoch() != reconnect_epoch) {
      AttemptNext();
      return;
    }
    a11::Future<std::uint64_t> wait_future =
        subscription->Wait(generation, deadline);
    TrackActive(wait_future);
    wait_future.OnReady([self = shared_from_this()](
                            const absl::StatusOr<std::uint64_t>& changed) {
      self->ClearActive();
      if (!changed.ok()) {
        self->FinishPartialOrStatus(changed.status());
        return;
      }
      self->AttemptNext();
    });
  }
};

using internal::EnvironmentValue;
using internal::ParseEnvironmentSize;

}  // namespace

absl::Status RedisChunkStoreOptions::Validate() const {
  if (absl::StrContains(key_prefix, "{") ||
      absl::StrContains(key_prefix, "}")) {
    return absl::InvalidArgumentError(
        "Redis chunk-store key_prefix must not contain braces because they "
        "would override the Redis Cluster hash tag");
  }
  return absl::OkStatus();
}

absl::StatusOr<RedisChunkStoreOptions>
RedisChunkStoreOptions::FromEnvironment() {
  RedisChunkStoreOptions options;
  if (std::optional<std::string> value =
          EnvironmentValue("A11_REDIS_CHUNK_STORE_KEY_PREFIX")) {
    options.key_prefix = std::move(*value);
  }
  if (std::optional<std::string> value = EnvironmentValue(
          "A11_REDIS_CHUNK_STORE_INLINE_DATA_THRESHOLD_BYTES")) {
    ABSL_ASSIGN_OR_RETURN(
        size_t parsed,
        ParseEnvironmentSize(
            *value, "A11_REDIS_CHUNK_STORE_INLINE_DATA_THRESHOLD_BYTES"));
    options.inline_data_threshold = parsed;
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  return options;
}

std::vector<std::string> RedisChunkStoreKeys::ScriptKeys() const {
  return {metadata, stream, sequence_index, arrival_index, blobs, events};
}

absl::StatusOr<std::shared_ptr<RedisChunkStore>> RedisChunkStore::CreateShared(
    std::string node_id, std::shared_ptr<redis::Client> client,
    RedisChunkStoreOptions options) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  if (client == nullptr) {
    return absl::InvalidArgumentError("Redis client must not be null");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());

  ABSL_ASSIGN_OR_RETURN(redis::Namespace key_namespace,
                        redis::Namespace::Create(options.key_prefix));
  ABSL_ASSIGN_OR_RETURN(
      redis::HashTag hash_tag,
      redis::HashTag::Create(absl::StrCat("chunk-store:", node_id)));
  ABSL_ASSIGN_OR_RETURN(redis::Key metadata_key,
                        key_namespace.MakeTaggedKey(hash_tag, "metadata"));
  ABSL_ASSIGN_OR_RETURN(redis::Key stream_key,
                        key_namespace.MakeTaggedKey(hash_tag, "stream"));
  ABSL_ASSIGN_OR_RETURN(redis::Key sequence_index_key,
                        key_namespace.MakeTaggedKey(hash_tag, "sequences"));
  ABSL_ASSIGN_OR_RETURN(redis::Key arrival_index_key,
                        key_namespace.MakeTaggedKey(hash_tag, "arrivals"));
  ABSL_ASSIGN_OR_RETURN(redis::Key blobs_key,
                        key_namespace.MakeTaggedKey(hash_tag, "blobs"));
  ABSL_ASSIGN_OR_RETURN(redis::Channel events_channel,
                        key_namespace.MakeTaggedChannel(hash_tag, "events"));
  RedisChunkStoreKeys keys{
      .metadata = metadata_key.str(),
      .stream = stream_key.str(),
      .sequence_index = sequence_index_key.str(),
      .arrival_index = arrival_index_key.str(),
      .blobs = blobs_key.str(),
      .events = events_channel.str(),
  };
  return a11::Factory<RedisChunkStore>::CreateShared<InitMode::kConstruct>(
      std::move(node_id), std::move(client), std::move(options),
      std::move(keys), std::move(events_channel));
}

absl::StatusOr<std::shared_ptr<RedisChunkStore>> RedisChunkStore::CreateShared(
    std::string node_id, std::shared_ptr<redis::Client> client) {
  ABSL_ASSIGN_OR_RETURN(RedisChunkStoreOptions options,
                        RedisChunkStoreOptions::FromEnvironment());
  return CreateShared(std::move(node_id), std::move(client),
                      std::move(options));
}

absl::StatusOr<std::shared_ptr<RedisChunkStore>> RedisChunkStore::CreateShared(
    std::string node_id) {
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<redis::Client> client,
                        redis::DefaultClient());
  return CreateShared(std::move(node_id), std::move(client));
}

a11::Future<data::NodeFragment> RedisChunkStore::Read(ReadKind kind,
                                                      std::uint64_t value,
                                                      absl::Time deadline) {
  auto state = std::make_shared<ReadState>(
      client_, script_keys_, events_channel_, node_id_,
      kind == ReadKind::kArrivalOrder, value, deadline);
  return state->Start();
}

a11::Future<data::NodeFragment> RedisChunkStore::Get(std::uint32_t seq,
                                                     absl::Time deadline) {
  return Read(ReadKind::kSequence, seq, deadline);
}

a11::Future<data::NodeFragment> RedisChunkStore::GetByArrivalOrder(
    std::uint64_t arrival_order, absl::Time deadline) {
  return Read(ReadKind::kArrivalOrder, arrival_order, deadline);
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
RedisChunkStore::Next(absl::Time deadline, size_t limit) {
  if (limit == 0) {
    return a11::FailedFuture<std::vector<std::optional<data::NodeFragment>>>(
        absl::InvalidArgumentError("limit must be positive"));
  }
  auto state = std::make_shared<NextState>(
      client_, script_keys_, events_channel_, node_id_, deadline, limit);
  return state->Start();
}

a11::Future<std::uint32_t> RedisChunkStore::Put(data::NodeFragment fragment) {
  return internal::PutOneViaPutMany(
      [this](std::vector<data::NodeFragment> batch) {
        return PutMany(std::move(batch));
      },
      std::move(fragment), "Redis");
}

a11::Future<std::vector<std::uint32_t>> RedisChunkStore::PutMany(
    std::vector<data::NodeFragment> fragments) {
  constexpr size_t kArgumentsPerFragment = 5;
  constexpr size_t kCommandOverhead = 16;
  const auto maximum_arguments =
      static_cast<size_t>(std::numeric_limits<int>::max());
  if (fragments.size() >
      (maximum_arguments - kCommandOverhead) / kArgumentsPerFragment) {
    return a11::FailedFuture<std::vector<std::uint32_t>>(
        absl::ResourceExhaustedError(
            "Redis PutMany contains too many fragments"));
  }

  bool any_explicit = false;
  bool all_explicit = true;
  absl::flat_hash_set<std::uint32_t> explicit_sequences;
  std::vector<std::string> arguments;
  arguments.reserve(3 + fragments.size() * kArgumentsPerFragment);
  arguments.emplace_back("put");
  arguments.push_back(node_id_);
  arguments.push_back(std::to_string(fragments.size()));

  for (const data::NodeFragment& fragment : fragments) {
    if (absl::Status valid = fragment.Validate(); !valid.ok()) {
      return a11::FailedFuture<std::vector<std::uint32_t>>(std::move(valid));
    }
    any_explicit = any_explicit || fragment.seq.has_value();
    all_explicit = all_explicit && fragment.seq.has_value();
    if (fragment.seq.has_value() &&
        !explicit_sequences.insert(*fragment.seq).second) {
      return a11::FailedFuture<std::vector<std::uint32_t>>(
          absl::InvalidArgumentError(absl::StrCat(
              "Explicit seq ", *fragment.seq, " occurs more than once")));
    }
  }
  if (any_explicit != all_explicit) {
    return a11::FailedFuture<std::vector<std::uint32_t>>(
        absl::InvalidArgumentError(
            "Sequence numbers must be set on every fragment or none"));
  }

  for (const data::NodeFragment& fragment : fragments) {
    if (const auto* reference = std::get_if<data::NodeRef>(&fragment.data)) {
      absl::StatusOr<data::Bytes> encoded = reference->ToMsgpack();
      if (!encoded.ok()) {
        return a11::FailedFuture<std::vector<std::uint32_t>>(encoded.status());
      }
      arguments.push_back(fragment.seq.has_value()
                              ? std::to_string(*fragment.seq)
                              : std::string());
      arguments.emplace_back(fragment.continued ? "0" : "1");
      arguments.emplace_back("node_ref");
      arguments.push_back(std::move(*encoded));
      arguments.emplace_back();
      continue;
    }
    const auto& chunk = std::get<data::Chunk>(fragment.data);
    absl::StatusOr<data::Bytes> encoded = chunk.ToMsgpack();
    if (!encoded.ok()) {
      return a11::FailedFuture<std::vector<std::uint32_t>>(encoded.status());
    }
    data::Chunk tombstone{
        .metadata = chunk.metadata,
        .ref = std::string(kTombstoneReference),
        .data = {},
    };
    absl::StatusOr<data::Bytes> encoded_tombstone = tombstone.ToMsgpack();
    if (!encoded_tombstone.ok()) {
      return a11::FailedFuture<std::vector<std::uint32_t>>(
          encoded_tombstone.status());
    }

    arguments.push_back(fragment.seq.has_value() ? std::to_string(*fragment.seq)
                                                 : std::string());
    arguments.emplace_back(fragment.continued ? "0" : "1");
    arguments.emplace_back(
        chunk.data.size() > options_.inline_data_threshold ? "redis"
                                                           : "inline");
    arguments.push_back(std::move(*encoded));
    arguments.push_back(std::move(*encoded_tombstone));
  }

  const size_t expected_count = fragments.size();
  return a11::Then(
      client_->ExecuteScript(ChunkStoreScript(), *script_keys_,
                             std::move(arguments)),
      [expected_count](const absl::StatusOr<redis::Reply>& reply)
          -> absl::StatusOr<std::vector<std::uint32_t>> {
        if (!reply.ok()) {
          return reply.status();
        }
        ABSL_ASSIGN_OR_RETURN(const std::vector<redis::Reply>* elements,
                              ResultElements(*reply));
        if (elements->size() != expected_count + 1) {
          return ProtocolError("put reply has the wrong sequence count");
        }
        ABSL_ASSIGN_OR_RETURN(std::string_view tag, StringAt(*elements, 0));
        if (tag != "ok") {
          return ProtocolError(absl::StrCat("expected put reply, got ", tag));
        }
        std::vector<std::uint32_t> assigned;
        assigned.reserve(expected_count);
        for (size_t index = 1; index < elements->size(); ++index) {
          ABSL_ASSIGN_OR_RETURN(std::string_view value,
                                StringAt(*elements, index));
          ABSL_ASSIGN_OR_RETURN(
              std::uint32_t seq,
              ParseUnsigned<std::uint32_t>(value, "assigned sequence"));
          assigned.push_back(seq);
        }
        return assigned;
      });
}

a11::Future<data::NodeFragment> RedisChunkStore::ClearData(std::uint32_t seq) {
  std::string node_id = node_id_;
  return a11::Then(
      client_->ExecuteScript(ChunkStoreScript(), *script_keys_,
                             {"clear", node_id_, std::to_string(seq)}),
      [node_id = std::move(node_id)](const absl::StatusOr<redis::Reply>& reply)
          -> absl::StatusOr<data::NodeFragment> {
        if (!reply.ok()) {
          return reply.status();
        }
        ABSL_ASSIGN_OR_RETURN(const std::vector<redis::Reply>* elements,
                              ResultElements(*reply));
        return ParseItemReply(*elements, node_id);
      });
}

a11::Future<std::uint32_t> RedisChunkStore::GetSeqForArrivalOrder(
    std::uint64_t arrival_order) {
  return a11::Then(
      client_->ExecuteScript(
          ChunkStoreScript(), *script_keys_,
          {"arrival_seq", node_id_, std::to_string(arrival_order)}),
      [](const absl::StatusOr<redis::Reply>& reply)
          -> absl::StatusOr<std::uint32_t> {
        if (!reply.ok()) {
          return reply.status();
        }
        ABSL_ASSIGN_OR_RETURN(const std::vector<redis::Reply>* elements,
                              ResultElements(*reply));
        ABSL_RETURN_IF_ERROR(ExpectTag(*elements, "value", 2));
        ABSL_ASSIGN_OR_RETURN(std::string_view value, StringAt(*elements, 1));
        return ParseUnsigned<std::uint32_t>(value, "arrival sequence");
      });
}

a11::Future<std::optional<std::uint32_t>> RedisChunkStore::GetFinalSeq() {
  return a11::Then(
      client_->ExecuteScript(ChunkStoreScript(), *script_keys_,
                             {"final", node_id_}),
      [](const absl::StatusOr<redis::Reply>& reply)
          -> absl::StatusOr<std::optional<std::uint32_t>> {
        if (!reply.ok()) {
          return reply.status();
        }
        ABSL_ASSIGN_OR_RETURN(const std::vector<redis::Reply>* elements,
                              ResultElements(*reply));
        ABSL_RETURN_IF_ERROR(ExpectTag(*elements, "optional", 2));
        ABSL_ASSIGN_OR_RETURN(std::string_view value, StringAt(*elements, 1));
        return ParseOptionalSequence(value, "final sequence");
      });
}

a11::Future<absl::Status> RedisChunkStore::CloseWritesWithStatus(
    absl::Status status, bool return_status_if_already_closed) {
  absl::StatusOr<std::string> encoded = data::PackStatus(status);
  if (!encoded.ok()) {
    return a11::FailedFuture<absl::Status>(encoded.status());
  }
  return a11::Then(
      client_->ExecuteScript(
          ChunkStoreScript(), *script_keys_,
          {"close", node_id_, std::move(*encoded),
           return_status_if_already_closed ? "1" : "0"}),
      [](const absl::StatusOr<redis::Reply>& reply)
          -> absl::StatusOr<absl::Status> {
        if (!reply.ok()) {
          absl::StatusOr<absl::Status> result;
          result.AssignStatus(reply.status());
          return result;
        }
        absl::StatusOr<const std::vector<redis::Reply>*> elements =
            ResultElements(*reply);
        if (!elements.ok()) {
          absl::StatusOr<absl::Status> result;
          result.AssignStatus(elements.status());
          return result;
        }
        absl::Status expected = ExpectTag(**elements, "status", 2);
        if (!expected.ok()) {
          absl::StatusOr<absl::Status> result;
          result.AssignStatus(std::move(expected));
          return result;
        }
        absl::StatusOr<std::string_view> stored = StringAt(**elements, 1);
        if (!stored.ok()) {
          absl::StatusOr<absl::Status> result;
          result.AssignStatus(stored.status());
          return result;
        }
        return DecodeStoredStatus(*stored);
      });
}

a11::Future<size_t> RedisChunkStore::Size() {
  return a11::Then(
      client_->ExecuteScript(ChunkStoreScript(), *script_keys_,
                             {"size", node_id_}),
      [](const absl::StatusOr<redis::Reply>& reply) -> absl::StatusOr<size_t> {
        if (!reply.ok()) {
          return reply.status();
        }
        ABSL_ASSIGN_OR_RETURN(const std::vector<redis::Reply>* elements,
                              ResultElements(*reply));
        ABSL_RETURN_IF_ERROR(ExpectTag(*elements, "value", 2));
        ABSL_ASSIGN_OR_RETURN(std::string_view value, StringAt(*elements, 1));
        return ParseUnsigned<size_t>(value, "chunk store size");
      });
}

absl::StatusOr<std::string> RedisChunkStore::GetId() const {
  return node_id_;
}

a11::Task RedisChunkStore::Initialize() {
  return a11::Then(
      client_->ExecuteScript(ChunkStoreScript(), *script_keys_,
                             {"initialize", node_id_}),
      [](const absl::StatusOr<redis::Reply>& reply)
          -> absl::StatusOr<a11::Unit> {
        if (!reply.ok()) {
          return reply.status();
        }
        ABSL_ASSIGN_OR_RETURN(const std::vector<redis::Reply>* elements,
                              ResultElements(*reply));
        ABSL_RETURN_IF_ERROR(ExpectTag(*elements, "ok", 1));
        return a11::Unit{};
      });
}

a11::Future<RedisChunkStoreMetadata> RedisChunkStore::GetMetadata() {
  std::string node_id = node_id_;
  return a11::Then(
      client_->ExecuteScript(ChunkStoreScript(), *script_keys_,
                             {"metadata", node_id_}),
      [node_id = std::move(node_id)](const absl::StatusOr<redis::Reply>& reply)
          -> absl::StatusOr<RedisChunkStoreMetadata> {
        if (!reply.ok()) {
          return reply.status();
        }
        ABSL_ASSIGN_OR_RETURN(const std::vector<redis::Reply>* elements,
                              ResultElements(*reply));
        ABSL_RETURN_IF_ERROR(ExpectTag(*elements, "metadata", 10));

        ABSL_ASSIGN_OR_RETURN(std::string_view id, StringAt(*elements, 1));
        ABSL_ASSIGN_OR_RETURN(std::string_view closed_text,
                              StringAt(*elements, 2));
        ABSL_ASSIGN_OR_RETURN(std::string_view status_text,
                              StringAt(*elements, 3));
        ABSL_ASSIGN_OR_RETURN(std::string_view final_text,
                              StringAt(*elements, 4));
        ABSL_ASSIGN_OR_RETURN(std::string_view size_text,
                              StringAt(*elements, 5));
        ABSL_ASSIGN_OR_RETURN(std::string_view put_text,
                              StringAt(*elements, 6));
        ABSL_ASSIGN_OR_RETURN(std::string_view cursor_text,
                              StringAt(*elements, 7));
        ABSL_ASSIGN_OR_RETURN(std::string_view max_text,
                              StringAt(*elements, 8));
        ABSL_ASSIGN_OR_RETURN(std::string_view revision_text,
                              StringAt(*elements, 9));
        if (id != node_id) {
          return ProtocolError("metadata belongs to a different node");
        }
        if (closed_text != "0" && closed_text != "1") {
          return ProtocolError("metadata closed flag is not boolean");
        }

        ABSL_ASSIGN_OR_RETURN(
            std::optional<std::uint32_t> final_seq,
            ParseOptionalSequence(final_text, "final sequence"));
        ABSL_ASSIGN_OR_RETURN(
            size_t size,
            ParseUnsigned<size_t>(size_text, "chunk store size"));
        ABSL_ASSIGN_OR_RETURN(
            std::uint64_t put_count,
            ParseUnsigned<std::uint64_t>(put_text, "put count"));
        ABSL_ASSIGN_OR_RETURN(
            std::uint64_t next_cursor,
            ParseUnsigned<std::uint64_t>(cursor_text, "next cursor"));
        ABSL_ASSIGN_OR_RETURN(
            std::optional<std::uint32_t> max_seq,
            ParseOptionalSequence(max_text, "maximum sequence"));
        ABSL_ASSIGN_OR_RETURN(
            std::uint64_t revision,
            ParseUnsigned<std::uint64_t>(revision_text, "metadata revision"));

        std::optional<absl::Status> terminal;
        const bool closed = closed_text == "1";
        if (closed) {
          ABSL_ASSIGN_OR_RETURN(absl::Status decoded,
                                DecodeStoredStatus(status_text));
          terminal = std::move(decoded);
        } else if (!status_text.empty()) {
          return ProtocolError("open metadata unexpectedly contains a status");
        }

        return RedisChunkStoreMetadata{
            .id = std::string(id),
            .closed = closed,
            .status = std::move(terminal),
            .final_seq = final_seq,
            .size = size,
            .total_chunks_put = put_count,
            .next_cursor = next_cursor,
            .max_seq = max_seq,
            .revision = revision,
        };
      });
}

a11::Future<std::optional<absl::Status>> RedisChunkStore::GetWriteStatus() {
  return a11::Then(GetMetadata(),
                   [](const absl::StatusOr<RedisChunkStoreMetadata>& metadata)
                       -> absl::StatusOr<std::optional<absl::Status>> {
                     if (!metadata.ok()) {
                       return metadata.status();
                     }
                     return metadata->status;
                   });
}

}  // namespace a11::stores
