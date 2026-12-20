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

#include "a11/status.h"

#include <string>
#include <utility>

#include <absl/container/flat_hash_set.h>
#include <absl/status/status_macros.h>
#include <absl/strings/cord.h>
#include <absl/strings/escaping.h>
#include <absl/strings/str_cat.h>
#include <nlohmann/json.hpp>

#include "a11/json_codec.h"

namespace a11 {
namespace {

constexpr size_t kMaximumStatusPayloads = 64;
constexpr size_t kMaximumStatusPayloadUrlBytes = 1024;
constexpr size_t kMaximumStatusEncodedPayloadBytes = 1048576;
constexpr size_t kMaximumStatusPayloadBytes = 1048576;

bool IsCanonicalCode(std::int64_t code) {
  return code >= static_cast<std::int64_t>(absl::StatusCode::kOk) &&
         code <= static_cast<std::int64_t>(absl::StatusCode::kUnauthenticated);
}

}  // namespace

absl::StatusCode StatusCodeFromHttp(int http_code) {
  if (http_code >= 200 && http_code < 300) {
    return absl::StatusCode::kOk;
  }
  switch (http_code) {
    case 400:
      return absl::StatusCode::kInvalidArgument;
    case 401:
      return absl::StatusCode::kUnauthenticated;
    case 403:
      return absl::StatusCode::kPermissionDenied;
    case 404:
      return absl::StatusCode::kNotFound;
    case 409:
      return absl::StatusCode::kAborted;
    case 429:
      return absl::StatusCode::kResourceExhausted;
    case 501:
      return absl::StatusCode::kUnimplemented;
    case 503:
      return absl::StatusCode::kUnavailable;
    default:
      break;
  }
  if (http_code >= 400 && http_code < 500) {
    return absl::StatusCode::kFailedPrecondition;
  }
  if (http_code >= 500 && http_code < 600) {
    return absl::StatusCode::kInternal;
  }
  return absl::StatusCode::kUnknown;
}

int StatusCodeToHttp(absl::StatusCode code) {
  switch (code) {
    case absl::StatusCode::kOk:
      return 200;
    case absl::StatusCode::kCancelled:
      return 499;
    case absl::StatusCode::kInvalidArgument:
    case absl::StatusCode::kFailedPrecondition:
    case absl::StatusCode::kOutOfRange:
      return 400;
    case absl::StatusCode::kDeadlineExceeded:
      return 504;
    case absl::StatusCode::kNotFound:
      return 404;
    case absl::StatusCode::kAlreadyExists:
    case absl::StatusCode::kAborted:
      return 409;
    case absl::StatusCode::kPermissionDenied:
      return 403;
    case absl::StatusCode::kResourceExhausted:
      return 429;
    case absl::StatusCode::kUnimplemented:
      return 501;
    case absl::StatusCode::kUnavailable:
      return 503;
    case absl::StatusCode::kUnauthenticated:
      return 401;
    case absl::StatusCode::kUnknown:
    case absl::StatusCode::kInternal:
    case absl::StatusCode::kDataLoss:
      return 500;
    default:
      return 500;
  }
}

absl::StatusCode StatusCodeFromWebSocket(std::uint16_t close_code) {
  switch (close_code) {
    case 1000:
      return absl::StatusCode::kOk;
    case 1001:
      return absl::StatusCode::kAborted;
    case 1002:
    case 1003:
    case 1007:
      return absl::StatusCode::kInvalidArgument;
    case 1008:
      return absl::StatusCode::kPermissionDenied;
    case 1009:
      return absl::StatusCode::kResourceExhausted;
    case 1011:
      return absl::StatusCode::kInternal;
    case 1012:
    case 1013:
      return absl::StatusCode::kUnavailable;
    case 4000:
      return absl::StatusCode::kCancelled;
    case 4002:
      return absl::StatusCode::kInvalidArgument;
    case 4003:
      return absl::StatusCode::kDeadlineExceeded;
    case 4004:
      return absl::StatusCode::kNotFound;
    case 4005:
      return absl::StatusCode::kAlreadyExists;
    case 4006:
      return absl::StatusCode::kPermissionDenied;
    case 4007:
      return absl::StatusCode::kUnauthenticated;
    case 4008:
      return absl::StatusCode::kResourceExhausted;
    case 4009:
      return absl::StatusCode::kFailedPrecondition;
    case 4010:
      return absl::StatusCode::kAborted;
    case 4011:
      return absl::StatusCode::kOutOfRange;
    case 4012:
      return absl::StatusCode::kUnimplemented;
    case 4013:
      return absl::StatusCode::kInternal;
    case 4014:
      return absl::StatusCode::kUnavailable;
    case 4015:
      return absl::StatusCode::kDataLoss;
    case 4001:
    default:
      return absl::StatusCode::kUnknown;
  }
}

std::uint16_t StatusCodeToWebSocket(absl::StatusCode code) {
  if (code == absl::StatusCode::kOk) {
    return 1000;
  }
  const int raw = static_cast<int>(code);
  if (raw >= 1 && raw <= 15) {
    return static_cast<std::uint16_t>(3999 + raw);
  }
  if (code == absl::StatusCode::kUnauthenticated) {
    return 4007;
  }
  return 4001;
}

namespace {

bool IsPayloadDetail(const nlohmann::json& detail) {
  const auto type = detail.find("type");
  return type != detail.end() && type->is_string() &&
         type->get_ref<const std::string&>() == kStatusPayloadDetailType;
}

absl::StatusOr<nlohmann::json> EncodeDetails(const absl::Status& status) {
  auto details = nlohmann::json::array();
  bool structured_details = false;
  if (const auto stored = status.GetPayload(kStatusDetailsPayloadUrl)) {
    auto parsed = ParseJson(std::string(*stored), "status details");
    if (parsed.ok() && parsed->is_array()) {
      details = *std::move(parsed);
      structured_details = true;
    }
  }
  // Object keys sort the opaque attachments independently of Abseil's order.
  auto payloads = nlohmann::json::object();
  size_t payload_bytes = 0;
  absl::Status validation;
  status.ForEachPayload([&](std::string_view url, const absl::Cord& payload) {
    if (!validation.ok() ||
        (structured_details && url == kStatusDetailsPayloadUrl)) {
      return;
    }
    if (url.empty() || !IsValidUtf8(url)) {
      validation = absl::InvalidArgumentError("Invalid Status payload URL");
      return;
    }
    if (payloads.size() >= kMaximumStatusPayloads ||
        url.size() > kMaximumStatusPayloadUrlBytes ||
        payload.size() > kMaximumStatusEncodedPayloadBytes / 4 * 3 ||
        payload.size() > kMaximumStatusPayloadBytes - payload_bytes) {
      validation =
          absl::ResourceExhaustedError("Status payload budget exceeded");
      return;
    }
    payload_bytes += payload.size();
    payloads[std::string(url)] = absl::Base64Escape(std::string(payload));
  });
  ABSL_RETURN_IF_ERROR(validation);
  for (const auto& [url, value] : payloads.items()) {
    details.push_back({{"type", kStatusPayloadDetailType},
                       {"type_url", url},
                       {"value", value}});
  }
  return details;
}

absl::StatusOr<absl::Status> DecodeDetails(absl::StatusCode code,
                                           std::string_view message,
                                           const nlohmann::json& details) {
  absl::Status status(code, message);
  auto structured = nlohmann::json::array();
  absl::flat_hash_set<std::string> urls;
  size_t payload_bytes = 0;
  for (const auto& detail : details) {
    if (!detail.is_object()) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(
          absl::InvalidArgumentError("Each Status detail must be an object"));
      return result;
    }
    if (!IsPayloadDetail(detail)) {
      structured.push_back(detail);
      continue;
    }
    const auto url = detail.find("type_url");
    const auto value = detail.find("value");
    if (detail.size() != 3 || url == detail.end() || !url->is_string() ||
        value == detail.end() || !value->is_string() || status.ok()) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(
          absl::InvalidArgumentError("Invalid Status payload detail"));
      return result;
    }
    const auto& key = url->get_ref<const std::string&>();
    const auto& encoded = value->get_ref<const std::string&>();
    std::string decoded;
    if (key.empty() || key.size() > kMaximumStatusPayloadUrlBytes ||
        !IsValidUtf8(key) || urls.size() >= kMaximumStatusPayloads ||
        !urls.insert(key).second ||
        encoded.size() > kMaximumStatusEncodedPayloadBytes ||
        !absl::Base64Unescape(encoded, &decoded) ||
        absl::Base64Escape(decoded) != encoded ||
        decoded.size() > kMaximumStatusPayloadBytes - payload_bytes) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(
          absl::InvalidArgumentError("Invalid Status payload detail"));
      return result;
    }
    payload_bytes += decoded.size();
    status.SetPayload(key, absl::Cord(decoded));
  }
  if (!structured.empty()) {
    if (urls.find(kStatusDetailsPayloadUrl) != urls.end()) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(
          absl::InvalidArgumentError("Conflicting Status details payload"));
      return result;
    }
    auto encoded = DumpJson(structured, "status details");
    if (!encoded.ok()) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(encoded.status());
      return result;
    }
    status.SetPayload(kStatusDetailsPayloadUrl, absl::Cord(*encoded));
  }
  return absl::StatusOr<absl::Status>(std::in_place, std::move(status));
}

}  // namespace

absl::Status MakeStatus(absl::StatusCode code, std::string_view message,
                        const nlohmann::json& details) {
  if (code == absl::StatusCode::kOk || !details.is_array()) {
    return {code, message};
  }
  auto decoded = DecodeDetails(code, message, details);
  return decoded.ok() ? *std::move(decoded) : decoded.status();
}

nlohmann::json StatusDetails(const absl::Status& status) {
  auto details = EncodeDetails(status);
  if (details.ok()) {
    return *std::move(details);
  }
  if (const auto stored = status.GetPayload(kStatusDetailsPayloadUrl)) {
    auto parsed = ParseJson(std::string(*stored), "status details");
    if (parsed.ok() && parsed->is_array()) {
      return *std::move(parsed);
    }
  }
  return nlohmann::json::array();
}

absl::StatusOr<nlohmann::json> StatusToJson(const absl::Status& status) {
  ABSL_ASSIGN_OR_RETURN(auto details, EncodeDetails(status));
  return nlohmann::json{{"code", static_cast<int>(status.code())},
                        {"message", std::string(status.message())},
                        {"details", std::move(details)}};
}

nlohmann::json StatusToJsonOrEmptyDetails(const absl::Status& status) {
  absl::StatusOr<nlohmann::json> encoded = StatusToJson(status);
  if (encoded.ok()) {
    return std::move(*encoded);
  }
  return nlohmann::json{{"code", static_cast<int>(status.code())},
                        {"message", std::string(status.message())},
                        {"details", nlohmann::json::array()}};
}

absl::StatusOr<absl::Status> StatusFromJson(const nlohmann::json& value) {
  const auto invalid = [](std::string_view message) {
    absl::StatusOr<absl::Status> result;
    result.AssignStatus(absl::InvalidArgumentError(message));
    return result;
  };
  if (!value.is_object() || value.find("code") == value.end() ||
      !value["code"].is_number_integer() ||
      value.find("message") == value.end() || !value["message"].is_string()) {
    return invalid("JSON does not contain a valid Status");
  }
  if (value["code"].is_number_unsigned() &&
      value["code"].get<std::uint64_t>() > 16) {
    return invalid("Status code is not canonical");
  }
  const std::int64_t raw_code = value["code"].get<std::int64_t>();
  if (!IsCanonicalCode(raw_code)) {
    return invalid("Status code is not canonical");
  }
  if (value.find("payloads") != value.end()) {
    return invalid("Status attachments belong in details");
  }
  const auto found = value.find("details");
  if (found != value.end() && !found->is_array()) {
    return invalid("Status details must be an array");
  }
  return DecodeDetails(static_cast<absl::StatusCode>(raw_code),
                       value["message"].get_ref<const std::string&>(),
                       found == value.end() ? nlohmann::json::array() : *found);
}

}  // namespace a11
