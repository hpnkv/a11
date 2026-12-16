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

#ifndef A11_IO_INTERNAL_BATCH_H_
#define A11_IO_INTERNAL_BATCH_H_
#include <optional>

#include <absl/functional/any_invocable.h>

#include "a11/io/batch.h"

namespace a11::io::internal {
using GuardedCompletion =
    absl::AnyInvocable<absl::Status(const FileCompletion&) const noexcept>;
/// Nullopt means no work was accepted and the portable path can run.
std::optional<BatchResult> NativeBatch(std::span<const FileRequest> requests,
                                       const GuardedCompletion& complete,
                                       const BatchOptions& options);

inline size_t RequestSize(const FileRequest& request) {
  return std::visit([](auto bytes) { return bytes.size(); }, request.data);
}

inline FileCompletion RunRequest(const FileRequest& request, size_t id) {
  const auto bytes =
      std::holds_alternative<MutableBytes>(request.data)
          ? request.file->ReadAt(request.offset,
                                 std::get<MutableBytes>(request.data))
          : request.file->WriteAt(request.offset,
                                  std::get<Bytes>(request.data));
  return {id, bytes.ok() ? *bytes : 0, bytes.status()};
}
}  // namespace a11::io::internal
#endif  // A11_IO_INTERNAL_BATCH_H_
