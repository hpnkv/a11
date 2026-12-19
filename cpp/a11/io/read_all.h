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

/**
 * @file
 * @brief Accumulate bounded bytes with a caller-provided synchronous reader.
 */
#ifndef A11_IO_READ_ALL_H_
#define A11_IO_READ_ALL_H_
#include <algorithm>
#include <limits>
#include <span>
#include <string>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>

#include "a11/exception_guard.h"
#include "a11/io/buffer_builder.h"

namespace a11::io {
struct ReadAllOptions {
  /// Maximum result length. Limit detection may consume one additional byte.
  size_t max_bytes = std::numeric_limits<size_t>::max();
  /// Allocation hint, never an EOF or consistency guarantee. Cap untrusted
  /// hints before passing them; they may reserve up to max_bytes immediately.
  size_t expected_bytes = 0;
  size_t block_bytes = 64 * 1024;  ///< Read request bound, in [1, 16 MiB].
};

/// Reader accepts span<char> and returns StatusOr<size_t>; zero means EOF.
/// Short reads continue. Returned bytes never exceed max_bytes. Detecting EOF
/// at the limit can consume one extra byte. A failed operation discards output.
/// The result may retain its size-hint allocation; DetachExcessCapacity can
/// release excessive capacity when the source is shorter than its hint.
/// The reader borrows writable storage only until it returns and checks its own
/// cancellation/deadline policy. Source consistency remains with the reader.
/// No scheduler or Source object is required. Exceptions use the template
/// caller's exception boundary; ordinary A11 readers report through Status.
template <class Reader>
absl::StatusOr<std::string> ReadAll(Reader&& read,
                                    ReadAllOptions options = {}) {
  if (options.block_bytes == 0 || options.block_bytes > 16 * 1024 * 1024) {
    return absl::InvalidArgumentError("Read block must be 1..16 MiB");
  }
  std::string output;
  const auto limit = std::min(options.max_bytes, output.max_size());
  const auto expected = std::min(options.expected_bytes, limit);
  output.reserve(expected);
  auto invoke = [&](std::span<char> destination) -> absl::StatusOr<size_t> {
    absl::StatusOr<size_t> result;
    ABSL_RETURN_IF_ERROR(exception_guard::Attempt(
        [&] { result = read(destination); }, "byte reader"));
    if (result.ok() && *result > destination.size()) {
      return absl::DataLossError("Reader exceeded writable span");
    }
    return result;
  };
  while (true) {
    // Probe an exhausted size hint before allocating another output block.
    if (output.size() == expected || output.size() == limit) {
      char next;
      ABSL_ASSIGN_OR_RETURN(const auto count,
                            invoke(std::span<char>(&next, 1)));
      if (count == 0) {
        return output;
      }
      if (output.size() == limit) {
        return absl::ResourceExhaustedError("Input exceeds byte limit");
      }
      output.push_back(next);
    }
    const size_t begin = output.size();
    const auto remaining = begin < expected ? expected - begin : limit - begin;
    const auto request = std::min(options.block_bytes, remaining);
    if (request == 0) {
      continue;
    }
    output.resize(begin + request);
    ABSL_ASSIGN_OR_RETURN(
        const auto count,
        invoke(std::span<char>(output.data() + begin, request)));
    output.resize(begin + count);
    if (count == 0) {
      return output;
    }
  }
}

/// Chunked zero-coalesce counterpart to ReadAll() returning an immutable
/// Buffer. Reads directly into uninitialized slabs via BufferBuilder, avoiding
/// std::string's 2x geometric realloc+copy spikes and zero-initialization.
template <class Reader>
absl::StatusOr<Buffer> ReadAllBuffer(Reader&& read,
                                     ReadAllOptions options = {}) {
  if (options.block_bytes == 0 || options.block_bytes > 16 * 1024 * 1024) {
    return absl::InvalidArgumentError("Read block must be 1..16 MiB");
  }
  const size_t slab_hint =
      options.expected_bytes > 0
          ? std::clamp(options.expected_bytes, BufferBuilder::kMinSlabBytes,
                       std::min<size_t>(options.block_bytes, 1024 * 1024))
          : std::clamp(options.block_bytes, BufferBuilder::kMinSlabBytes,
                       BufferBuilder::kMaxSlabBytes);
  BufferBuilder builder({.slab_bytes = slab_hint});
  auto invoke = [&](std::span<char> destination) -> absl::StatusOr<size_t> {
    absl::StatusOr<size_t> result;
    ABSL_RETURN_IF_ERROR(exception_guard::Attempt(
        [&] { result = read(destination); }, "byte reader"));
    if (result.ok() && *result > destination.size()) {
      return absl::DataLossError("Reader exceeded writable span");
    }
    return result;
  };
  while (true) {
    if (builder.size() == options.max_bytes) {
      char next = 0;
      ABSL_ASSIGN_OR_RETURN(const auto count,
                            invoke(std::span<char>(&next, 1)));
      if (count == 0) {
        return builder.Finish();
      }
      return absl::ResourceExhaustedError("Input exceeds byte limit");
    }
    const size_t remaining = options.max_bytes - builder.size();
    const size_t request = std::min(options.block_bytes, remaining);
    ABSL_ASSIGN_OR_RETURN(auto span, builder.Preallocate(request, request));
    ABSL_ASSIGN_OR_RETURN(const auto count, invoke(span));
    ABSL_RETURN_IF_ERROR(builder.Postallocate(count));
    if (count == 0) {
      return builder.Finish();
    }
  }
}
}  // namespace a11::io
#endif  // A11_IO_READ_ALL_H_
