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

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/data/json.h"
#include "a11/data/msgpack.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "a11/flow/service.h"
#include "a11/json_codec.h"
#include "a11/net/byte_chunking.h"
#include "a11/status.h"
#include "bin_codec.h"
#include "bridge_core.h"
#include "runtime.h"

namespace {
template <typename T>
Result* EncodeData(const nlohmann::json& value,
                   absl::StatusOr<T> (*decode)(const nlohmann::json&)) {
  auto parsed = decode(value);
  if (!parsed.ok()) return Failure(parsed.status());
  auto bytes = parsed->ToMsgpack();
  return bytes.ok() ? new Result{0, std::move(*bytes)}
                    : Failure(bytes.status());
}

template <typename T>
Result* DecodeData(std::string_view bytes,
                   absl::StatusOr<nlohmann::json> (*encode)(const T&)) {
  auto parsed = T::FromMsgpack(bytes);
  if (!parsed.ok()) return Failure(parsed.status());
  auto value = encode(*parsed);
  if (!value.ok()) return Failure(value.status());
  auto json = a11::DumpJson(*value, "A11 data JSON");
  return json.ok() ? new Result{0, std::move(*json)}
                   : Failure(json.status());
}
}  // namespace

extern "C" {
Result* a11_wasm_name_validate(const char* data, size_t size) {
  const absl::Status status = a11::data::ValidateName(View(data, size));
  return status.ok() ? new Result{0, {}} : Failure(status);
}

Result* a11_wasm_data_encode(const char* kind_data, size_t kind_size,
                             const std::uint8_t* data, size_t size) {
  const std::string_view kind = View(kind_data, kind_size);
  auto value = a11::ParseJson(View(data, size), "A11 data JSON");
  if (!value.ok()) return Failure(value.status());
  if (kind == "chunk_metadata") {
    return EncodeData(*value, a11::data::ChunkMetadataFromJsonValue);
  }
  if (kind == "chunk") return EncodeData(*value, a11::data::ChunkFromJsonValue);
  if (kind == "node_ref") {
    return EncodeData(*value, a11::data::NodeRefFromJsonValue);
  }
  if (kind == "node_fragment") {
    return EncodeData(*value, a11::data::NodeFragmentFromJsonValue);
  }
  if (kind == "port") return EncodeData(*value, a11::data::PortFromJsonValue);
  if (kind == "action_message") {
    return EncodeData(*value, a11::data::ActionMessageFromJsonValue);
  }
  if (kind == "wire_message") {
    return EncodeData(*value, a11::data::WireMessageFromJsonValue);
  }
  return Failure(absl::InvalidArgumentError("Unknown A11 data kind"));
}

Result* a11_wasm_data_decode(const char* kind_data, size_t kind_size,
                             const std::uint8_t* data, size_t size) {
  const std::string_view kind = View(kind_data, kind_size);
  const std::string_view bytes = View(data, size);
  if (kind == "chunk_metadata") {
    return DecodeData<a11::data::ChunkMetadata>(
        bytes, a11::data::ChunkMetadataToJsonValue);
  }
  if (kind == "chunk") {
    return DecodeData<a11::data::Chunk>(bytes, a11::data::ChunkToJsonValue);
  }
  if (kind == "node_ref") {
    return DecodeData<a11::data::NodeRef>(bytes, a11::data::NodeRefToJsonValue);
  }
  if (kind == "node_fragment") {
    return DecodeData<a11::data::NodeFragment>(
        bytes, a11::data::NodeFragmentToJsonValue);
  }
  if (kind == "port") {
    return DecodeData<a11::data::Port>(bytes, a11::data::PortToJsonValue);
  }
  if (kind == "action_message") {
    return DecodeData<a11::data::ActionMessage>(
        bytes, a11::data::ActionMessageToJsonValue);
  }
  if (kind == "wire_message") {
    return DecodeData<a11::data::WireMessage>(
        bytes, a11::data::WireMessageToJsonValue);
  }
  return Failure(absl::InvalidArgumentError("Unknown A11 data kind"));
}

Result* a11_wasm_json_to_chunk(const std::uint8_t* data, size_t size,
                               const char* mimetype_data,
                               size_t mimetype_size) {
  auto value = a11::ParseJson(View(data, size), "JSON value");
  if (!value.ok()) return Failure(value.status());
  auto chunk = a11::data::GlobalSerializationRegistry().ToChunk(
      *value, View(mimetype_data, mimetype_size));
  if (!chunk.ok()) return Failure(chunk.status());
  auto bytes = chunk->ToMsgpack();
  return bytes.ok() ? new Result{0, std::move(*bytes)}
                    : Failure(bytes.status());
}

Result* a11_wasm_json_from_chunk(const std::uint8_t* data, size_t size,
                                 const char* patterns_data,
                                 size_t patterns_size) {
  auto chunk = a11::data::Chunk::FromMsgpack(View(data, size));
  if (!chunk.ok()) return Failure(chunk.status());
  std::vector<std::string> patterns;
  if (patterns_size != 0) {
    auto parsed = a11::ParseJson(View(patterns_data, patterns_size),
                                 "mimetype selectors");
    if (!parsed.ok()) return Failure(parsed.status());
    if (!parsed->is_array()) {
      return Failure(absl::InvalidArgumentError(
          "Mimetype selectors must be an array"));
    }
    for (const auto& pattern : *parsed) {
      if (!pattern.is_string()) {
        return Failure(absl::InvalidArgumentError(
            "Mimetype selector must be a string"));
      }
      patterns.push_back(pattern.get<std::string>());
    }
  }
  auto value = a11::data::GlobalSerializationRegistry()
                   .FromChunk<nlohmann::json>(*chunk, patterns);
  if (!value.ok()) return Failure(value.status());
  auto encoded = a11::DumpJson(*value, "JSON value");
  return encoded.ok() ? new Result{0, std::move(*encoded)}
                      : Failure(encoded.status());
}

Result* a11_wasm_bytes_to_chunk(const std::uint8_t* data, size_t size,
                                const char* mimetype_data,
                                size_t mimetype_size) {
  auto chunk = a11::data::GlobalSerializationRegistry().ToChunk(
      std::string(View(data, size)), View(mimetype_data, mimetype_size));
  if (!chunk.ok()) return Failure(chunk.status());
  auto encoded = chunk->ToMsgpack();
  return encoded.ok() ? new Result{0, std::move(*encoded)}
                      : Failure(encoded.status());
}

Result* a11_wasm_bytes_from_chunk(const std::uint8_t* data, size_t size) {
  auto chunk = a11::data::Chunk::FromMsgpack(View(data, size));
  if (!chunk.ok()) return Failure(chunk.status());
  auto value = a11::data::GlobalSerializationRegistry()
                   .FromChunk<std::string>(*chunk);
  return value.ok() ? new Result{0, std::move(*value)}
                    : Failure(value.status());
}

Result* a11_wasm_status_pack(const std::uint8_t* data, size_t size) {
  auto value = a11::ParseJson(View(data, size), "Status JSON");
  if (!value.ok()) return Failure(value.status());
  auto status = a11::StatusFromJson(*value);
  if (!status.ok()) return Failure(status.status());
  auto bytes = a11::data::PackStatus(*status);
  return bytes.ok() ? new Result{0, std::move(*bytes)}
                    : Failure(bytes.status());
}

Result* a11_wasm_status_unpack(const std::uint8_t* data, size_t size) {
  auto status = a11::data::UnpackStatus(View(data, size));
  if (!status.ok()) return Failure(status.status());
  auto encoded = a11::DumpJson(a11::StatusToJsonOrEmptyDetails(*status),
                               "Status JSON");
  return encoded.ok() ? new Result{0, std::move(*encoded)}
                      : Failure(encoded.status());
}

Result* a11_wasm_status_chunk(const std::uint8_t* data, size_t size,
                              int closing) {
  auto value = a11::ParseJson(View(data, size), "Status JSON");
  if (!value.ok()) return Failure(value.status());
  auto status = a11::StatusFromJson(*value);
  if (!status.ok()) return Failure(status.status());
  auto chunk = a11::data::MakeStatusChunk(*status, closing != 0);
  if (!chunk.ok()) return Failure(chunk.status());
  auto encoded = chunk->ToMsgpack();
  return encoded.ok() ? new Result{0, std::move(*encoded)}
                      : Failure(encoded.status());
}

Result* a11_wasm_status_from_chunk(const std::uint8_t* data, size_t size) {
  auto chunk = a11::data::Chunk::FromMsgpack(View(data, size));
  if (!chunk.ok()) return Failure(chunk.status());
  auto status = a11::data::StatusFromStatusChunk(*chunk);
  if (!status.ok()) return Failure(status.status());
  auto json = a11::DumpJson(a11::StatusToJsonOrEmptyDetails(*status),
                            "Status JSON");
  return json.ok() ? new Result{0, std::move(*json)}
                   : Failure(json.status());
}

Result* a11_wasm_wire_encode(const std::uint8_t* data, size_t size) {
  auto message = a11::data::WireMessageFromJson(View(data, size));
  if (!message.ok()) {
    return Failure(message.status());
  }
  auto bytes = message->ToMsgpack();
  if (!bytes.ok()) {
    return Failure(bytes.status());
  }
  return new Result{0, std::move(*bytes)};
}

Result* a11_wasm_wire_decode(const std::uint8_t* data, size_t size) {
  auto message = a11::data::WireMessage::FromMsgpack(View(data, size));
  if (!message.ok()) {
    return Failure(message.status());
  }
  auto encoded = a11::data::WireMessageToJson(*message);
  if (!encoded.ok()) {
    return Failure(encoded.status());
  }
  return new Result{0, std::move(*encoded)};
}

Result* a11_wasm_fragment_decode(const std::uint8_t* data, size_t size) {
  auto fragment = a11::data::NodeFragment::FromMsgpack(View(data, size));
  if (!fragment.ok()) {
    return Failure(fragment.status());
  }
  auto json = a11::data::NodeFragmentToJsonValue(*fragment);
  if (!json.ok()) {
    return Failure(json.status());
  }
  auto encoded = a11::DumpJson(*json, "fragment");
  if (!encoded.ok()) {
    return Failure(encoded.status());
  }
  return new Result{0, std::move(*encoded)};
}

std::int32_t a11_wasm_data_encode_bin(std::uint32_t kind_id,
                                      const std::uint8_t* data, size_t size) {
  a11::wasm::bin::Reader reader(data, size);
  switch (kind_id) {
    case 0: {
      auto parsed = a11::wasm::bin::ReadChunkMetadata(&reader);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      auto bytes = parsed->ToMsgpack();
      return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                        : ReturnFastError(bytes.status());
    }
    case 1: {
      auto parsed = a11::wasm::bin::ReadChunk(&reader);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      auto bytes = parsed->ToMsgpack();
      return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                        : ReturnFastError(bytes.status());
    }
    case 2: {
      auto parsed = a11::wasm::bin::ReadNodeRef(&reader);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      auto bytes = parsed->ToMsgpack();
      return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                        : ReturnFastError(bytes.status());
    }
    case 3: {
      auto parsed = a11::wasm::bin::ReadNodeFragment(&reader);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      auto bytes = parsed->ToMsgpack();
      return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                        : ReturnFastError(bytes.status());
    }
    case 4: {
      auto parsed = a11::wasm::bin::ReadPort(&reader);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      auto bytes = parsed->ToMsgpack();
      return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                        : ReturnFastError(bytes.status());
    }
    case 5: {
      auto parsed = a11::wasm::bin::ReadActionMessage(&reader);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      auto bytes = parsed->ToMsgpack();
      return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                        : ReturnFastError(bytes.status());
    }
    case 6: {
      auto parsed = a11::wasm::bin::ReadWireMessage(&reader);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      auto bytes = parsed->ToMsgpack();
      return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                        : ReturnFastError(bytes.status());
    }
    default:
      return ReturnFastError(
          absl::InvalidArgumentError("Unknown A11 data kind"));
  }
}

std::int32_t a11_wasm_data_decode_bin(std::uint32_t kind_id,
                                      const std::uint8_t* data, size_t size) {
  const std::string_view bytes = View(data, size);
  auto& out = FastOutBuffer();
  out.clear();
  a11::wasm::bin::Writer writer(&out);
  switch (kind_id) {
    case 0: {
      auto parsed = a11::data::ChunkMetadata::FromMsgpack(bytes);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      a11::wasm::bin::WriteChunkMetadata(&writer, *parsed);
      return ReturnFastOk();
    }
    case 1: {
      auto parsed = a11::data::Chunk::FromMsgpack(bytes);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      out.reserve(parsed->data.size() + 64);
      a11::wasm::bin::WriteChunk(&writer, *parsed);
      return ReturnFastOk();
    }
    case 2: {
      auto parsed = a11::data::NodeRef::FromMsgpack(bytes);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      a11::wasm::bin::WriteNodeRef(&writer, *parsed);
      return ReturnFastOk();
    }
    case 3: {
      auto parsed = a11::data::NodeFragment::FromMsgpack(bytes);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      a11::wasm::bin::WriteNodeFragment(&writer, *parsed);
      return ReturnFastOk();
    }
    case 4: {
      auto parsed = a11::data::Port::FromMsgpack(bytes);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      a11::wasm::bin::WritePort(&writer, *parsed);
      return ReturnFastOk();
    }
    case 5: {
      auto parsed = a11::data::ActionMessage::FromMsgpack(bytes);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      a11::wasm::bin::WriteActionMessage(&writer, *parsed);
      return ReturnFastOk();
    }
    case 6: {
      auto parsed = a11::data::WireMessage::FromMsgpack(bytes);
      if (!parsed.ok()) return ReturnFastError(parsed.status());
      out.reserve(size + 128);
      a11::wasm::bin::WriteWireMessage(&writer, *parsed);
      return ReturnFastOk();
    }
    default:
      return ReturnFastError(
          absl::InvalidArgumentError("Unknown A11 data kind"));
  }
}

std::int32_t a11_wasm_status_pack_fast(std::int32_t code, const char* msg_data,
                                       size_t msg_size,
                                       const char* details_data,
                                       size_t details_size,
                                       int trusted_structured) {
  if (code < static_cast<std::int32_t>(absl::StatusCode::kOk) ||
      code > static_cast<std::int32_t>(absl::StatusCode::kUnauthenticated)) {
    return ReturnFastError(absl::InvalidArgumentError("Invalid status code"));
  }
  const auto status_code = static_cast<absl::StatusCode>(code);
  const std::string_view message = View(msg_data, msg_size);
  absl::Status status;
  if (details_size == 0) {
    status = absl::Status(status_code, message);
  } else if (trusted_structured != 0 &&
             status_code != absl::StatusCode::kOk) {
    status = absl::Status(status_code, message);
    status.SetPayload(a11::kStatusDetailsPayloadUrl,
                      absl::Cord(View(details_data, details_size)));
  } else {
    auto details = a11::ParseJson(View(details_data, details_size),
                                  "Status details JSON");
    if (!details.ok()) return ReturnFastError(details.status());
    nlohmann::json obj = {{"code", code},
                          {"message", std::string(message)},
                          {"details", std::move(*details)}};
    auto parsed = a11::StatusFromJson(obj);
    if (!parsed.ok()) return ReturnFastError(parsed.status());
    status = std::move(*parsed);
  }
  auto bytes = a11::data::PackStatus(status);
  return bytes.ok() ? ReturnFastBytes(std::move(*bytes))
                    : ReturnFastError(bytes.status());
}

std::int32_t a11_wasm_status_unpack_fast(const std::uint8_t* data,
                                         size_t size) {
  auto status = a11::data::UnpackStatus(View(data, size));
  if (!status.ok()) return ReturnFastError(status.status());
  size_t payload_count = 0;
  bool only_structured = false;
  std::string_view single_payload;
  std::string single_storage;
  status->ForEachPayload(
      [&](std::string_view url, const absl::Cord& payload) {
        ++payload_count;
        if (payload_count == 1 && url == a11::kStatusDetailsPayloadUrl) {
          if (auto flat = payload.TryFlat(); flat.has_value()) {
            single_payload = *flat;
          } else {
            single_storage = std::string(payload);
            single_payload = single_storage;
          }
          only_structured = !single_payload.empty() && single_payload[0] == '[';
        } else {
          only_structured = false;
        }
      });
  std::string details_json;
  std::string_view details_view;
  if (only_structured) {
    details_view = single_payload;
  } else if (payload_count > 0) {
    const auto full = a11::StatusToJsonOrEmptyDetails(*status);
    const auto found = full.find("details");
    if (found != full.end() && found->is_array() && !found->empty()) {
      auto dumped = a11::DumpJson(*found, "Status details JSON");
      if (!dumped.ok()) return ReturnFastError(dumped.status());
      details_json = std::move(*dumped);
      details_view = details_json;
    }
  }
  auto& out = FastOutBuffer();
  out.clear();
  out.reserve(12 + status->message().size() + details_view.size());
  a11::wasm::bin::Writer writer(&out);
  writer.WriteI32(static_cast<std::int32_t>(status->code()));
  writer.WriteBytes(status->message());
  writer.WriteBytes(details_view);
  return ReturnFastOk();
}

}  // extern "C"
