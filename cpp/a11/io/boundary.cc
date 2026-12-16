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

#include "a11/internal/exception_guard_impl.h"
#include "a11/io/batch.h"
#include "a11/io/source.h"

namespace a11::exception_guard {
template absl::AnyInvocable<absl::Status(const io::FileCompletion&)
                                const noexcept>
    WrapNoexcept(io::FileCompletionVisitor, std::string_view);
template absl::AnyInvocable<absl::Status(io::Bytes) const noexcept>
    WrapNoexcept(std::function<absl::Status(io::Bytes)>, std::string_view);
template absl::AnyInvocable<absl::StatusOr<bool>(const io::Record&)
                                const noexcept>
    WrapNoexcept(std::function<absl::StatusOr<bool>(const io::Record&)>,
                 std::string_view);
}  // namespace a11::exception_guard
