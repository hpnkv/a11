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
#include "a11/search/indexing.h"
#include "a11/search/tree.h"

namespace a11::exception_guard {
template absl::AnyInvocable<absl::Status(const search::IndexProgress&)
                                const noexcept>
    WrapNoexcept(search::IndexProgressVisitor, std::string_view);
template absl::AnyInvocable<absl::Status(const search::IndexedEntry&)
                                const noexcept>
    WrapNoexcept(search::IndexEntryVisitor, std::string_view);
template absl::AnyInvocable<absl::StatusOr<search::DocumentId>(
    const search::TreeEntry&, std::string_view) const noexcept>
    WrapNoexcept(search::IndexIdentity, std::string_view);
template absl::AnyInvocable<absl::StatusOr<search::WalkDecision>(
    const search::TreeEntry&, std::string_view) const noexcept>
    WrapNoexcept(search::WalkVisitor, std::string_view);
template absl::AnyInvocable<absl::StatusOr<bool>(const search::ContextLine&)
                                const noexcept>
    WrapNoexcept(search::ContextVisitor, std::string_view);
template absl::AnyInvocable<absl::StatusOr<bool>(search::Range) const noexcept>
    WrapNoexcept(std::function<absl::StatusOr<bool>(search::Range)>,
                 std::string_view);
template absl::AnyInvocable<absl::StatusOr<bool>(const search::Event&)
                                const noexcept>
    WrapNoexcept(search::Visitor, std::string_view);
template absl::AnyInvocable<absl::StatusOr<bool>(const search::TreeMatch&)
                                const noexcept>
    WrapNoexcept(search::TreeVisitor, std::string_view);
template absl::AnyInvocable<absl::StatusOr<bool>(
    const search::TreeEntry&, std::string_view) const noexcept>
    WrapNoexcept(search::TreeFilter, std::string_view);
template absl::AnyInvocable<absl::Status(const search::Issue&) const noexcept>
    WrapNoexcept(search::IssueVisitor, std::string_view);
template absl::AnyInvocable<absl::Status(const search::TreeProgress&)
                                const noexcept>
    WrapNoexcept(search::ProgressVisitor, std::string_view);
}  // namespace a11::exception_guard
