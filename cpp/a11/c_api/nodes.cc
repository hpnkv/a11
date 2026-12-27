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

#include "a11/c_api/nodes.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <absl/status/status.h>
#include <absl/time/time.h>

#include "a11/c_api/internal.h"
#include "a11/data/types.h"
#include "a11/io/buffer.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/local_chunk_store.h"
#if defined(A11_C_API_HAS_SQLITE)
#include "a11/stores/sqlite_chunk_store.h"
#endif
#if defined(A11_C_API_HAS_REDIS)
#include "a11/stores/redis_chunk_store.h"
#include "redis/client.h"
#endif

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroySharedHandle;
using a11::c_api::internal::InitFuture;
using a11::c_api::internal::InitFutureExact;
using a11::c_api::internal::InitSharedHandle;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::ToUnitFuture;
using a11::c_api::internal::UnwrapStatus;
using a11::c_api::internal::WrapStatus;

namespace {

a11::data::Chunk MakeBytesChunk(a11_bytes_view_t data,
                                a11_string_view_t mimetype) {
  a11::data::Chunk chunk;
  if (data.size > 0 && data.data != nullptr) {
    chunk.data.assign(reinterpret_cast<const char*>(data.data), data.size);
  }
  const std::string_view mime = ToStringView(mimetype);
  if (!mime.empty()) {
    a11::data::ChunkMetadata meta;
    meta.mimetype = std::string(mime);
    chunk.metadata = std::move(meta);
  }
  return chunk;
}

}  // namespace

extern "C" {

/* --- a11::nodes::NodeMap ------------------------------------------------- */

A11_C_API a11_status_t a11_node_map_init(a11_node_map_t* out_map) {
  if (out_map == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_map is null"));
  }
  auto map = a11::nodes::NodeMap::CreateShared();
  if (!map.ok()) {
    return WrapStatus(map.status());
  }
  InitSharedHandle<a11::nodes::NodeMap>(out_map, std::move(*map),
                                        &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_node_map_init_with_sqlite_factory(
    const a11_sqlite_chunk_store_factory_t* factory, a11_node_map_t* out_map) {
  if (factory == nullptr || out_map == nullptr || IsZeroed(factory)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_SQLITE)
  auto sf = RefSharedHandle<a11::stores::SQLiteChunkStoreFactory>(factory);
  if (sf == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("factory is empty"));
  }
  a11::nodes::ChunkStoreFactory fn =
      [sf](std::string id)
      -> absl::StatusOr<std::shared_ptr<a11::stores::ChunkStore>> {
    return sf->Open(id);
  };
  auto map = a11::nodes::NodeMap::CreateShared(std::move(fn));
  if (!map.ok()) {
    return WrapStatus(map.status());
  }
  InitSharedHandle<a11::nodes::NodeMap>(out_map, std::move(*map),
                                        &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  return WrapStatus(absl::UnimplementedError("SQLite support not enabled"));
#endif
}

A11_C_API a11_status_t a11_node_map_init_with_redis_client(
    const a11_redis_client_t* client, a11_string_view_t key_prefix,
    a11_node_map_t* out_map) {
  if (client == nullptr || out_map == nullptr || IsZeroed(client)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_REDIS)
  auto redis = RefSharedHandle<a11::redis::Client>(client);
  if (redis == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("redis client is empty"));
  }
  a11::stores::RedisChunkStoreOptions opts;
  const std::string_view prefix = ToStringView(key_prefix);
  if (!prefix.empty()) {
    opts.key_prefix = std::string(prefix);
  }
  a11::nodes::ChunkStoreFactory fn =
      [redis, opts](std::string id)
      -> absl::StatusOr<std::shared_ptr<a11::stores::ChunkStore>> {
    return a11::stores::RedisChunkStore::CreateShared(std::move(id), redis,
                                                      opts);
  };
  auto map = a11::nodes::NodeMap::CreateShared(std::move(fn));
  if (!map.ok()) {
    return WrapStatus(map.status());
  }
  InitSharedHandle<a11::nodes::NodeMap>(out_map, std::move(*map),
                                        &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)key_prefix;
  return WrapStatus(absl::UnimplementedError("Redis support not enabled"));
#endif
}

A11_C_API a11_status_t a11_node_map_get(a11_node_map_t* map,
                                        a11_string_view_t node_id,
                                        a11_async_node_t* out_node) {
  if (map == nullptr || out_node == nullptr || IsZeroed(map)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::nodes::NodeMap>(map);
  auto node = sp->Get(std::string(ToStringView(node_id)));
  if (!node.ok()) {
    return WrapStatus(node.status());
  }
  InitSharedHandle<a11::nodes::AsyncNode>(out_node, std::move(*node),
                                          &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_node_map_get_if_exists(a11_node_map_t* map,
                                                  a11_string_view_t node_id,
                                                  bool* out_found,
                                                  a11_async_node_t* out_node) {
  if (map == nullptr || out_found == nullptr || out_node == nullptr ||
      IsZeroed(map)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_found = false;
  auto& sp = RefSharedHandle<a11::nodes::NodeMap>(map);
  auto node = sp->GetIfExists(ToStringView(node_id));
  if (!node.ok()) {
    return WrapStatus(node.status());
  }
  if (*node == nullptr) {
    return A11_STATUS_OK_VALUE;
  }
  InitSharedHandle<a11::nodes::AsyncNode>(out_node, std::move(*node),
                                          &Counters().runtime_handles);
  *out_found = true;
  return A11_STATUS_OK_VALUE;
}

A11_C_API bool a11_node_map_contains(const a11_node_map_t* map,
                                     a11_string_view_t node_id) {
  if (map == nullptr || IsZeroed(map)) {
    return false;
  }
  return RefSharedHandle<a11::nodes::NodeMap>(map)->Contains(
      ToStringView(node_id));
}

A11_C_API size_t a11_node_map_size(const a11_node_map_t* map) {
  if (map == nullptr || IsZeroed(map)) {
    return 0;
  }
  return RefSharedHandle<a11::nodes::NodeMap>(map)->Size();
}

A11_C_API void a11_node_map_destroy(a11_node_map_t* map) {
  DestroySharedHandle<a11::nodes::NodeMap>(map, &Counters().runtime_handles);
}

/* --- a11::nodes::AsyncNode ----------------------------------------------- */

A11_C_API a11_status_t a11_async_node_get_id_copy(const a11_async_node_t* node,
                                                  char* dst, size_t cap,
                                                  size_t* out_len) {
  if (node == nullptr || IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("node is empty"));
  }
  auto id = RefSharedHandle<a11::nodes::AsyncNode>(node)->GetId();
  if (!id.ok()) {
    return WrapStatus(id.status());
  }
  return CopyStringToCaller(*id, dst, cap, out_len);
}

A11_C_API a11_status_t a11_async_node_put_chunk(a11_async_node_t* node,
                                                const a11_chunk_t* chunk,
                                                bool final_chunk,
                                                a11_future_unit_t* out_future) {
  if (node == nullptr || chunk == nullptr || out_future == nullptr ||
      IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  InitFuture(out_future,
             ToUnitFuture(sp->PutChunk(*Place<a11::data::Chunk>(chunk),
                                       std::nullopt, final_chunk)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_put_chunk_move(
    a11_async_node_t* node, a11_chunk_t* chunk, bool final_chunk,
    a11_future_unit_t* out_future) {
  if (node == nullptr || chunk == nullptr || out_future == nullptr ||
      IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  InitFuture(out_future,
             ToUnitFuture(sp->PutChunk(
                 std::move(*Place<a11::data::Chunk>(chunk)), std::nullopt,
                 final_chunk)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_put_buffer(
    a11_async_node_t* node, const a11_buffer_t* buffer,
    a11_string_view_t mimetype, bool final_chunk,
    a11_future_unit_t* out_future) {
  if (node == nullptr || buffer == nullptr || out_future == nullptr ||
      IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  const auto& cord = *Place<a11::io::Buffer>(buffer);
  a11::data::Chunk chunk;
  chunk.data.reserve(cord.size());
  for (std::string_view seg : cord.Chunks()) {
    chunk.data.append(seg.data(), seg.size());
  }
  const std::string_view mime = ToStringView(mimetype);
  if (!mime.empty()) {
    a11::data::ChunkMetadata meta;
    meta.mimetype = std::string(mime);
    chunk.metadata = std::move(meta);
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  InitFuture(out_future,
             ToUnitFuture(sp->PutChunk(std::move(chunk), std::nullopt,
                                       final_chunk)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_put_bytes(a11_async_node_t* node,
                                                a11_bytes_view_t data,
                                                a11_string_view_t mimetype,
                                                bool final_chunk,
                                                a11_future_unit_t* out_future) {
  if (node == nullptr || out_future == nullptr || IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  if (data.size > 0 && data.data == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("data is null with size > 0"));
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  InitFuture(out_future,
             ToUnitFuture(sp->PutChunk(MakeBytesChunk(data, mimetype),
                                       std::nullopt, final_chunk)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_put_bytes_batch(
    a11_async_node_t* node, const a11_put_bytes_item_t* items, size_t count,
    size_t* out_submitted, bool* out_has_pending,
    a11_future_unit_t* out_pending_future) {
  if (node == nullptr || out_has_pending == nullptr || IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_has_pending = false;
  if (out_submitted != nullptr) {
    *out_submitted = 0;
  }
  if (count == 0) {
    return A11_STATUS_OK_VALUE;
  }
  if (items == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("items is null"));
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  size_t submitted = 0;
  for (size_t i = 0; i < count; ++i) {
    if (items[i].data.size > 0 && items[i].data.data == nullptr) {
      if (out_submitted != nullptr) {
        *out_submitted = submitted;
      }
      return WrapStatus(
          absl::InvalidArgumentError("batch item has null data"));
    }
    auto fut = sp->PutChunk(MakeBytesChunk(items[i].data, items[i].mimetype),
                            std::nullopt, items[i].final_chunk);
    ++submitted;
    if (const auto* ready = fut.TryGetReady(); ready != nullptr) {
      if (!ready->ok()) {
        if (out_submitted != nullptr) {
          *out_submitted = submitted;
        }
        return WrapStatus(ready->status());
      }
      continue;
    }
    if (out_submitted != nullptr) {
      *out_submitted = submitted;
    }
    if (out_pending_future != nullptr) {
      InitFuture(out_pending_future, ToUnitFuture(std::move(fut)));
      *out_has_pending = true;
    }
    return A11_STATUS_OK_VALUE;
  }
  if (out_submitted != nullptr) {
    *out_submitted = submitted;
  }
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_finalize(a11_async_node_t* node,
                                               bool wait, bool close_writer,
                                               a11_future_unit_t* out_future) {
  if (node == nullptr || out_future == nullptr || IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  a11::nodes::FinalizeOptions opts;
  opts.wait = wait;
  opts.close = close_writer;
  InitFuture(out_future, sp->Finalize(opts));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_next_chunk(
    a11_async_node_t* node, int64_t timeout_nanos,
    a11_future_optional_chunk_t* out_future) {
  if (node == nullptr || out_future == nullptr || IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  const absl::Duration timeout = timeout_nanos < 0
                                     ? absl::InfiniteDuration()
                                     : absl::Nanoseconds(timeout_nanos);
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  InitFutureExact<std::optional<a11::data::Chunk>>(out_future,
                                                   sp->NextChunk(timeout));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_try_take_chunks(
    a11_async_node_t* node, a11_chunk_t* out_chunks, size_t max_chunks,
    int64_t pending_timeout_nanos, size_t* out_count, bool* out_eof,
    bool* out_has_pending, a11_future_optional_chunk_t* out_pending_future) {
  if (node == nullptr || out_count == nullptr || out_eof == nullptr ||
      IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_count = 0;
  *out_eof = false;
  if (out_has_pending != nullptr) {
    *out_has_pending = false;
  }
  if (max_chunks == 0 || out_chunks == nullptr) {
    return A11_STATUS_OK_VALUE;
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  if (auto ready = sp->TryNextChunksSync(max_chunks); ready.has_value()) {
    if (!ready->ok()) {
      return WrapStatus(ready->status());
    }
    size_t taken = 0;
    for (std::optional<a11::data::Chunk>& item : **ready) {
      if (!item.has_value()) {
        *out_eof = true;
        break;
      }
      ConstructIn<a11::data::Chunk>(&out_chunks[taken], std::move(*item));
      Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
      ++taken;
    }
    *out_count = taken;
    return A11_STATUS_OK_VALUE;
  }
  if (out_pending_future == nullptr) {
    return A11_STATUS_OK_VALUE;
  }
  const absl::Duration timeout = pending_timeout_nanos < 0
                                     ? absl::InfiniteDuration()
                                     : absl::Nanoseconds(pending_timeout_nanos);
  auto fut = sp->NextChunk(timeout);
  if (fut.TryGetReady() != nullptr) {
    auto res = std::move(fut).Await();
    if (!res.ok()) {
      return WrapStatus(res.status());
    }
    if (!res->has_value()) {
      *out_eof = true;
      return A11_STATUS_OK_VALUE;
    }
    ConstructIn<a11::data::Chunk>(&out_chunks[0], std::move(**res));
    Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
    *out_count = 1;
    return A11_STATUS_OK_VALUE;
  }
  InitFutureExact<std::optional<a11::data::Chunk>>(out_pending_future,
                                                   std::move(fut));
  if (out_has_pending != nullptr) {
    *out_has_pending = true;
  }
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_async_node_wait_for_buffer_to_drain(
    a11_async_node_t* node, a11_future_unit_t* out_future) {
  if (node == nullptr || out_future == nullptr || IsZeroed(node)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::nodes::AsyncNode>(node);
  InitFuture(out_future, sp->WaitForBufferToDrain());
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_async_node_cancel_reader(a11_async_node_t* node) {
  if (node != nullptr && !IsZeroed(node)) {
    RefSharedHandle<a11::nodes::AsyncNode>(node)->CancelReader();
  }
}

A11_C_API void a11_async_node_abort_with_status(a11_async_node_t* node,
                                                a11_status_t status) {
  if (node != nullptr && !IsZeroed(node)) {
    RefSharedHandle<a11::nodes::AsyncNode>(node)->AbortWithStatus(
        UnwrapStatus(status));
  }
}

A11_C_API void a11_async_node_close(a11_async_node_t* node) {
  if (node != nullptr && !IsZeroed(node)) {
    RefSharedHandle<a11::nodes::AsyncNode>(node)->Close();
  }
}

A11_C_API void a11_async_node_destroy(a11_async_node_t* node) {
  DestroySharedHandle<a11::nodes::AsyncNode>(node, &Counters().runtime_handles);
}

}  // extern "C"
