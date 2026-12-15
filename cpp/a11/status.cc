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

absl::Status MakeStatus(absl::StatusCode code, std::string_view message,
                        const nlohmann::json& details) {
  absl::Status status(code, message);
  if (details.is_array() && !details.empty()) {
    // Details reach here from a peer or from an application, so a string in
    // them may not be valid UTF-8 -- which is a bad payload rather than a bug,
    // and becomes an error status.
    absl::StatusOr<std::string> encoded = DumpJson(details, "status details");
    if (!encoded.ok()) {
      return absl::InternalError(absl::StrCat(
          "Failed to encode status details: ", encoded.status().message()));
    }
    status.SetPayload(kStatusDetailsPayloadUrl, absl::Cord(*encoded));
  }
  return status;
}

nlohmann::json StatusDetails(const absl::Status& status) {
  const std::optional<absl::Cord> payload =
      status.GetPayload(kStatusDetailsPayloadUrl);
  if (!payload.has_value()) {
    return nlohmann::json::array();
  }
  absl::Cord mutable_payload = *payload;
  absl::StatusOr<nlohmann::json> details =
      ParseJson(std::string(mutable_payload.Flatten()), "status details");
  if (!details.ok() || !details->is_array()) {
    return nlohmann::json::array();
  }
  return std::move(*details);
}

absl::StatusOr<nlohmann::json> StatusToJson(const absl::Status& status) {
  // Apply the same payload budgets as the decoder before allocating base64.
  nlohmann::json result{{"code", static_cast<int>(status.code())},
                        {"message", std::string(status.message())},
                        {"details", StatusDetails(status)}};
  nlohmann::json payloads = nlohmann::json::object();
  size_t payload_bytes = 0;
  absl::Status validation;
  status.ForEachPayload([&](std::string_view url, const absl::Cord& payload) {
    if (!validation.ok()) {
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
  if (!payloads.empty()) {
    result["payloads"] = std::move(payloads);
  }
  return result;
}

nlohmann::json StatusToJsonOrEmptyDetails(const absl::Status& status) {
  absl::StatusOr<nlohmann::json> encoded = StatusToJson(status);
  if (encoded.ok()) {
    return std::move(*encoded);
  }
  // Diagnostic fallback retains code and message when payloads exceed budgets.
  return nlohmann::json{{"code", static_cast<int>(status.code())},
                        {"message", std::string(status.message())},
                        {"details", nlohmann::json::array()}};
}

absl::StatusOr<absl::Status> StatusFromJson(const nlohmann::json& value) {
  // Every read below is preceded by the check that makes it well-typed, so
  // nlohmann has nothing to raise about: `find` before a subscript, and
  // `is_number_integer`/`is_string`/`is_array` before a `get`.
  if (!value.is_object() || value.find("code") == value.end() ||
      !value["code"].is_number_integer() ||
      value.find("message") == value.end() || !value["message"].is_string()) {
    absl::StatusOr<absl::Status> result;
    result.AssignStatus(
        absl::InvalidArgumentError("JSON does not contain a valid Status"));
    return result;
  }
  const std::int64_t raw_code = value["code"].get<std::int64_t>();
  if (!IsCanonicalCode(raw_code)) {
    absl::StatusOr<absl::Status> result;
    result.AssignStatus(
        absl::InvalidArgumentError("Status code is not canonical"));
    return result;
  }
  nlohmann::json details = nlohmann::json::array();
  if (value.find("details") != value.end()) {
    details = value["details"];
    if (!details.is_array()) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(
          absl::InvalidArgumentError("Status details must be an array"));
      return result;
    }
  }
  auto status = MakeStatus(static_cast<absl::StatusCode>(raw_code),
                           value["message"].get<std::string>(), details);
  const auto payloads = value.find("payloads");
  if (payloads != value.end()) {
    if (!payloads->is_object() || payloads->size() > kMaximumStatusPayloads) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(
          absl::InvalidArgumentError("Invalid Status payloads"));
      return result;
    }
    size_t bytes = 0;
    for (auto item = payloads->begin(); item != payloads->end(); ++item) {
      std::string decoded;
      if (item.key().empty() ||
          item.key().size() > kMaximumStatusPayloadUrlBytes ||
          !item.value().is_string() ||
          item.value().get_ref<const std::string&>().size() >
              kMaximumStatusEncodedPayloadBytes ||
          !absl::Base64Unescape(item.value().get_ref<const std::string&>(),
                                &decoded)) {
        absl::StatusOr<absl::Status> result;
        result.AssignStatus(
            absl::InvalidArgumentError("Invalid Status payload"));
        return result;
      }
      bytes += decoded.size();
      if (bytes > kMaximumStatusPayloadBytes || status.ok()) {
        absl::StatusOr<absl::Status> result;
        result.AssignStatus(absl::InvalidArgumentError(
            "Invalid Status payload size or OK payload"));
        return result;
      }
      status.SetPayload(item.key(), absl::Cord(decoded));
      if (item.key() == kStatusDetailsPayloadUrl &&
          StatusDetails(status) != details) {
        absl::StatusOr<absl::Status> result;
        result.AssignStatus(
            absl::InvalidArgumentError("Conflicting Status details payload"));
        return result;
      }
    }
  }
  return absl::StatusOr<absl::Status>(std::in_place, std::move(status));
}

}  // namespace a11
