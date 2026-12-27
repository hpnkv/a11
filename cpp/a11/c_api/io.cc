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

#include "a11/c_api/io.h"

#include <algorithm>
#include <cstring>
#include <string_view>
#include <utility>

#include <absl/status/status.h>
#include <absl/strings/cord.h>

#include "a11/c_api/internal.h"
#include "a11/io/buffer.h"
#include "a11/io/buffer_builder.h"

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroyIn;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::WrapStatus;

extern "C" {

A11_C_API a11_status_t a11_buffer_init_copy(a11_bytes_view_t bytes,
                                            a11_buffer_t* out_buffer) {
  if (out_buffer == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("out_buffer must not be null"));
  }
  if (bytes.size > 0 && bytes.data == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("bytes.data is null with nonzero size"));
  }
  if (bytes.size > 0) {
    ConstructIn<a11::io::Buffer>(
        out_buffer,
        absl::Cord(std::string_view(reinterpret_cast<const char*>(bytes.data),
                                    bytes.size)));
  } else {
    ConstructIn<a11::io::Buffer>(out_buffer);
  }
  Counters().buffers.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_buffer_clone(const a11_buffer_t* buffer,
                                        a11_buffer_t* out_buffer) {
  if (buffer == nullptr || out_buffer == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("buffer and out_buffer must not be null"));
  }
  ConstructIn<a11::io::Buffer>(out_buffer, *Place<a11::io::Buffer>(buffer));
  Counters().buffers.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API size_t a11_buffer_size(const a11_buffer_t* buffer) {
  return buffer == nullptr ? 0 : Place<a11::io::Buffer>(buffer)->size();
}

A11_C_API size_t a11_buffer_segment_count(const a11_buffer_t* buffer) {
  if (buffer == nullptr) {
    return 0;
  }
  size_t count = 0;
  for (const auto chunk : Place<a11::io::Buffer>(buffer)->Chunks()) {
    if (!chunk.empty()) {
      ++count;
    }
  }
  return count;
}

A11_C_API size_t a11_buffer_segments(const a11_buffer_t* buffer,
                                     size_t start_index,
                                     a11_bytes_view_t* out_segments,
                                     size_t max_segments) {
  if (buffer == nullptr || out_segments == nullptr || max_segments == 0) {
    return 0;
  }
  size_t seen = 0;
  size_t written = 0;
  for (const auto chunk : Place<a11::io::Buffer>(buffer)->Chunks()) {
    if (chunk.empty()) {
      continue;
    }
    if (seen >= start_index) {
      out_segments[written].data =
          reinterpret_cast<const uint8_t*>(chunk.data());
      out_segments[written].size = chunk.size();
      ++written;
      if (written >= max_segments) {
        break;
      }
    }
    ++seen;
  }
  return written;
}

A11_C_API a11_status_t a11_buffer_copy_to(const a11_buffer_t* buffer,
                                          size_t offset, uint8_t* dst,
                                          size_t dst_size) {
  if (buffer == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("buffer must not be null"));
  }
  if (dst_size > 0 && dst == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("dst is null with nonzero dst_size"));
  }
  const auto& cord = *Place<a11::io::Buffer>(buffer);
  const size_t total = cord.size();
  if (offset > total || dst_size > total - offset) {
    return WrapStatus(absl::OutOfRangeError("buffer copy range out of bounds"));
  }
  if (dst_size == 0) {
    return A11_STATUS_OK_VALUE;
  }
  // Walk chunks directly without allocating a temporary Subcord.
  size_t skip = offset;
  size_t remaining = dst_size;
  size_t out_pos = 0;
  for (const auto chunk : cord.Chunks()) {
    if (remaining == 0) {
      break;
    }
    if (skip >= chunk.size()) {
      skip -= chunk.size();
      continue;
    }
    const size_t take = std::min(remaining, chunk.size() - skip);
    std::memcpy(dst + out_pos, chunk.data() + skip, take);
    out_pos += take;
    remaining -= take;
    skip = 0;
  }
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_buffer_slice(const a11_buffer_t* buffer,
                                        size_t offset, size_t length,
                                        bool detach, a11_buffer_t* out_slice) {
  if (buffer == nullptr || out_slice == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("buffer and out_slice must not be null"));
  }
  const auto& cord = *Place<a11::io::Buffer>(buffer);
  const size_t total = cord.size();
  if (offset > total || length > total - offset) {
    return WrapStatus(
        absl::OutOfRangeError("buffer slice range out of bounds"));
  }
  if (detach) {
    auto detached = a11::io::DetachedSlice(cord, offset, length);
    if (!detached.ok()) {
      return WrapStatus(detached.status());
    }
    ConstructIn<a11::io::Buffer>(out_slice, std::move(*detached));
  } else {
    ConstructIn<a11::io::Buffer>(out_slice, cord.Subcord(offset, length));
  }
  Counters().buffers.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_buffer_destroy(a11_buffer_t* buffer) {
  if (buffer == nullptr) {
    return;
  }
  DestroyIn<a11::io::Buffer>(buffer);
  Counters().buffers.fetch_sub(1, std::memory_order_relaxed);
}

A11_C_API void a11_buffer_destroy_batch(a11_buffer_t* buffers, size_t count) {
  if (buffers == nullptr || count == 0) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    DestroyIn<a11::io::Buffer>(&buffers[i]);
  }
  Counters().buffers.fetch_sub(count, std::memory_order_relaxed);
}

A11_C_API a11_status_t a11_buffer_builder_init(
    size_t slab_bytes, a11_buffer_builder_t* out_builder) {
  if (out_builder == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("out_builder must not be null"));
  }
  a11::io::BufferBuilderOptions opts;
  if (slab_bytes > 0) {
    opts.slab_bytes = slab_bytes;
  }
  ConstructIn<a11::io::BufferBuilder>(out_builder, opts);
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_buffer_builder_append(a11_buffer_builder_t* builder,
                                                 a11_bytes_view_t bytes) {
  if (builder == nullptr || IsZeroed(builder)) {
    return WrapStatus(absl::FailedPreconditionError("builder is empty"));
  }
  if (bytes.size > 0 && bytes.data == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("bytes.data is null with nonzero size"));
  }
  if (bytes.size > 0) {
    Place<a11::io::BufferBuilder>(builder)->Append(std::string_view(
        reinterpret_cast<const char*>(bytes.data), bytes.size));
  }
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_buffer_builder_append_buffer(
    a11_buffer_builder_t* builder, a11_buffer_t* move_buffer) {
  if (builder == nullptr || IsZeroed(builder) || move_buffer == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto* src = Place<a11::io::Buffer>(move_buffer);
  Place<a11::io::BufferBuilder>(builder)->Append(std::move(*src));
  DestroyIn<a11::io::Buffer>(move_buffer);
  Counters().buffers.fetch_sub(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_buffer_builder_reserve(a11_buffer_builder_t* builder,
                                                  size_t min_bytes,
                                                  size_t max_bytes,
                                                  uint8_t** out_writable,
                                                  size_t* out_capacity) {
  if (builder == nullptr || IsZeroed(builder) || out_writable == nullptr ||
      out_capacity == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid reserve arguments"));
  }
  auto span_or =
      Place<a11::io::BufferBuilder>(builder)->Preallocate(min_bytes, max_bytes);
  if (!span_or.ok()) {
    return WrapStatus(span_or.status());
  }
  *out_writable = reinterpret_cast<uint8_t*>(span_or->data());
  *out_capacity = span_or->size();
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_buffer_builder_advance(a11_buffer_builder_t* builder,
                                                  size_t written_bytes) {
  if (builder == nullptr || IsZeroed(builder)) {
    return WrapStatus(absl::FailedPreconditionError("builder is empty"));
  }
  return WrapStatus(
      Place<a11::io::BufferBuilder>(builder)->Postallocate(written_bytes));
}

A11_C_API a11_status_t a11_buffer_builder_commit(a11_buffer_builder_t* builder,
                                                 a11_buffer_t* out_buffer) {
  if (builder == nullptr || IsZeroed(builder) || out_buffer == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("invalid buffer builder commit"));
  }
  a11::io::Buffer finished = Place<a11::io::BufferBuilder>(builder)->Finish();
  DestroyIn<a11::io::BufferBuilder>(builder);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
  ConstructIn<a11::io::Buffer>(out_buffer, std::move(finished));
  Counters().buffers.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_buffer_builder_destroy(a11_buffer_builder_t* builder) {
  if (builder == nullptr || IsZeroed(builder)) {
    return;
  }
  DestroyIn<a11::io::BufferBuilder>(builder);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
}

}  // extern "C"
