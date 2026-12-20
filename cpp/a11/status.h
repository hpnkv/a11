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

//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

/**
 * @file
 * @brief A11's error type and its protocol/JSON bridges.
 *
 * A11 uses Abseil's @c absl::Status (and the canonical @c absl::StatusCode
 * enumeration) as its error carrier rather than defining a bespoke type. This
 * header adds the pieces A11 layers on top: mappings between status codes and
 * the HTTP and WebSocket close codes that form part of the public wire
 * contract, and helpers that carry A11's optional structured "details"
 * payload through JSON (and, via JSON, MessagePack) round-trips.
 */

#ifndef A11_STATUS_H_
#define A11_STATUS_H_

#include <cstdint>
#include <string>
#include <string_view>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <nlohmann/json_fwd.hpp>

namespace a11 {

/** A Status carried as an application value, independently of node control. */
struct StatusValue {
  absl::Status status;
};

/**
 * @brief Maps an HTTP status code to a canonical status code.
 * @param http_code HTTP status code.
 * @return The corresponding @c absl::StatusCode; unknown codes map to
 *         @c kUnknown rather than an invented status.
 */
absl::StatusCode StatusCodeFromHttp(int http_code);
/**
 * @brief Maps a canonical status code to its HTTP status code.
 * @param code Canonical status code.
 * @return The corresponding HTTP status code.
 */
int StatusCodeToHttp(absl::StatusCode code);
/**
 * @brief Maps a WebSocket close code to a canonical status code.
 * @param close_code WebSocket close code.
 * @return The corresponding @c absl::StatusCode; unknown codes map to
 *         @c kUnknown.
 */
absl::StatusCode StatusCodeFromWebSocket(std::uint16_t close_code);
/**
 * @brief Maps a canonical status code to its WebSocket close code.
 * @param code Canonical status code.
 * @return The corresponding WebSocket close code.
 */
std::uint16_t StatusCodeToWebSocket(absl::StatusCode code);

/**
 * @brief Builds a status carrying an A11 structured-details payload.
 *
 * The @p details JSON is attached to the returned @c absl::Status so it
 * survives the JSON and MessagePack bridges used across the wire.
 *
 * @param code Canonical status code (use @c kOk for success).
 * @param message Human-readable message.
 * @param details Structured detail objects. Opaque attachments use
 *     {type: "a11.status.payload", type_url: URL, value: BASE64}.
 * @return A status combining @p code, @p message and @p details.
 */
absl::Status MakeStatus(absl::StatusCode code, std::string_view message,
                        const nlohmann::json& details);
/**
 * @brief Extracts the structured-details payload from a status.
 * @param status Status to inspect.
 * @return Structured details and opaque attachment entries. If attachments
 *     exceed the StatusToJson budgets, only the structured details are returned.
 */
nlohmann::json StatusDetails(const absl::Status& status);

/**
 * @brief Serializes code, message and details, including opaque attachments.
 *
 * Opaque attachments are detail objects of type a11.status.payload with
 * type_url and canonical base64 value fields. A11 structured details are
 * emitted directly, without a duplicate opaque entry. Attachments are bounded
 * to 64 entries, 1024 UTF-8 bytes per type URL,
 * 1 MiB base64 per entry and 1 MiB decoded bytes in total. Exceeding a
 * budget returns ResourceExhausted; an invalid type URL returns InvalidArgument.
 * @param status Status to serialize.
 * @return The JSON representation, or an error status on failure.
 */
absl::StatusOr<nlohmann::json> StatusToJson(const absl::Status& status);
/**
 * @brief Serializes a status to JSON, never failing.
 *
 * For diagnostics that embed a status in a larger document and have nothing
 * useful to do with an encoding failure. Falls back to the same fields with
 * empty details when encoding exceeds an attachment budget.
 * @param status Status to serialize.
 * @return The JSON representation.
 */
nlohmann::json StatusToJsonOrEmptyDetails(const absl::Status& status);
/**
 * @brief Reconstructs a status from its JSON representation.
 * @param value JSON produced by StatusToJson.
 * @return The reconstructed status, or an error status when @p value is
 *         not a valid Status document.
 */
absl::StatusOr<absl::Status> StatusFromJson(const nlohmann::json& value);

/** @brief Detail type carrying one opaque native Status attachment. */
inline constexpr std::string_view kStatusPayloadDetailType =
    "a11.status.payload";

/** @brief Type URL identifying A11's status-details payload. */
constexpr std::string_view kStatusDetailsPayloadUrl =
    "type.a11.dev/status-details+json";

}  // namespace a11

#endif  // A11_STATUS_H_
