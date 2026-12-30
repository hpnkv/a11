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

#include "redis/reply.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/cord.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>

#include "redis/outcome.h"

namespace a11::redis {
namespace {

std::string_view TypeName(ReplyType type) noexcept {
  switch (type) {
    case ReplyType::kNull:
      return "null";
    case ReplyType::kString:
      return "string";
    case ReplyType::kInteger:
      return "integer";
    case ReplyType::kDouble:
      return "double";
    case ReplyType::kBoolean:
      return "boolean";
    case ReplyType::kArray:
      return "array";
    case ReplyType::kMap:
      return "map";
    case ReplyType::kSet:
      return "set";
    case ReplyType::kError:
      return "error";
  }
  return "unknown";
}

absl::Status WrongType(ReplyType actual, std::string_view expected) {
  return absl::FailedPreconditionError(
      absl::StrCat("Redis reply is ", TypeName(actual), ", not ", expected));
}

}  // namespace

absl::Status MapRedisErrorStatus(std::string message) {
  const std::string upper = absl::AsciiStrToUpper(message);
  absl::Status status;
  if (absl::StartsWith(upper, "NOAUTH") ||
      absl::StartsWith(upper, "WRONGPASS")) {
    status = absl::UnauthenticatedError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "NOPERM")) {
    status = absl::PermissionDeniedError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "NOSCRIPT")) {
    status = absl::NotFoundError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "LOADING") ||
             absl::StartsWith(upper, "BUSY") ||
             absl::StartsWith(upper, "CLUSTERDOWN") ||
             absl::StartsWith(upper, "TRYAGAIN") ||
             absl::StartsWith(upper, "MASTERDOWN") ||
             absl::StartsWith(upper, "READONLY")) {
    status = absl::UnavailableError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "OOM")) {
    status = absl::ResourceExhaustedError(absl::StrCat("Redis: ", message));
  } else if (absl::StartsWith(upper, "CROSSSLOT") ||
             absl::StartsWith(upper, "WRONGTYPE")) {
    status = absl::InvalidArgumentError(absl::StrCat("Redis: ", message));
  } else {
    status = absl::FailedPreconditionError(absl::StrCat("Redis: ", message));
  }
  status.SetPayload(kRedisErrorPayload, absl::Cord(std::move(message)));
  return status;
}

Reply Reply::Null() { return Reply(ReplyType::kNull); }

Reply Reply::String(std::string value) {
  return Reply(ReplyType::kString, Storage(std::move(value)));
}

Reply Reply::Integer(std::int64_t value) {
  return Reply(ReplyType::kInteger, Storage(value));
}

Reply Reply::Double(double value) {
  return Reply(ReplyType::kDouble, Storage(value));
}

Reply Reply::Boolean(bool value) {
  return Reply(ReplyType::kBoolean, Storage(value));
}

Reply Reply::Array(std::vector<Reply> values) {
  return Reply(ReplyType::kArray, Storage(std::move(values)));
}

Reply Reply::Map(std::vector<Reply> alternating_keys_and_values) {
  return Reply(ReplyType::kMap, Storage(std::move(alternating_keys_and_values)));
}

Reply Reply::Set(std::vector<Reply> values) {
  return Reply(ReplyType::kSet, Storage(std::move(values)));
}

Reply Reply::Error(std::string message) {
  return Reply(ReplyType::kError, Storage(std::move(message)));
}

absl::StatusOr<std::string> Reply::AsString() const {
  ABSL_ASSIGN_OR_RETURN(std::string_view value, AsStringView());
  return std::string(value);
}

absl::StatusOr<std::string_view> Reply::AsStringView() const {
  if (type_ != ReplyType::kString) {
    return WrongType(type_, "a string");
  }
  return std::string_view(std::get<std::string>(storage_));
}

absl::StatusOr<std::int64_t> Reply::AsInteger() const {
  if (type_ != ReplyType::kInteger) {
    return WrongType(type_, "an integer");
  }
  return std::get<std::int64_t>(storage_);
}

absl::StatusOr<double> Reply::AsDouble() const {
  if (type_ != ReplyType::kDouble) {
    return WrongType(type_, "a double");
  }
  return std::get<double>(storage_);
}

absl::StatusOr<bool> Reply::AsBoolean() const {
  if (type_ != ReplyType::kBoolean) {
    return WrongType(type_, "a boolean");
  }
  return std::get<bool>(storage_);
}

absl::StatusOr<const std::vector<Reply>* absl_nonnull> Reply::AsElements()
    const {
  if (type_ != ReplyType::kArray && type_ != ReplyType::kMap &&
      type_ != ReplyType::kSet) {
    return WrongType(type_, "an aggregate");
  }
  return &std::get<std::vector<Reply>>(storage_);
}

absl::StatusOr<std::string_view> Reply::AsError() const {
  if (type_ != ReplyType::kError) {
    return WrongType(type_, "an error");
  }
  return std::string_view(std::get<std::string>(storage_));
}

absl::Status Reply::ErrorAsStatus() const {
  if (type_ != ReplyType::kError) {
    return absl::OkStatus();
  }
  return MapRedisErrorStatus(std::get<std::string>(storage_));
}

std::string Reply::DebugString() const {
  switch (type_) {
    case ReplyType::kNull:
      return "null";
    case ReplyType::kString:
      return absl::StrCat("b'", absl::CEscape(std::get<std::string>(storage_)),
                          "'");
    case ReplyType::kError:
      return absl::StrCat("error('",
                          absl::CEscape(std::get<std::string>(storage_)), "')");
    case ReplyType::kInteger:
      return absl::StrCat(std::get<std::int64_t>(storage_));
    case ReplyType::kDouble:
      return absl::StrCat(std::get<double>(storage_));
    case ReplyType::kBoolean:
      return std::get<bool>(storage_) ? "true" : "false";
    case ReplyType::kArray:
    case ReplyType::kMap:
    case ReplyType::kSet: {
      const auto& elements = std::get<std::vector<Reply>>(storage_);
      return absl::StrCat(
          TypeName(type_), "(",
          absl::StrJoin(elements, ", ",
                        [](std::string* output, const Reply& child) {
                          absl::StrAppend(output, child.DebugString());
                        }),
          ")");
    }
  }
  return "unknown";
}

}  // namespace a11::redis
