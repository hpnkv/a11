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

#include "a11/data/types.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <nlohmann/json.hpp>

#include "a11/data/json.h"
#include "a11/data/msgpack.h"
#include "a11/factory.h"

namespace a11::data {
namespace {

constexpr std::uint64_t kUint32Range =
    static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1;
constexpr size_t kDebugPreviewMaxHeaders = 32;
constexpr size_t kDebugPreviewMaxActions = 16;
constexpr size_t kDebugPreviewMaxFragments = 16;
constexpr size_t kDebugPreviewMaxNameChars = 96;
constexpr size_t kDebugPreviewMaxContentChars = 160;
// Hex escapes consume four display characters per byte. Keeping this preview
// to 24 bytes leaves room for the explicit byte-omission count within the
// 160-character fragment preview.
constexpr size_t kDebugPreviewMaxContentBytes = 24;
constexpr size_t kDebugStringMaxChars = 24 * 1024;

constexpr bool IsAsciiAlpha(char value) {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

constexpr bool IsNameBoundary(char value) {
  return IsAsciiAlpha(value) || (value >= '0' && value <= '9') || value == '_';
}

constexpr bool IsNameMiddle(char value) {
  return IsNameBoundary(value) || value == '-' || value == '#';
}

size_t SaturatingAdd(size_t left, size_t right) {
  return right > std::numeric_limits<size_t>::max() - left
             ? std::numeric_limits<size_t>::max()
             : left + right;
}

size_t EncodedByteMapSize(const ByteMap& values) {
  size_t total = MsgpackWriter::MapHeaderSize(values.size());
  for (const auto& [key, value] : values) {
    total = SaturatingAdd(total, MsgpackWriter::StringSize(key.size()));
    total = SaturatingAdd(total, MsgpackWriter::BinarySize(value.size()));
  }
  return total;
}

size_t EncodedStorageCredentialsSize(const StorageCredentials& credentials) {
  // Matches StorageIdentityToJsonValue(): {"scheme": ..., "fields": {...}}.
  size_t total = MsgpackWriter::MapHeaderSize(2);
  total = SaturatingAdd(total, MsgpackWriter::StringSize(6));  // "scheme"
  total = SaturatingAdd(total,
                        MsgpackWriter::StringSize(credentials.scheme.size()));
  total = SaturatingAdd(total, MsgpackWriter::StringSize(6));  // "fields"
  total = SaturatingAdd(
      total, MsgpackWriter::MapHeaderSize(credentials.fields.size()));
  for (const auto& [name, value] : credentials.fields) {
    total = SaturatingAdd(total, MsgpackWriter::StringSize(name.size()));
    total = SaturatingAdd(total, MsgpackWriter::StringSize(value.size()));
  }
  return total;
}

size_t EncodedStorageServiceSize(const StorageService& service) {
  // Matches StorageIdentityToJsonValue(): {"role": ..., "endpoint": ...,
  // optional "credentials": ...}.
  const size_t key_count = 2 + (service.credentials.has_value() ? 1 : 0);
  size_t total = MsgpackWriter::MapHeaderSize(key_count);
  total = SaturatingAdd(total, MsgpackWriter::StringSize(4));  // "role"
  total = SaturatingAdd(total, MsgpackWriter::StringSize(service.role.size()));
  total = SaturatingAdd(total, MsgpackWriter::StringSize(8));  // "endpoint"
  total =
      SaturatingAdd(total, MsgpackWriter::StringSize(service.endpoint.size()));
  if (service.credentials.has_value()) {
    total =
        SaturatingAdd(total, MsgpackWriter::StringSize(11));  // "credentials"
    total = SaturatingAdd(total,
                          EncodedStorageCredentialsSize(*service.credentials));
  }
  return total;
}

size_t EncodedStorageIdentitySize(const StorageIdentity& identity) {
  // Matches StorageIdentityToJsonValue(): {"id": ..., optional "credentials":
  // ..., optional "services": [...]}.
  const size_t key_count = 1 + (identity.credentials.has_value() ? 1 : 0) +
                           (identity.services.empty() ? 0 : 1);
  size_t total = MsgpackWriter::MapHeaderSize(key_count);
  total = SaturatingAdd(total, MsgpackWriter::StringSize(2));  // "id"
  total = SaturatingAdd(total, MsgpackWriter::StringSize(identity.id.size()));
  if (identity.credentials.has_value()) {
    total =
        SaturatingAdd(total, MsgpackWriter::StringSize(11));  // "credentials"
    total = SaturatingAdd(total,
                          EncodedStorageCredentialsSize(*identity.credentials));
  }
  if (!identity.services.empty()) {
    total = SaturatingAdd(total, MsgpackWriter::StringSize(8));  // "services"
    total = SaturatingAdd(
        total, MsgpackWriter::ArrayHeaderSize(identity.services.size()));
    for (const StorageService& service : identity.services) {
      total = SaturatingAdd(total, EncodedStorageServiceSize(service));
    }
  }
  return total;
}

absl::Status PackByteMap(MsgpackWriter* absl_nonnull writer,
                         const ByteMap& values) {
  // Sorted, because nlohmann's object type is ordered and a ByteMap is a hash
  // map: sorting is what keeps these bytes identical to the JSON path's, and
  // also the only thing that makes the encoding deterministic at all.
  absl::InlinedVector<const ByteMap::value_type*, 8> entries;
  entries.reserve(values.size());
  for (const auto& entry : values) {
    entries.push_back(&entry);
  }
  std::sort(
      entries.begin(), entries.end(),
      [](const ByteMap::value_type* left, const ByteMap::value_type* right) {
        return left->first < right->first;
      });
  ABSL_RETURN_IF_ERROR(writer->PackMapHeader(entries.size()));
  for (const ByteMap::value_type* entry : entries) {
    ABSL_RETURN_IF_ERROR(writer->PackString(entry->first));
    ABSL_RETURN_IF_ERROR(writer->PackBinary(entry->second));
  }
  return absl::OkStatus();
}

absl::StatusOr<ByteMap> DecodeByteMap(MsgpackReader* absl_nonnull reader,
                                      std::string_view field) {
  absl::StatusOr<size_t> count = reader->ReadMapLength();
  if (!count.ok()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to read ", field, ": ", count.status().message()));
  }
  ByteMap result;
  result.reserve(*count);
  for (size_t index = 0; index < *count; ++index) {
    absl::StatusOr<std::string_view> key = reader->ReadStringView();
    if (!key.ok()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Failed to read ", field, " key: ", key.status().message()));
    }
    absl::Status name_status = ValidateName(*key);
    if (!name_status.ok()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid key in ", field, ": ", name_status.message()));
    }
    absl::StatusOr<std::string_view> value = reader->ReadBinaryView();
    if (!value.ok()) {
      return absl::InvalidArgumentError(
          absl::StrCat(field, " must be MessagePack binary data"));
    }
    result.insert_or_assign(std::string(*key), std::string(*value));
  }
  return result;
}

absl::StatusOr<std::string_view> ReadStringField(
    MsgpackReader* absl_nonnull reader, std::string_view field) {
  absl::StatusOr<std::string_view> value = reader->ReadStringView();
  if (!value.ok()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to read ", field, ": ", value.status().message()));
  }
  return value;
}

absl::StatusOr<std::uint64_t> ReadUintField(MsgpackReader* absl_nonnull reader,
                                            std::string_view field) {
  absl::StatusOr<std::uint64_t> value = reader->ReadUint();
  if (!value.ok()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to read ", field, ": ", value.status().message()));
  }
  return value;
}

absl::StatusOr<nlohmann::json> ReadField(MsgpackReader* absl_nonnull reader,
                                         std::string_view field) {
  absl::StatusOr<nlohmann::json> value = reader->Read();
  if (!value.ok()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to read ", field, ": ", value.status().message()));
  }
  return value;
}

std::string BoundedText(std::string_view value, size_t limit) {
  if (value.size() <= limit) {
    return std::string(value);
  }
  size_t prefix_size = limit;
  std::string suffix;
  for (int index = 0; index < 3; ++index) {
    const size_t omitted = value.size() - prefix_size;
    suffix = absl::StrCat("... <", omitted, " chars omitted>");
    prefix_size = limit > suffix.size() ? limit - suffix.size() : 0;
  }
  return absl::StrCat(value.substr(0, prefix_size), suffix);
}

std::string DebugChunk(const Chunk& chunk) {
  if (!chunk.ref.empty()) {
    return absl::StrCat(
        "ref='", BoundedText(chunk.ref, kDebugPreviewMaxContentChars), "'");
  }
  if (chunk.data.empty()) {
    return "<empty chunk>";
  }
  const size_t shown =
      std::min(chunk.data.size(), kDebugPreviewMaxContentBytes);
  std::string preview;
  preview.reserve(shown * 4);
  constexpr char kHex[] = "0123456789abcdef";
  for (size_t index = 0; index < shown; ++index) {
    const auto byte = static_cast<unsigned char>(chunk.data[index]);
    preview.push_back('\\');
    preview.push_back('x');
    preview.push_back(kHex[byte >> 4U]);
    preview.push_back(kHex[byte & 0x0fU]);
  }
  if (shown < chunk.data.size()) {
    absl::StrAppend(&preview, " ... <", chunk.data.size() - shown,
                    " bytes omitted>");
  }
  return absl::StrCat("data=<", chunk.data.size(), " bytes> ", preview);
}

}  // namespace

absl::Status ValidateName(std::string_view name) {
  if (name.empty() || name.size() > 255) {
    return absl::InvalidArgumentError(
        "name must contain between 1 and 255 characters");
  }
  if (!IsNameBoundary(name.front()) || !IsNameBoundary(name.back())) {
    return absl::InvalidArgumentError(
        "name must start and end with an ASCII letter, digit, or underscore");
  }
  // One table lookup per character rather than the four comparisons and two
  // calls that the predicate form compiles to.
  static constexpr std::array<bool, 256> kAllowed = [] {
    std::array<bool, 256> allowed{};
    for (int value = 0; value < 256; ++value) {
      const char character = static_cast<char>(value);
      allowed[static_cast<size_t>(value)] = IsNameMiddle(character);
    }
    return allowed;
  }();
  for (const char character : name) {
    if (!kAllowed[static_cast<unsigned char>(character)]) {
      return absl::InvalidArgumentError(
          "name contains a character outside [a-zA-Z0-9-_#]");
    }
  }
  return absl::OkStatus();
}

size_t ChunkMetadata::ApproxBytes() const {
  size_t result = mimetype.size() + 8 + 1;
  for (const auto& [key, value] : attributes) {
    result += key.size() + value.size();
  }
  return result;
}

size_t ChunkMetadata::EncodedMsgpackSize() const {
  size_t total = MsgpackWriter::StringSize(mimetype.size());
  total = SaturatingAdd(
      total, timestamp.has_value()
                 ? MsgpackWriter::IntSize(absl::ToUnixMicros(*timestamp))
                 : MsgpackWriter::NilSize());
  return SaturatingAdd(total, EncodedByteMapSize(attributes));
}

std::string ChunkMetadata::DebugString() const {
  return absl::StrCat("ChunkMetadata(mimetype='",
                      BoundedText(mimetype, kDebugPreviewMaxNameChars),
                      "', timestamp=", timestamp.has_value() ? "set" : "none",
                      ", attributes=", attributes.size(), ")");
}

absl::Status ChunkMetadata::Validate() const {
  for (const auto& [key, unused] : attributes) {
    (void)unused;
    ABSL_RETURN_IF_ERROR(ValidateName(key));
  }
  return absl::OkStatus();
}

absl::StatusOr<std::string> ChunkMetadata::GetAttribute(
    std::string_view key) const {
  const auto found = attributes.find(key);
  if (found == attributes.end()) {
    return absl::NotFoundError(absl::StrCat("Attribute not found: ", key));
  }
  return found->second;
}

absl::Status ChunkMetadata::SetAttribute(std::string key, std::string value) {
  ABSL_RETURN_IF_ERROR(ValidateName(key));
  attributes.insert_or_assign(std::move(key), std::move(value));
  return absl::OkStatus();
}

absl::StatusOr<Bytes> ChunkMetadata::ToMsgpack() const {
  // Validated once, here, for the whole tree: Validate() recurses, so leaving
  // it in ToMsgpackInto() as well re-checked every nested id once per ancestor
  // level. ValidateName was 2.19% of profile, most of it that repetition.
  ABSL_RETURN_IF_ERROR(Validate());
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  if (!writer->Reserve(EncodedMsgpackSize())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  ABSL_RETURN_IF_ERROR(ToMsgpackInto(&*writer));
  return writer->TakeBytes();
}

absl::Status ChunkMetadata::ToMsgpackInto(
    MsgpackWriter* absl_nonnull writer) const {
  ABSL_RETURN_IF_ERROR(writer->PackString(mimetype));
  if (timestamp.has_value()) {
    writer->PackInt(absl::ToUnixMicros(*timestamp));
  } else {
    writer->PackNil();
  }
  return PackByteMap(writer, attributes);
}

absl::StatusOr<ChunkMetadata> ChunkMetadata::FromMsgpack(
    std::string_view bytes) {
  MsgpackReader reader(bytes);
  ABSL_ASSIGN_OR_RETURN(std::string_view mimetype_view,
                        ReadStringField(&reader, "ChunkMetadata.mimetype"));
  std::optional<absl::Time> timestamp;
  if (!reader.TryReadNil()) {
    absl::StatusOr<std::int64_t> micros = reader.ReadInt();
    if (!micros.ok()) {
      return absl::InvalidArgumentError(
          "ChunkMetadata.timestamp must be integer microseconds or null");
    }
    timestamp = absl::FromUnixMicros(*micros);
  }
  ABSL_ASSIGN_OR_RETURN(ByteMap attributes,
                        DecodeByteMap(&reader, "ChunkMetadata.attributes"));
  ABSL_RETURN_IF_ERROR(reader.EnsureFullyConsumed());
  return ChunkMetadata{.mimetype = std::string(mimetype_view),
                       .timestamp = timestamp,
                       .attributes = std::move(attributes)};
}

size_t Chunk::ApproxBytes() const {
  const size_t base =
      ref.size() + data.size() + (metadata ? metadata->ApproxBytes() : 1) + 5;
  const size_t owned = object != nullptr ? object->ApproxBytes() : 0;
  return owned > std::numeric_limits<size_t>::max() - base
             ? std::numeric_limits<size_t>::max()
             : base + owned;
}

size_t Chunk::EncodedMsgpackSize() const {
  size_t total = metadata.has_value()
                     ? MsgpackWriter::BinarySize(metadata->EncodedMsgpackSize())
                     : MsgpackWriter::NilSize();
  total = SaturatingAdd(total, MsgpackWriter::StringSize(ref.size()));
  return SaturatingAdd(total, MsgpackWriter::BinarySize(data.size()));
}

std::string Chunk::DebugString() const {
  return absl::StrCat("Chunk(", DebugChunk(*this), ")");
}

std::string Chunk::GetMimetype() const {
  return metadata.has_value() ? metadata->mimetype : std::string();
}

bool Chunk::IsEmpty() const {
  // The object counts. A chunk carrying a value has no bytes yet, and reading
  // that as empty would read it as a null stream terminator -- ending a stream
  // on its first value.
  return ref.empty() && data.empty() && object == nullptr;
}

bool Chunk::IsNull() const {
  return IsEmpty() && metadata.has_value() &&
         metadata->mimetype == "application/octet-stream";
}

absl::Status Chunk::Validate() const {
  if (!ref.empty() && !data.empty()) {
    return absl::InvalidArgumentError("Only one of ref or data may be set");
  }
  if (object != nullptr && !ref.empty()) {
    return absl::InvalidArgumentError(
        "A chunk carrying an object cannot also reference another node");
  }
  return metadata ? metadata->Validate() : absl::OkStatus();
}

absl::Status Chunk::Materialize() {
  if (object == nullptr) {
    return absl::OkStatus();
  }
  if (!data.empty()) {
    // Bytes already won; drop the value so there is one answer rather than two
    // that could drift apart.
    object.reset();
    return absl::OkStatus();
  }
  ABSL_ASSIGN_OR_RETURN(data, object->Encode());
  if (!metadata.has_value()) {
    metadata = ChunkMetadata{.mimetype = std::string(object->mimetype())};
  } else if (metadata->mimetype.empty()) {
    metadata->mimetype = std::string(object->mimetype());
  }
  object.reset();
  return absl::OkStatus();
}

absl::StatusOr<Bytes> Chunk::ToMsgpack() const {
  // Validated once, here, for the whole tree: Validate() recurses, so leaving
  // it in ToMsgpackInto() as well re-checked every nested id once per ancestor
  // level. ValidateName was 2.19% of profile, most of it that repetition.
  ABSL_RETURN_IF_ERROR(Validate());
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  if (!writer->Reserve(EncodedMsgpackSize())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  ABSL_RETURN_IF_ERROR(ToMsgpackInto(&*writer));
  return writer->TakeBytes();
}

absl::Status Chunk::ToMsgpackInto(MsgpackWriter* absl_nonnull writer) const {
  if (metadata.has_value()) {
    ABSL_RETURN_IF_ERROR(writer->PackRecordWithSize(
        metadata->EncodedMsgpackSize(), [this](MsgpackWriter* child) {
          return metadata->ToMsgpackInto(child);
        }));
  } else {
    writer->PackNil();
  }
  ABSL_RETURN_IF_ERROR(writer->PackString(ref));
  // The payload itself, copied once into the buffer instead of once into a
  // vector, once into a string and once again on append.
  return writer->PackBinary(data);
}

absl::StatusOr<Chunk> Chunk::FromMsgpack(std::string_view bytes) {
  MsgpackReader reader(bytes);
  BoxedOptional<ChunkMetadata> metadata;
  if (!reader.TryReadNil()) {
    ABSL_ASSIGN_OR_RETURN(std::string_view encoded, reader.ReadBinaryView());
    ABSL_ASSIGN_OR_RETURN(ChunkMetadata decoded,
                          ChunkMetadata::FromMsgpack(encoded));
    metadata = std::move(decoded);
  }
  ABSL_ASSIGN_OR_RETURN(std::string_view ref_view,
                        ReadStringField(&reader, "Chunk.ref"));
  // The payload, read straight out of the buffer: this is the one field whose
  // size is unbounded, so it is the copy worth not making.
  ABSL_ASSIGN_OR_RETURN(std::string_view data_view, reader.ReadBinaryView());
  ABSL_RETURN_IF_ERROR(reader.EnsureFullyConsumed());
  if (!ref_view.empty() && !data_view.empty()) {
    return absl::InvalidArgumentError("Only one of ref or data may be set");
  }
  return Chunk{.metadata = std::move(metadata),
               .ref = std::string(ref_view),
               .data = std::string(data_view)};
}

absl::StatusOr<Chunk> MakeStatusChunk(const absl::Status& status,
                                      bool closing) {
  ABSL_ASSIGN_OR_RETURN(std::string bytes, PackStatus(status));
  ChunkMetadata metadata{.mimetype = std::string(kStatusMimetype)};
  if (closing) {
    ABSL_RETURN_IF_ERROR(
        metadata.SetAttribute(std::string(kCloseAttribute), "1"));
  }
  return Chunk{.metadata = std::move(metadata), .data = std::move(bytes)};
}

bool IsStatusChunk(const Chunk& chunk) {
  return chunk.metadata.has_value() &&
         chunk.metadata->mimetype == kStatusMimetype;
}

bool IsCloseStatusChunk(const Chunk& chunk) {
  return IsStatusChunk(chunk) && chunk.metadata.has_value() &&
         chunk.metadata->attributes.contains(kCloseAttribute);
}

absl::StatusOr<absl::Status> StatusFromStatusChunk(const Chunk& chunk) {
  absl::StatusOr<absl::Status> result;
  if (absl::Status validation = chunk.Validate(); !validation.ok()) {
    result.AssignStatus(std::move(validation));
    return result;
  }
  if (!IsStatusChunk(chunk)) {
    result.AssignStatus(
        absl::InvalidArgumentError("Chunk does not contain a status"));
    return result;
  }
  return UnpackStatus(chunk.data);
}

absl::Status StorageCredentials::Validate() const {
  ABSL_RETURN_IF_ERROR(ValidateName(scheme));
  for (const auto& [name, unused] : fields) {
    ABSL_RETURN_IF_ERROR(ValidateName(name));
  }
  return absl::OkStatus();
}

absl::Status StorageService::Validate() const {
  ABSL_RETURN_IF_ERROR(ValidateName(role));
  if (credentials.has_value()) {
    ABSL_RETURN_IF_ERROR(credentials->Validate());
  }
  return absl::OkStatus();
}

absl::Status StorageIdentity::Validate() const {
  ABSL_RETURN_IF_ERROR(ValidateName(id));
  if (credentials.has_value()) {
    ABSL_RETURN_IF_ERROR(credentials->Validate());
  }
  for (const auto& service : services) {
    ABSL_RETURN_IF_ERROR(service.Validate());
  }
  return absl::OkStatus();
}

size_t StorageIdentity::ApproxBytes() const {
  size_t result = id.size();
  if (credentials.has_value()) {
    result += credentials->scheme.size();
    for (const auto& [key, value] : credentials->fields) {
      result += key.size() + value.size();
    }
  }
  for (const auto& service : services) {
    result += service.role.size() + service.endpoint.size();
    if (service.credentials.has_value()) {
      result += service.credentials->scheme.size();
      for (const auto& [key, value] : service.credentials->fields) {
        result += key.size() + value.size();
      }
    }
  }
  return result;
}

absl::StatusOr<NodeRef> NodeRef::WithCredentials(
    StorageCredentials access, std::optional<std::string_view> role) const {
  ABSL_RETURN_IF_ERROR(Validate());
  ABSL_RETURN_IF_ERROR(access.Validate());
  if (!storage.has_value()) {
    return absl::FailedPreconditionError(
        "Credentials require a storage-qualified reference");
  }
  NodeRef result = *this;
  if (!role.has_value()) {
    result.storage->credentials = std::move(access);
  } else {
    ABSL_RETURN_IF_ERROR(ValidateName(*role));
    bool found = false;
    for (auto& service : result.storage->services) {
      if (service.role == *role) {
        service.credentials = std::move(access);
        found = true;
        break;
      }
    }
    if (!found) {
      return absl::InvalidArgumentError("Unknown storage service role");
    }
  }
  ABSL_RETURN_IF_ERROR(result.Validate());
  return result;
}

std::string StorageIdentity::DebugString() const {
  return absl::StrCat("StorageIdentity(id='",
                      BoundedText(id, kDebugPreviewMaxNameChars),
                      "', services=", services.size(), ")");
}

size_t NodeRef::ApproxBytes() const {
  return id.size() + 4 + (length.has_value() ? 4 : 0) + 1 +
         (storage.has_value() ? storage->ApproxBytes() : 0);
}

size_t NodeRef::EncodedMsgpackSize() const {
  size_t total = MsgpackWriter::StringSize(id.size());
  total = SaturatingAdd(total, MsgpackWriter::UintSize(offset));
  total =
      SaturatingAdd(total, length.has_value() ? MsgpackWriter::UintSize(*length)
                                              : MsgpackWriter::NilSize());
  total = SaturatingAdd(total, storage.has_value()
                                   ? EncodedStorageIdentitySize(*storage)
                                   : MsgpackWriter::NilSize());
  return total;
}

std::string NodeRef::DebugString() const {
  return absl::StrCat(
      "NodeRef(id='", BoundedText(id, kDebugPreviewMaxNameChars),
      "', offset=", offset,
      ", length=", length.has_value() ? absl::StrCat(*length) : "end",
      ", storage=",
      storage.has_value() ? BoundedText(storage->id, kDebugPreviewMaxNameChars)
                          : "local",
      ")");
}

absl::Status NodeRef::Validate() const {
  ABSL_RETURN_IF_ERROR(ValidateName(id));
  if (storage.has_value()) {
    ABSL_RETURN_IF_ERROR(storage->Validate());
  }
  if (length.has_value() &&
      (*length > kUint32Range || *length + offset > kUint32Range)) {
    return absl::InvalidArgumentError("Offset + length must not exceed 2^32");
  }
  return absl::OkStatus();
}

absl::StatusOr<Bytes> NodeRef::ToMsgpack() const {
  // Validated once, here, for the whole tree: Validate() recurses, so leaving
  // it in ToMsgpackInto() as well re-checked every nested id once per ancestor
  // level. ValidateName was 2.19% of profile, most of it that repetition.
  ABSL_RETURN_IF_ERROR(Validate());
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  if (!writer->Reserve(EncodedMsgpackSize())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  ABSL_RETURN_IF_ERROR(ToMsgpackInto(&*writer));
  return writer->TakeBytes();
}

absl::Status NodeRef::ToMsgpackInto(MsgpackWriter* absl_nonnull writer) const {
  ABSL_RETURN_IF_ERROR(writer->PackString(id));
  writer->PackUint(offset);
  if (length.has_value()) {
    writer->PackUint(*length);
  } else {
    writer->PackNil();
  }
  if (storage.has_value()) {
    ABSL_ASSIGN_OR_RETURN(auto value, StorageIdentityToJsonValue(*storage));
    ABSL_RETURN_IF_ERROR(writer->Pack(value));
  } else {
    writer->PackNil();
  }
  return absl::OkStatus();
}

absl::StatusOr<NodeRef> NodeRef::FromMsgpack(std::string_view bytes) {
  MsgpackReader reader(bytes);
  ABSL_ASSIGN_OR_RETURN(std::string_view id_view,
                        ReadStringField(&reader, "NodeRef.id"));
  ABSL_ASSIGN_OR_RETURN(std::uint64_t offset,
                        ReadUintField(&reader, "NodeRef.offset"));
  if (offset > std::numeric_limits<std::uint32_t>::max()) {
    return absl::OutOfRangeError("NodeRef.offset exceeds uint32");
  }
  std::optional<std::uint64_t> length;
  if (!reader.TryReadNil()) {
    ABSL_ASSIGN_OR_RETURN(std::uint64_t parsed,
                          ReadUintField(&reader, "NodeRef.length"));
    length = parsed;
  }
  BoxedOptional<StorageIdentity> storage;
  if (!reader.TryReadNil()) {
    ABSL_ASSIGN_OR_RETURN(auto storage_value,
                          ReadField(&reader, "NodeRef.storage"));
    ABSL_ASSIGN_OR_RETURN(StorageIdentity decoded_storage,
                          StorageIdentityFromJsonValue(storage_value));
    storage = std::move(decoded_storage);
  }
  ABSL_RETURN_IF_ERROR(reader.EnsureFullyConsumed());
  NodeRef result{.id = std::string(id_view),
                 .offset = static_cast<std::uint32_t>(offset),
                 .length = length,
                 .storage = std::move(storage)};
  ABSL_RETURN_IF_ERROR(result.Validate());
  return result;
}

size_t NodeFragment::ApproxBytes() const {
  const size_t data_size =
      std::visit([](const auto& value) { return value.ApproxBytes(); }, data);
  const size_t base = id.size() + (seq.has_value() ? 4 : 1) + 6;
  return data_size > std::numeric_limits<size_t>::max() - base
             ? std::numeric_limits<size_t>::max()
             : base + data_size;
}

size_t NodeFragment::EncodedMsgpackSize() const {
  const bool is_chunk = std::holds_alternative<Chunk>(data);
  const size_t payload_size =
      is_chunk ? std::get<Chunk>(data).EncodedMsgpackSize()
               : std::get<NodeRef>(data).EncodedMsgpackSize();
  size_t total = MsgpackWriter::StringSize(id.size());
  total = SaturatingAdd(total, MsgpackWriter::UintSize(is_chunk ? 0 : 1));
  total = SaturatingAdd(total, MsgpackWriter::BinarySize(payload_size));
  total = SaturatingAdd(total, seq.has_value() ? MsgpackWriter::UintSize(*seq)
                                               : MsgpackWriter::NilSize());
  return SaturatingAdd(total, MsgpackWriter::BoolSize());
}

std::string NodeFragment::DebugString() const {
  const std::string payload = std::holds_alternative<Chunk>(data)
                                  ? std::get<Chunk>(data).DebugString()
                                  : std::get<NodeRef>(data).DebugString();
  return absl::StrCat("NodeFragment(id='",
                      BoundedText(id, kDebugPreviewMaxNameChars),
                      "', seq=", seq.has_value() ? absl::StrCat(*seq) : "none",
                      ", continued=", continued, ", data=", payload, ")");
}

absl::Status NodeFragment::Validate() const {
  if (!id.empty()) {
    ABSL_RETURN_IF_ERROR(ValidateName(id));
  }
  return std::visit([](const auto& value) { return value.Validate(); }, data);
}

absl::StatusOr<Chunk* absl_nonnull> NodeFragment::GetChunk() {
  if (auto* chunk = std::get_if<Chunk>(&data)) {
    return chunk;
  }
  return absl::FailedPreconditionError("Data is not a Chunk");
}

absl::StatusOr<const Chunk* absl_nonnull> NodeFragment::GetChunk() const {
  if (const auto* chunk = std::get_if<Chunk>(&data)) {
    return chunk;
  }
  return absl::FailedPreconditionError("Data is not a Chunk");
}

absl::StatusOr<NodeRef* absl_nonnull> NodeFragment::GetNodeRef() {
  if (auto* node_ref = std::get_if<NodeRef>(&data)) {
    return node_ref;
  }
  return absl::FailedPreconditionError("Data is not a NodeRef");
}

absl::StatusOr<const NodeRef* absl_nonnull> NodeFragment::GetNodeRef() const {
  if (const auto* node_ref = std::get_if<NodeRef>(&data)) {
    return node_ref;
  }
  return absl::FailedPreconditionError("Data is not a NodeRef");
}

absl::StatusOr<Bytes> NodeFragment::ToMsgpack() const {
  // Validated once, here, for the whole tree: Validate() recurses, so leaving
  // it in ToMsgpackInto() as well re-checked every nested id once per ancestor
  // level. ValidateName was 2.19% of profile, most of it that repetition.
  ABSL_RETURN_IF_ERROR(Validate());
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  if (!writer->Reserve(EncodedMsgpackSize())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  ABSL_RETURN_IF_ERROR(ToMsgpackInto(&*writer));
  return writer->TakeBytes();
}

absl::Status NodeFragment::ToMsgpackInto(
    MsgpackWriter* absl_nonnull writer) const {
  ABSL_RETURN_IF_ERROR(writer->PackString(id));
  const bool is_chunk = std::holds_alternative<Chunk>(data);
  writer->PackUint(is_chunk ? 0 : 1);
  const size_t payload_size =
      is_chunk ? std::get<Chunk>(data).EncodedMsgpackSize()
               : std::get<NodeRef>(data).EncodedMsgpackSize();
  ABSL_RETURN_IF_ERROR(writer->PackRecordWithSize(
      payload_size, [this, is_chunk](MsgpackWriter* child) {
        return is_chunk ? std::get<Chunk>(data).ToMsgpackInto(child)
                        : std::get<NodeRef>(data).ToMsgpackInto(child);
      }));
  if (seq.has_value()) {
    writer->PackUint(*seq);
  } else {
    writer->PackNil();
  }
  writer->PackBool(continued);
  return absl::OkStatus();
}

absl::StatusOr<NodeFragment> NodeFragment::FromMsgpack(std::string_view bytes) {
  MsgpackReader reader(bytes);
  ABSL_ASSIGN_OR_RETURN(std::string_view id_view,
                        ReadStringField(&reader, "NodeFragment.id"));
  ABSL_ASSIGN_OR_RETURN(std::uint64_t union_index,
                        ReadUintField(&reader, "NodeFragment.data index"));
  if (union_index > 1) {
    return absl::FailedPreconditionError(
        "Invalid union index; expected 0 for Chunk or 1 for NodeRef");
  }
  // The nested record is parsed in place. Copying it out first duplicated the
  // whole chunk -- payload included -- before Chunk::FromMsgpack had even
  // looked at it.
  ABSL_ASSIGN_OR_RETURN(std::string_view encoded, reader.ReadBinaryView());
  std::variant<Chunk, NodeRef> data;
  if (union_index == 0) {
    ABSL_ASSIGN_OR_RETURN(Chunk chunk, Chunk::FromMsgpack(encoded));
    data = std::move(chunk);
  } else {
    ABSL_ASSIGN_OR_RETURN(NodeRef node_ref, NodeRef::FromMsgpack(encoded));
    data = std::move(node_ref);
  }
  std::optional<std::uint32_t> seq;
  if (!reader.TryReadNil()) {
    ABSL_ASSIGN_OR_RETURN(std::uint64_t parsed,
                          ReadUintField(&reader, "NodeFragment.seq"));
    if (parsed > std::numeric_limits<std::uint32_t>::max()) {
      return absl::OutOfRangeError("NodeFragment.seq exceeds uint32");
    }
    seq = static_cast<std::uint32_t>(parsed);
  }
  absl::StatusOr<bool> continued = reader.ReadBool();
  if (!continued.ok()) {
    return absl::InvalidArgumentError("NodeFragment.continued must be bool");
  }
  ABSL_RETURN_IF_ERROR(reader.EnsureFullyConsumed());
  if (!id_view.empty()) {
    ABSL_RETURN_IF_ERROR(ValidateName(id_view));
  }
  return NodeFragment{.id = std::string(id_view),
                      .data = std::move(data),
                      .seq = seq,
                      .continued = *continued};
}

size_t Port::ApproxBytes() const {
  return name.size() + id.size() + 1;
}

size_t Port::EncodedMsgpackSize() const {
  return SaturatingAdd(MsgpackWriter::StringSize(name.size()),
                       MsgpackWriter::StringSize(id.size()));
}

std::string Port::DebugString() const {
  return absl::StrCat("Port(name='",
                      BoundedText(name, kDebugPreviewMaxNameChars), "', id='",
                      BoundedText(id, kDebugPreviewMaxNameChars), "')");
}

absl::Status Port::Validate() const {
  if (!name.empty()) {
    ABSL_RETURN_IF_ERROR(ValidateName(name));
  }
  return id.empty() ? absl::OkStatus() : ValidateName(id);
}

absl::StatusOr<Bytes> Port::ToMsgpack() const {
  // Validated once, here, for the whole tree: Validate() recurses, so leaving
  // it in ToMsgpackInto() as well re-checked every nested id once per ancestor
  // level. ValidateName was 2.19% of profile, most of it that repetition.
  ABSL_RETURN_IF_ERROR(Validate());
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  if (!writer->Reserve(EncodedMsgpackSize())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  ABSL_RETURN_IF_ERROR(ToMsgpackInto(&*writer));
  return writer->TakeBytes();
}

absl::Status Port::ToMsgpackInto(MsgpackWriter* absl_nonnull writer) const {
  ABSL_RETURN_IF_ERROR(writer->PackString(name));
  return writer->PackString(id);
}

absl::StatusOr<Port> Port::FromMsgpack(std::string_view bytes) {
  MsgpackReader reader(bytes);
  ABSL_ASSIGN_OR_RETURN(std::string_view name_view,
                        ReadStringField(&reader, "Port.name"));
  ABSL_ASSIGN_OR_RETURN(std::string_view id_view,
                        ReadStringField(&reader, "Port.id"));
  ABSL_RETURN_IF_ERROR(reader.EnsureFullyConsumed());
  Port result{.name = std::string(name_view), .id = std::string(id_view)};
  ABSL_RETURN_IF_ERROR(result.Validate());
  return result;
}

size_t ActionMessage::ApproxBytes() const {
  size_t result = id.size() + name.size() + 8;
  for (const Port& port : inputs) {
    result += port.ApproxBytes();
  }
  for (const Port& port : outputs) {
    result += port.ApproxBytes();
  }
  for (const auto& [key, value] : headers) {
    result += key.size() + value.size();
  }
  return result;
}

size_t ActionMessage::EncodedMsgpackSize() const {
  size_t total = SaturatingAdd(MsgpackWriter::StringSize(id.size()),
                               MsgpackWriter::StringSize(name.size()));
  for (const std::vector<Port>* ports : {&inputs, &outputs}) {
    total = SaturatingAdd(total, MsgpackWriter::ArrayHeaderSize(ports->size()));
    for (const Port& port : *ports) {
      total = SaturatingAdd(
          total, MsgpackWriter::BinarySize(port.EncodedMsgpackSize()));
    }
  }
  return SaturatingAdd(total, EncodedByteMapSize(headers));
}

std::string ActionMessage::DebugString() const {
  return absl::StrCat("ActionMessage(id='",
                      BoundedText(id, kDebugPreviewMaxNameChars), "', name='",
                      BoundedText(name, kDebugPreviewMaxNameChars),
                      "', inputs=", inputs.size(), ", outputs=", outputs.size(),
                      ", headers=", headers.size(), ")");
}

absl::Status ActionMessage::Validate() const {
  if (!id.empty()) {
    ABSL_RETURN_IF_ERROR(ValidateName(id));
  }
  if (!name.empty()) {
    ABSL_RETURN_IF_ERROR(ValidateName(name));
  }
  for (const Port& port : inputs) {
    ABSL_RETURN_IF_ERROR(port.Validate());
  }
  for (const Port& port : outputs) {
    ABSL_RETURN_IF_ERROR(port.Validate());
  }
  for (const auto& [key, unused] : headers) {
    (void)unused;
    ABSL_RETURN_IF_ERROR(ValidateName(key));
  }
  return absl::OkStatus();
}

absl::StatusOr<Bytes> ActionMessage::ToMsgpack() const {
  // Validated once, here, for the whole tree: Validate() recurses, so leaving
  // it in ToMsgpackInto() as well re-checked every nested id once per ancestor
  // level. ValidateName was 2.19% of profile, most of it that repetition.
  ABSL_RETURN_IF_ERROR(Validate());
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  if (!writer->Reserve(EncodedMsgpackSize())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  ABSL_RETURN_IF_ERROR(ToMsgpackInto(&*writer));
  return writer->TakeBytes();
}

absl::Status ActionMessage::ToMsgpackInto(
    MsgpackWriter* absl_nonnull writer) const {
  ABSL_RETURN_IF_ERROR(writer->PackString(id));
  ABSL_RETURN_IF_ERROR(writer->PackString(name));
  for (const std::vector<Port>* ports : {&inputs, &outputs}) {
    ABSL_RETURN_IF_ERROR(writer->PackArrayHeader(ports->size()));
    for (const Port& port : *ports) {
      ABSL_RETURN_IF_ERROR(writer->PackRecordWithSize(
          port.EncodedMsgpackSize(),
          [&port](MsgpackWriter* child) { return port.ToMsgpackInto(child); }));
    }
  }
  return PackByteMap(writer, headers);
}

absl::StatusOr<ActionMessage> ActionMessage::FromMsgpack(
    std::string_view bytes) {
  MsgpackReader reader(bytes);
  ABSL_ASSIGN_OR_RETURN(std::string_view id_view,
                        ReadStringField(&reader, "ActionMessage.id"));
  ABSL_ASSIGN_OR_RETURN(std::string_view name_view,
                        ReadStringField(&reader, "ActionMessage.name"));
  auto decode_ports =
      [&reader](std::string_view field) -> absl::StatusOr<std::vector<Port>> {
    absl::StatusOr<size_t> count = reader.ReadArrayLength();
    if (!count.ok()) {
      return absl::InvalidArgumentError(absl::StrCat(field, " must be a list"));
    }
    std::vector<Port> result;
    result.reserve(*count);
    for (size_t index = 0; index < *count; ++index) {
      ABSL_ASSIGN_OR_RETURN(std::string_view encoded, reader.ReadBinaryView());
      ABSL_ASSIGN_OR_RETURN(Port port, Port::FromMsgpack(encoded));
      result.push_back(std::move(port));
    }
    return result;
  };
  ABSL_ASSIGN_OR_RETURN(std::vector<Port> inputs,
                        decode_ports("ActionMessage.inputs"));
  ABSL_ASSIGN_OR_RETURN(std::vector<Port> outputs,
                        decode_ports("ActionMessage.outputs"));
  ABSL_ASSIGN_OR_RETURN(ByteMap headers,
                        DecodeByteMap(&reader, "ActionMessage.headers"));
  ABSL_RETURN_IF_ERROR(reader.EnsureFullyConsumed());
  if (!id_view.empty()) {
    ABSL_RETURN_IF_ERROR(ValidateName(id_view));
  }
  if (!name_view.empty()) {
    ABSL_RETURN_IF_ERROR(ValidateName(name_view));
  }
  return ActionMessage{.id = std::string(id_view),
                       .name = std::string(name_view),
                       .inputs = std::move(inputs),
                       .outputs = std::move(outputs),
                       .headers = std::move(headers)};
}

size_t WireMessage::ApproxBytes() const {
  size_t result = 8;
  const auto add = [&result](size_t amount) {
    result = amount > std::numeric_limits<size_t>::max() - result
                 ? std::numeric_limits<size_t>::max()
                 : result + amount;
  };
  for (const NodeFragment& fragment : node_fragments) {
    add(fragment.ApproxBytes());
  }
  for (const ActionMessage& action : actions) {
    add(action.ApproxBytes());
  }
  for (const auto& [key, value] : headers) {
    add(key.size());
    add(value.size());
  }
  return result;
}

size_t WireMessage::EncodedMsgpackSize() const {
  size_t total = MsgpackWriter::UintSize(kVersion);
  total = SaturatingAdd(total,
                        MsgpackWriter::ArrayHeaderSize(node_fragments.size()));
  for (const NodeFragment& fragment : node_fragments) {
    total = SaturatingAdd(
        total, MsgpackWriter::BinarySize(fragment.EncodedMsgpackSize()));
  }
  total = SaturatingAdd(total, MsgpackWriter::ArrayHeaderSize(actions.size()));
  for (const ActionMessage& action : actions) {
    total = SaturatingAdd(
        total, MsgpackWriter::BinarySize(action.EncodedMsgpackSize()));
  }
  return SaturatingAdd(total, EncodedByteMapSize(headers));
}

std::string WireMessage::DebugString() const {
  std::ostringstream stream;
  stream << "WireMessage(headers={";
  size_t header_count = 0;
  for (const auto& [key, value] : headers) {
    if (header_count == kDebugPreviewMaxHeaders) {
      break;
    }
    if (header_count != 0) {
      stream << ", ";
    }
    stream << '\'' << key << "': <" << value.size() << " bytes>";
    ++header_count;
  }
  if (header_count < headers.size()) {
    stream << ", ... <" << headers.size() - header_count << " more headers>";
  }
  stream << '}';
  if (!node_fragments.empty()) {
    stream << ", node_fragments=" << node_fragments.size() << " [";
    const size_t count =
        std::min(node_fragments.size(), kDebugPreviewMaxFragments);
    for (size_t index = 0; index < count; ++index) {
      if (index != 0) {
        stream << "; ";
      }
      const NodeFragment& fragment = node_fragments[index];
      stream << (fragment.id.empty() ? "<anonymous>" : fragment.id) << ": ";
      if (const Chunk* chunk = std::get_if<Chunk>(&fragment.data)) {
        stream << BoundedText(DebugChunk(*chunk), kDebugPreviewMaxContentChars);
      } else {
        const auto& node_ref = std::get<NodeRef>(fragment.data);
        stream << "node_ref=" << node_ref.id << '[' << node_ref.offset << ':';
        if (node_ref.length) {
          stream << static_cast<std::uint64_t>(node_ref.offset) +
                        *node_ref.length;
        } else {
          stream << "end";
        }
        stream << ']';
      }
    }
    if (count < node_fragments.size()) {
      stream << "; ... <" << node_fragments.size() - count << " more>";
    }
    stream << ']';
  }
  if (!actions.empty()) {
    stream << ", actions=" << actions.size() << " [";
    const size_t count = std::min(actions.size(), kDebugPreviewMaxActions);
    for (size_t index = 0; index < count; ++index) {
      if (index != 0) {
        stream << ", ";
      }
      stream << '\''
             << BoundedText(actions[index].name, kDebugPreviewMaxNameChars)
             << '\'';
    }
    if (count < actions.size()) {
      stream << ", ... <" << actions.size() - count << " more>";
    }
    stream << ']';
  }
  stream << ')';
  return BoundedText(stream.str(), kDebugStringMaxChars);
}

absl::Status WireMessage::Validate() const {
  for (const NodeFragment& fragment : node_fragments) {
    ABSL_RETURN_IF_ERROR(fragment.Validate());
  }
  for (const ActionMessage& action : actions) {
    ABSL_RETURN_IF_ERROR(action.Validate());
  }
  for (const auto& [key, unused] : headers) {
    (void)unused;
    ABSL_RETURN_IF_ERROR(ValidateName(key));
  }
  return absl::OkStatus();
}

absl::StatusOr<Bytes> WireMessage::ToMsgpack() const {
  // Validated once, here, for the whole tree: Validate() recurses, so leaving
  // it in ToMsgpackInto() as well re-checked every nested id once per ancestor
  // level. ValidateName was 2.19% of profile, most of it that repetition.
  ABSL_RETURN_IF_ERROR(Validate());
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  if (!writer->Reserve(EncodedMsgpackSize())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  ABSL_RETURN_IF_ERROR(ToMsgpackInto(&*writer));
  return writer->TakeBytes();
}

absl::Status WireMessage::ToMsgpackInto(
    MsgpackWriter* absl_nonnull writer) const {
  writer->PackUint(kVersion);
  ABSL_RETURN_IF_ERROR(writer->PackArrayHeader(node_fragments.size()));
  for (const NodeFragment& fragment : node_fragments) {
    ABSL_RETURN_IF_ERROR(writer->PackRecordWithSize(
        fragment.EncodedMsgpackSize(), [&fragment](MsgpackWriter* child) {
          return fragment.ToMsgpackInto(child);
        }));
  }
  ABSL_RETURN_IF_ERROR(writer->PackArrayHeader(actions.size()));
  for (const ActionMessage& action : actions) {
    ABSL_RETURN_IF_ERROR(writer->PackRecordWithSize(
        action.EncodedMsgpackSize(), [&action](MsgpackWriter* child) {
          return action.ToMsgpackInto(child);
        }));
  }
  return PackByteMap(writer, headers);
}

absl::StatusOr<WireMessage> WireMessage::FromMsgpack(std::string_view bytes) {
  MsgpackReader reader(bytes);
  ABSL_ASSIGN_OR_RETURN(std::uint64_t version,
                        ReadUintField(&reader, "WireMessage.version"));
  if (version != kVersion) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid serialized WireMessage version: ", version));
  }
  // Each element is decoded straight out of the source buffer. Materialising
  // the array as JSON first meant a vector allocation and two copies of every
  // element's bytes before its own decoder had seen them.
  auto decode_binary_list = [&reader](std::string_view field, auto decode_one) {
    using Result = decltype(decode_one(std::string_view{}));
    using Value = typename Result::value_type;
    absl::StatusOr<size_t> count = reader.ReadArrayLength();
    if (!count.ok()) {
      return absl::StatusOr<std::vector<Value>>(
          absl::InvalidArgumentError(absl::StrCat(field, " must be a list")));
    }
    std::vector<Value> result;
    result.reserve(*count);
    for (size_t index = 0; index < *count; ++index) {
      absl::StatusOr<std::string_view> encoded = reader.ReadBinaryView();
      if (!encoded.ok()) {
        return absl::StatusOr<std::vector<Value>>(encoded.status());
      }
      Result decoded = decode_one(*encoded);
      if (!decoded.ok()) {
        return absl::StatusOr<std::vector<Value>>(decoded.status());
      }
      result.push_back(std::move(*decoded));
    }
    return absl::StatusOr<std::vector<Value>>(std::move(result));
  };
  ABSL_ASSIGN_OR_RETURN(std::vector<NodeFragment> fragments,
                        decode_binary_list("WireMessage.node_fragments",
                                           NodeFragment::FromMsgpack));
  ABSL_ASSIGN_OR_RETURN(
      std::vector<ActionMessage> actions,
      decode_binary_list("WireMessage.actions", ActionMessage::FromMsgpack));
  ABSL_ASSIGN_OR_RETURN(ByteMap headers,
                        DecodeByteMap(&reader, "WireMessage.headers"));
  ABSL_RETURN_IF_ERROR(reader.EnsureFullyConsumed());
  return WireMessage{.node_fragments = std::move(fragments),
                     .actions = std::move(actions),
                     .headers = std::move(headers)};
}

bool IsHalfCloseMessage(const WireMessage& message) {
  return message.actions.empty() && message.node_fragments.empty();
}

WireMessage MakeHalfCloseMessage(ByteMap trailers) {
  return WireMessage{.headers = std::move(trailers)};
}

size_t EmptyWireMessageSize() {
  static const size_t size = [] {
    absl::StatusOr<Bytes> encoded = WireMessage{}.ToMsgpack();
    return encoded.ok() ? encoded->size() : 0;
  }();
  return size;
}

}  // namespace a11::data
