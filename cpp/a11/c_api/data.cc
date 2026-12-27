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

#include "a11/c_api/data.h"

#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include <absl/status/status.h>
#include <absl/strings/cord.h>

#include "a11/actions/schema.h"
#include "a11/c_api/internal.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/io/buffer.h"

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroyFuture;
using a11::c_api::internal::DestroyIn;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::ToAbslTime;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::UnwrapStatus;
using a11::c_api::internal::WrapStatus;

extern "C" {

A11_C_API a11_status_t a11_chunk_init(a11_bytes_view_t data,
                                      a11_string_view_t mimetype,
                                      const a11_kv_bytes_t* attributes,
                                      size_t attribute_count,
                                      a11_chunk_t* out_chunk) {
  if (out_chunk == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_chunk is null"));
  }
  if (data.size > 0 && data.data == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("data is null with size > 0"));
  }
  a11::data::Chunk chunk;
  if (data.size > 0) {
    chunk.data.assign(reinterpret_cast<const char*>(data.data), data.size);
  }
  const std::string_view mime = ToStringView(mimetype);
  if (!mime.empty() || attribute_count > 0) {
    a11::data::ChunkMetadata meta;
    meta.mimetype = std::string(mime);
    for (size_t i = 0; i < attribute_count; ++i) {
      const std::string_view key = ToStringView(attributes[i].key);
      std::string val;
      if (attributes[i].value.size > 0 && attributes[i].value.data != nullptr) {
        val.assign(reinterpret_cast<const char*>(attributes[i].value.data),
                   attributes[i].value.size);
      }
      meta.attributes.emplace(std::string(key), std::move(val));
    }
    chunk.metadata = std::move(meta);
  }
  ConstructIn<a11::data::Chunk>(out_chunk, std::move(chunk));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_chunk_clone(const a11_chunk_t* chunk,
                                       a11_chunk_t* out_chunk) {
  if (chunk == nullptr || out_chunk == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  ConstructIn<a11::data::Chunk>(out_chunk, *Place<a11::data::Chunk>(chunk));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_bytes_view_t a11_chunk_data(const a11_chunk_t* chunk) {
  if (chunk == nullptr) {
    return {nullptr, 0};
  }
  const auto& c = *Place<a11::data::Chunk>(chunk);
  return {reinterpret_cast<const uint8_t*>(c.data.data()), c.data.size()};
}

A11_C_API a11_string_view_t a11_chunk_mimetype(const a11_chunk_t* chunk) {
  if (chunk == nullptr) {
    return {nullptr, 0};
  }
  const auto& c = *Place<a11::data::Chunk>(chunk);
  if (!c.metadata.has_value()) {
    return {nullptr, 0};
  }
  return {c.metadata->mimetype.data(), c.metadata->mimetype.size()};
}

A11_C_API size_t a11_chunk_attribute_count(const a11_chunk_t* chunk) {
  if (chunk == nullptr) {
    return 0;
  }
  const auto& c = *Place<a11::data::Chunk>(chunk);
  return c.metadata.has_value() ? c.metadata->attributes.size() : 0;
}

A11_C_API size_t a11_chunk_read_attributes(const a11_chunk_t* chunk,
                                           a11_kv_bytes_t* out_attrs,
                                           size_t cap, size_t* out_total) {
  if (chunk == nullptr) {
    if (out_total != nullptr) {
      *out_total = 0;
    }
    return 0;
  }
  const auto& c = *Place<a11::data::Chunk>(chunk);
  if (!c.metadata.has_value()) {
    if (out_total != nullptr) {
      *out_total = 0;
    }
    return 0;
  }
  const auto& attrs = c.metadata->attributes;
  if (out_total != nullptr) {
    *out_total = attrs.size();
  }
  if (out_attrs == nullptr || cap == 0) {
    return 0;
  }
  size_t written = 0;
  for (const auto& [k, v] : attrs) {
    if (written >= cap) {
      break;
    }
    out_attrs[written].key = {k.data(), k.size()};
    out_attrs[written].value = {reinterpret_cast<const uint8_t*>(v.data()),
                                v.size()};
    ++written;
  }
  return written;
}

A11_C_API a11_status_t a11_chunk_to_msgpack(const a11_chunk_t* chunk,
                                            a11_buffer_t* out_bytes) {
  if (chunk == nullptr || out_bytes == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto encoded = Place<a11::data::Chunk>(chunk)->ToMsgpack();
  if (!encoded.ok()) {
    return WrapStatus(encoded.status());
  }
  // Move encoded string directly into absl::Cord without a second copy.
  ConstructIn<a11::io::Buffer>(out_bytes, absl::Cord(std::move(*encoded)));
  Counters().buffers.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_chunk_to_msgpack_copy(const a11_chunk_t* chunk,
                                                 uint8_t* dst, size_t cap,
                                                 size_t* out_len) {
  if (chunk == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("chunk is null"));
  }
  auto encoded = Place<a11::data::Chunk>(chunk)->ToMsgpack();
  if (!encoded.ok()) {
    return WrapStatus(encoded.status());
  }
  return CopyStringToCaller(*encoded, reinterpret_cast<char*>(dst), cap,
                            out_len);
}

A11_C_API a11_status_t a11_chunk_from_msgpack(a11_bytes_view_t bytes,
                                              a11_chunk_t* out_chunk) {
  if (out_chunk == nullptr || (bytes.size > 0 && bytes.data == nullptr)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  const std::string_view raw(reinterpret_cast<const char*>(bytes.data),
                             bytes.size);
  auto decoded = a11::data::Chunk::FromMsgpack(raw);
  if (!decoded.ok()) {
    return WrapStatus(decoded.status());
  }
  ConstructIn<a11::data::Chunk>(out_chunk, std::move(*decoded));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_status_to_chunk(a11_status_t status,
                                           a11_chunk_t* out_chunk) {
  if (out_chunk == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_chunk is null"));
  }
  auto chunk = a11::actions::StatusToChunk(UnwrapStatus(status));
  if (!chunk.ok()) {
    return WrapStatus(chunk.status());
  }
  ConstructIn<a11::data::Chunk>(out_chunk, std::move(*chunk));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API bool a11_chunk_is_status(const a11_chunk_t* chunk) {
  return chunk != nullptr &&
         a11::actions::IsStatusChunk(*Place<a11::data::Chunk>(chunk));
}

A11_C_API a11_status_t a11_chunk_to_status(const a11_chunk_t* chunk,
                                           a11_status_t* out_decoded_status) {
  if (chunk == nullptr || out_decoded_status == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_decoded_status = A11_STATUS_OK_VALUE;
  auto decoded = a11::actions::StatusFromChunk(*Place<a11::data::Chunk>(chunk));
  if (!decoded.ok()) {
    return WrapStatus(decoded.status());
  }
  *out_decoded_status = WrapStatus(std::move(*decoded));
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_chunk_destroy(a11_chunk_t* chunk) {
  if (chunk == nullptr) {
    return;
  }
  DestroyIn<a11::data::Chunk>(chunk);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
}

A11_C_API void a11_chunk_destroy_batch(a11_chunk_t* chunks, size_t count) {
  if (chunks == nullptr || count == 0) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    DestroyIn<a11::data::Chunk>(&chunks[i]);
  }
  Counters().runtime_handles.fetch_sub(count, std::memory_order_relaxed);
}

/* --- WireMessage --------------------------------------------------------- */

A11_C_API a11_status_t
a11_wire_message_init_empty(a11_wire_message_t* out_message) {
  if (out_message == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_message is null"));
  }
  ConstructIn<a11::data::WireMessage>(out_message);
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_message_from_msgpack(
    a11_bytes_view_t bytes, a11_wire_message_t* out_message) {
  if (out_message == nullptr || (bytes.size > 0 && bytes.data == nullptr)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  const std::string_view raw(reinterpret_cast<const char*>(bytes.data),
                             bytes.size);
  auto decoded = a11::data::WireMessage::FromMsgpack(raw);
  if (!decoded.ok()) {
    return WrapStatus(decoded.status());
  }
  ConstructIn<a11::data::WireMessage>(out_message, std::move(*decoded));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_message_to_msgpack(
    const a11_wire_message_t* message, a11_buffer_t* out_bytes) {
  if (message == nullptr || out_bytes == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto encoded = Place<a11::data::WireMessage>(message)->ToMsgpack();
  if (!encoded.ok()) {
    return WrapStatus(encoded.status());
  }
  ConstructIn<a11::io::Buffer>(out_bytes, absl::Cord(std::move(*encoded)));
  Counters().buffers.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_message_set_header(a11_wire_message_t* message,
                                                   a11_string_view_t key,
                                                   a11_bytes_view_t value) {
  if (message == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("message is null"));
  }
  std::string val;
  if (value.size > 0 && value.data != nullptr) {
    val.assign(reinterpret_cast<const char*>(value.data), value.size);
  }
  Place<a11::data::WireMessage>(message)->headers.insert_or_assign(
      std::string(ToStringView(key)), std::move(val));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_message_add_node_fragment(
    a11_wire_message_t* message, a11_string_view_t node_id,
    const a11_chunk_t* chunk, int32_t seq, bool continued) {
  if (message == nullptr || chunk == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  a11::data::NodeFragment frag;
  frag.id = std::string(ToStringView(node_id));
  frag.data = *Place<a11::data::Chunk>(chunk);
  frag.seq = seq;
  frag.continued = continued;
  Place<a11::data::WireMessage>(message)->node_fragments.push_back(
      std::move(frag));
  return A11_STATUS_OK_VALUE;
}

A11_C_API size_t
a11_wire_message_header_count(const a11_wire_message_t* message) {
  return message == nullptr
             ? 0
             : Place<a11::data::WireMessage>(message)->headers.size();
}

A11_C_API size_t
a11_wire_message_fragment_count(const a11_wire_message_t* message) {
  return message == nullptr
             ? 0
             : Place<a11::data::WireMessage>(message)->node_fragments.size();
}

A11_C_API size_t
a11_wire_message_action_count(const a11_wire_message_t* message) {
  return message == nullptr
             ? 0
             : Place<a11::data::WireMessage>(message)->actions.size();
}

A11_C_API void a11_wire_message_destroy(a11_wire_message_t* message) {
  if (message == nullptr) {
    return;
  }
  DestroyIn<a11::data::WireMessage>(message);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
}

/* --- a11::Future<std::optional<Chunk>> ----------------------------------- */

A11_C_API bool a11_future_optional_chunk_valid(
    const a11_future_optional_chunk_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<std::optional<a11::data::Chunk>>>(future)->valid();
}

A11_C_API bool a11_future_optional_chunk_is_ready(
    const a11_future_optional_chunk_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<std::optional<a11::data::Chunk>>>(future)->IsReady();
}

A11_C_API bool a11_future_optional_chunk_try_take(
    a11_future_optional_chunk_t* future, a11_status_t* out_status,
    bool* out_has_value, a11_chunk_t* out_chunk) {
  if (future == nullptr || out_status == nullptr || out_has_value == nullptr ||
      out_chunk == nullptr || IsZeroed(future)) {
    return false;
  }
  auto* fut = Place<a11::Future<std::optional<a11::data::Chunk>>>(future);
  if (fut->TryGetReady() == nullptr) {
    return false;
  }
  auto res = std::move(*fut).Await();
  *out_has_value = false;
  if (!res.ok()) {
    *out_status = WrapStatus(res.status());
    return true;
  }
  *out_status = A11_STATUS_OK_VALUE;
  if (res->has_value()) {
    ConstructIn<a11::data::Chunk>(out_chunk, std::move(**res));
    Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
    *out_has_value = true;
  }
  return true;
}

A11_C_API a11_status_t a11_future_optional_chunk_await(
    a11_future_optional_chunk_t* future, a11_time_t deadline,
    bool* out_has_value, a11_chunk_t* out_chunk) {
  if (ABSL_PREDICT_FALSE(future == nullptr || out_has_value == nullptr ||
                         out_chunk == nullptr || IsZeroed(future))) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_has_value = false;
  auto* fut = Place<a11::Future<std::optional<a11::data::Chunk>>>(future);
  auto res = fut->TryGetReady() != nullptr
                 ? std::move(*fut).Await()
                 : std::move(*fut).Await(ToAbslTime(deadline));
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  if (res->has_value()) {
    ConstructIn<a11::data::Chunk>(out_chunk, std::move(**res));
    Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
    *out_has_value = true;
  }
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_future_optional_chunk_on_ready(
    const a11_future_optional_chunk_t* future, a11_future_optional_chunk_cb cb,
    void* user_ctx) {
  if (cb == nullptr) {
    return;
  }
  if (future == nullptr || IsZeroed(future)) {
    cb(user_ctx, WrapStatus(absl::InvalidArgumentError("future is empty")),
       false, nullptr);
    return;
  }
  Place<a11::Future<std::optional<a11::data::Chunk>>>(future)->OnReady(
      [cb, user_ctx](const absl::StatusOr<std::optional<a11::data::Chunk>>& r) {
        if (!r.ok()) {
          cb(user_ctx, WrapStatus(r.status()), false, nullptr);
          return;
        }
        if (!r->has_value()) {
          cb(user_ctx, A11_STATUS_OK_VALUE, false, nullptr);
          return;
        }
        a11_chunk_t c{};
        ConstructIn<a11::data::Chunk>(&c, **r);
        Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
        cb(user_ctx, A11_STATUS_OK_VALUE, true, &c);
      });
}

A11_C_API a11_status_t a11_future_optional_chunk_cancel(
    const a11_future_optional_chunk_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
  return WrapStatus(
      Place<a11::Future<std::optional<a11::data::Chunk>>>(future)->Cancel());
}

A11_C_API void a11_future_optional_chunk_destroy(
    a11_future_optional_chunk_t* future) {
  DestroyFuture<std::optional<a11::data::Chunk>>(future);
}

/* --- a11::Future<std::optional<WireMessage>> ----------------------------- */

A11_C_API bool a11_future_optional_wire_message_valid(
    const a11_future_optional_wire_message_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<std::optional<a11::data::WireMessage>>>(future)
      ->valid();
}

A11_C_API bool a11_future_optional_wire_message_is_ready(
    const a11_future_optional_wire_message_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<std::optional<a11::data::WireMessage>>>(future)
      ->IsReady();
}

A11_C_API bool a11_future_optional_wire_message_try_take(
    a11_future_optional_wire_message_t* future, a11_status_t* out_status,
    bool* out_has_value, a11_wire_message_t* out_message) {
  if (future == nullptr || out_status == nullptr || out_has_value == nullptr ||
      out_message == nullptr || IsZeroed(future)) {
    return false;
  }
  auto* fut = Place<a11::Future<std::optional<a11::data::WireMessage>>>(future);
  if (fut->TryGetReady() == nullptr) {
    return false;
  }
  auto res = std::move(*fut).Await();
  *out_has_value = false;
  if (!res.ok()) {
    *out_status = WrapStatus(res.status());
    return true;
  }
  *out_status = A11_STATUS_OK_VALUE;
  if (res->has_value()) {
    ConstructIn<a11::data::WireMessage>(out_message, std::move(**res));
    Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
    *out_has_value = true;
  }
  return true;
}

A11_C_API a11_status_t a11_future_optional_wire_message_await(
    a11_future_optional_wire_message_t* future, a11_time_t deadline,
    bool* out_has_value, a11_wire_message_t* out_message) {
  if (future == nullptr || out_has_value == nullptr || out_message == nullptr ||
      IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_has_value = false;
  auto* fut = Place<a11::Future<std::optional<a11::data::WireMessage>>>(future);
  auto res = std::move(*fut).Await(ToAbslTime(deadline));
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  if (res->has_value()) {
    ConstructIn<a11::data::WireMessage>(out_message, std::move(**res));
    Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
    *out_has_value = true;
  }
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_future_optional_wire_message_on_ready(
    const a11_future_optional_wire_message_t* future,
    a11_future_optional_wire_message_cb cb, void* user_ctx) {
  if (cb == nullptr) {
    return;
  }
  if (future == nullptr || IsZeroed(future)) {
    cb(user_ctx, WrapStatus(absl::InvalidArgumentError("future is empty")),
       false, nullptr);
    return;
  }
  Place<a11::Future<std::optional<a11::data::WireMessage>>>(future)->OnReady(
      [cb, user_ctx](
          const absl::StatusOr<std::optional<a11::data::WireMessage>>& r) {
        if (!r.ok()) {
          cb(user_ctx, WrapStatus(r.status()), false, nullptr);
          return;
        }
        if (!r->has_value()) {
          cb(user_ctx, A11_STATUS_OK_VALUE, false, nullptr);
          return;
        }
        a11_wire_message_t m{};
        ConstructIn<a11::data::WireMessage>(&m, **r);
        Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
        cb(user_ctx, A11_STATUS_OK_VALUE, true, &m);
      });
}

A11_C_API a11_status_t a11_future_optional_wire_message_cancel(
    const a11_future_optional_wire_message_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
  return WrapStatus(
      Place<a11::Future<std::optional<a11::data::WireMessage>>>(future)
          ->Cancel());
}

A11_C_API void a11_future_optional_wire_message_destroy(
    a11_future_optional_wire_message_t* future) {
  DestroyFuture<std::optional<a11::data::WireMessage>>(future);
}

}  // extern "C"
