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

#include "a11/net/wire_compact.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>

#include "a11/data/types.h"
#include "a11/io/bytes.h"

namespace a11::net {
namespace {

// Wire tags for interned strings (string_table_ + kStaticStrings).
constexpr std::uint8_t kStrEmpty = 0x00;
constexpr std::uint8_t kStrStaticBase = 0x01;
constexpr std::uint8_t kStrStaticMax = 0x1F;
constexpr std::uint8_t kStrDynInlineBase = 0x20;
constexpr std::uint8_t kStrDynInlineMax = 0x7F;
constexpr std::uint8_t kStrDynInlineCount =
    static_cast<std::uint8_t>(kStrDynInlineMax - kStrDynInlineBase + 1);
constexpr std::uint8_t kStrDynExt = 0x80;
constexpr std::uint8_t kStrLiteralIntern = 0x81;
constexpr std::uint8_t kStrLiteralRaw = 0x82;

// Wire tags for '#'-prefixes / action IDs (prefix_table_).
constexpr std::uint8_t kPrefixEmpty = 0x00;
constexpr std::uint8_t kPrefixDynInlineBase = 0x01;
constexpr std::uint8_t kPrefixDynInlineMax = 0x7F;
constexpr std::uint8_t kPrefixDynInlineCount =
    static_cast<std::uint8_t>(kPrefixDynInlineMax - kPrefixDynInlineBase + 1);
constexpr std::uint8_t kPrefixDynExt = 0x80;
constexpr std::uint8_t kPrefixLiteralIntern = 0x81;
constexpr std::uint8_t kPrefixLiteralRaw = 0x82;

// Top-level WireMessage flags.
constexpr std::uint8_t kMsgHasFragments = 0x01;
constexpr std::uint8_t kMsgHasActions = 0x02;
constexpr std::uint8_t kMsgHasHeaders = 0x04;
constexpr std::uint8_t kMsgReservedMask = 0xF8;

// ActionMessage flags.
constexpr std::uint8_t kActionHasId = 0x01;
constexpr std::uint8_t kActionHasName = 0x02;
constexpr std::uint8_t kActionHasInputs = 0x04;
constexpr std::uint8_t kActionHasOutputs = 0x08;
constexpr std::uint8_t kActionHasHeaders = 0x10;
constexpr std::uint8_t kActionReservedMask = 0xE0;

// Port encoding modes inside ActionMessage.
constexpr std::uint8_t kPortExplicitId = 0x00;
constexpr std::uint8_t kPortImplicitActionId = 0x01;

// NodeId encoding modes.
constexpr std::uint8_t kNodeIdEmpty = 0;
constexpr std::uint8_t kNodeIdSplit = 1;
constexpr std::uint8_t kNodeIdPlain = 2;

// NodeFragment flags.
constexpr std::uint8_t kFragIdModeMask = 0x03;
constexpr std::uint8_t kFragIsNodeRef = 0x04;
constexpr std::uint8_t kFragSeqShift = 3;
constexpr std::uint8_t kFragSeqMask = 0x03;
constexpr std::uint8_t kFragSeqNone = 0;
constexpr std::uint8_t kFragSeqZero = 1;
constexpr std::uint8_t kFragSeqVarint = 2;
constexpr std::uint8_t kFragContinued = 0x20;
constexpr std::uint8_t kFragReservedMask = 0xC0;

// Chunk flags.
constexpr std::uint8_t kChunkHasMetadata = 0x01;
constexpr std::uint8_t kChunkHasRef = 0x02;
constexpr std::uint8_t kChunkHasData = 0x04;
constexpr std::uint8_t kChunkHasMimetype = 0x08;
constexpr std::uint8_t kChunkHasTimestamp = 0x10;
constexpr std::uint8_t kChunkHasAttributes = 0x20;
constexpr std::uint8_t kChunkReservedMask = 0xC0;

// NodeRef flags.
constexpr std::uint8_t kNodeRefHasOffset = 0x01;
constexpr std::uint8_t kNodeRefHasLength = 0x02;
constexpr std::uint8_t kNodeRefHasStorage = 0x04;
constexpr std::uint8_t kNodeRefReservedMask = 0xF8;

// StorageIdentity flags.
constexpr std::uint8_t kStorageHasCredentials = 0x01;
constexpr std::uint8_t kStorageHasServices = 0x02;
constexpr std::uint8_t kStorageReservedMask = 0xFC;

constexpr size_t kMaxCompactCollectionCount = 1024 * 1024;

// Well-known static strings (1-indexed wire codes 0x01..0x10).
constexpr std::array<std::string_view, 16> kStaticStrings = {
    "request",                    // 0x01
    "reply",                      // 0x02
    "__status__",                 // 0x03
    "__dispatch_status__",        // 0x04
    "application/x-msgpack",      // 0x05
    "application/json",           // 0x06
    "application/x-a11-status",   // 0x07
    "application/octet-stream",   // 0x08
    "text/plain",                 // 0x09
    "text/plain; charset=utf-8",  // 0x0A
    "a11-close",                  // 0x0B
    "x-a11-abort-status",         // 0x0C
    "input",                      // 0x0D
    "output",                     // 0x0E
    "error",                      // 0x0F
    "1",                          // 0x10
};

static_assert(kStaticStrings.size() <=
              static_cast<size_t>(kStrStaticMax - kStrStaticBase + 1));

std::optional<std::uint8_t> LookupStaticString(std::string_view value) {
  for (size_t index = 0; index < kStaticStrings.size(); ++index) {
    if (kStaticStrings[index] == value) {
      return static_cast<std::uint8_t>(kStrStaticBase + index);
    }
  }
  return std::nullopt;
}

void AppendByte(std::string* absl_nonnull output, std::uint8_t value) {
  output->push_back(static_cast<char>(value));
}

void AppendVarint(std::string* absl_nonnull output, std::uint64_t value) {
  std::array<char, 10> encoded{};
  size_t length = 0;
  while (value >= 0x80ULL) {
    encoded[length++] = static_cast<char>((value & 0x7FULL) | 0x80ULL);
    value >>= 7U;
  }
  encoded[length++] = static_cast<char>(value);
  output->append(encoded.data(), length);
}

void AppendLengthPrefixedBytes(std::string* absl_nonnull output,
                               std::string_view value) {
  AppendVarint(output, static_cast<std::uint64_t>(value.size()));
  output->append(value.data(), value.size());
}

absl::StatusOr<std::uint8_t> ReadByte(std::string_view bytes,
                                      size_t* absl_nonnull pos) {
  if (*pos >= bytes.size()) {
    return absl::InvalidArgumentError("Unexpected end of compact wire frame");
  }
  const auto value = static_cast<std::uint8_t>(bytes[*pos]);
  ++(*pos);
  return value;
}

absl::StatusOr<std::uint64_t> ReadVarint(std::string_view bytes,
                                         size_t* absl_nonnull pos) {
  std::uint64_t result = 0;
  unsigned int shift = 0;
  for (int index = 0; index < 10; ++index) {
    if (*pos >= bytes.size()) {
      return absl::InvalidArgumentError(
          "Truncated varint in compact wire frame");
    }
    const auto byte = static_cast<std::uint8_t>(bytes[*pos]);
    ++(*pos);
    if (index == 9 && byte > 0x01U) {
      return absl::InvalidArgumentError(
          "Varint overflow in compact wire frame");
    }
    result |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
    if ((byte & 0x80U) == 0) {
      return result;
    }
    shift += 7U;
  }
  return absl::InvalidArgumentError("Varint exceeds 10 bytes");
}

absl::StatusOr<std::string_view> ReadBytesSlice(std::string_view bytes,
                                                size_t* absl_nonnull pos,
                                                size_t length) {
  if (length > bytes.size() - *pos) {
    return absl::InvalidArgumentError(
        "Length exceeds remaining compact wire frame bytes");
  }
  const std::string_view slice = bytes.substr(*pos, length);
  *pos += length;
  return slice;
}

absl::StatusOr<std::string_view> ReadLengthPrefixedSlice(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint64_t length, ReadVarint(bytes, pos));
  if (length > bytes.size() - *pos) {
    return absl::InvalidArgumentError(
        "Length-prefixed field exceeds remaining compact wire frame bytes");
  }
  return ReadBytesSlice(bytes, pos, static_cast<size_t>(length));
}

absl::StatusOr<size_t> ReadBoundedCount(std::string_view bytes,
                                        size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint64_t count, ReadVarint(bytes, pos));
  if (count > kMaxCompactCollectionCount || count > bytes.size() - *pos) {
    return absl::InvalidArgumentError(
        "Collection count exceeds compact wire frame bounds");
  }
  return static_cast<size_t>(count);
}

bool MatchesImplicitActionPortId(std::string_view action_id,
                                 const data::Port& port) {
  if (action_id.empty() || port.name.empty()) {
    return false;
  }
  if (port.id.size() != action_id.size() + 1 + port.name.size()) {
    return false;
  }
  if (port.id[action_id.size()] != '#') {
    return false;
  }
  return std::string_view(port.id).substr(0, action_id.size()) == action_id &&
         std::string_view(port.id).substr(action_id.size() + 1) == port.name;
}

}  // namespace

// --- CompactWireEncoder::RingTable ---

std::optional<std::uint8_t> CompactWireEncoder::RingTable::Lookup(
    std::string_view value) const {
  const auto found = index_.find(value);
  if (found == index_.end()) {
    return std::nullopt;
  }
  return found->second;
}

std::uint8_t CompactWireEncoder::RingTable::Insert(std::string_view value) {
  const std::uint8_t slot = next_slot_;
  next_slot_ = static_cast<std::uint8_t>(
      (static_cast<unsigned int>(next_slot_) + 1U) & 0xFFU);
  if (count_ == kCompactDictionaryCapacity) {
    index_.erase(entries_[slot]);
  } else {
    ++count_;
  }
  entries_[slot].assign(value.data(), value.size());
  index_.insert_or_assign(entries_[slot], slot);
  return slot;
}

void CompactWireEncoder::RingTable::Reset() {
  index_.clear();
  for (std::string& entry : entries_) {
    entry.clear();
  }
  next_slot_ = 0;
  count_ = 0;
}

// --- CompactWireEncoder ---

void CompactWireEncoder::Reset() {
  prefix_table_.Reset();
  string_table_.Reset();
}

void CompactWireEncoder::WriteInternedString(std::string_view value,
                                             std::string* absl_nonnull output) {
  if (value.empty()) {
    AppendByte(output, kStrEmpty);
    return;
  }
  if (const std::optional<std::uint8_t> static_code = LookupStaticString(value);
      static_code.has_value()) {
    AppendByte(output, *static_code);
    return;
  }
  if (const std::optional<std::uint8_t> slot = string_table_.Lookup(value);
      slot.has_value()) {
    if (*slot < kStrDynInlineCount) {
      AppendByte(output, static_cast<std::uint8_t>(kStrDynInlineBase + *slot));
    } else {
      AppendByte(output, kStrDynExt);
      AppendByte(output, *slot);
    }
    return;
  }
  if (value.size() <= kMaxCompactInternedLength) {
    (void)string_table_.Insert(value);
    AppendByte(output, kStrLiteralIntern);
    AppendLengthPrefixedBytes(output, value);
    return;
  }
  AppendByte(output, kStrLiteralRaw);
  AppendLengthPrefixedBytes(output, value);
}

void CompactWireEncoder::WritePrefix(std::string_view value,
                                     std::string* absl_nonnull output) {
  if (value.empty()) {
    AppendByte(output, kPrefixEmpty);
    return;
  }
  if (const std::optional<std::uint8_t> slot = prefix_table_.Lookup(value);
      slot.has_value()) {
    if (*slot < kPrefixDynInlineCount) {
      AppendByte(output,
                 static_cast<std::uint8_t>(kPrefixDynInlineBase + *slot));
    } else {
      AppendByte(output, kPrefixDynExt);
      AppendByte(output, *slot);
    }
    return;
  }
  if (value.size() <= kMaxCompactInternedLength) {
    (void)prefix_table_.Insert(value);
    AppendByte(output, kPrefixLiteralIntern);
    AppendLengthPrefixedBytes(output, value);
    return;
  }
  AppendByte(output, kPrefixLiteralRaw);
  AppendLengthPrefixedBytes(output, value);
}

void CompactWireEncoder::WriteStandaloneNodeId(
    std::string_view id, std::string* absl_nonnull output) {
  if (id.empty()) {
    AppendByte(output, kNodeIdEmpty);
    return;
  }
  const size_t hash = id.find('#');
  if (hash != std::string_view::npos) {
    AppendByte(output, kNodeIdSplit);
    WritePrefix(id.substr(0, hash), output);
    WriteInternedString(id.substr(hash + 1), output);
    return;
  }
  AppendByte(output, kNodeIdPlain);
  WriteInternedString(id, output);
}

void CompactWireEncoder::WriteByteMap(const data::ByteMap& map,
                                      std::string* absl_nonnull output) {
  absl::InlinedVector<const data::ByteMap::value_type*, 8> entries;
  entries.reserve(map.size());
  for (const auto& entry : map) {
    entries.push_back(&entry);
  }
  std::sort(entries.begin(), entries.end(),
            [](const data::ByteMap::value_type* absl_nonnull left,
               const data::ByteMap::value_type* absl_nonnull right) {
              return left->first < right->first;
            });
  AppendVarint(output, static_cast<std::uint64_t>(entries.size()));
  for (const data::ByteMap::value_type* entry : entries) {
    WriteInternedString(entry->first, output);
    AppendLengthPrefixedBytes(output, entry->second);
  }
}

void CompactWireEncoder::WriteChunk(const data::Chunk& chunk,
                                    std::string* absl_nonnull output) {
  std::uint8_t flags = 0;
  if (chunk.metadata.has_value()) {
    flags |= kChunkHasMetadata;
    if (!chunk.metadata->mimetype.empty()) {
      flags |= kChunkHasMimetype;
    }
    if (chunk.metadata->timestamp.has_value()) {
      flags |= kChunkHasTimestamp;
    }
    if (!chunk.metadata->attributes.empty()) {
      flags |= kChunkHasAttributes;
    }
  }
  if (!chunk.ref.empty()) {
    flags |= kChunkHasRef;
  }
  if (!chunk.data.empty()) {
    flags |= kChunkHasData;
  }
  AppendByte(output, flags);
  if ((flags & kChunkHasMimetype) != 0) {
    WriteInternedString(chunk.metadata->mimetype, output);
  }
  if ((flags & kChunkHasTimestamp) != 0) {
    const std::int64_t micros = absl::ToUnixMicros(*chunk.metadata->timestamp);
    io::AppendBigEndian<std::uint64_t>(*output,
                                       static_cast<std::uint64_t>(micros));
  }
  if ((flags & kChunkHasAttributes) != 0) {
    WriteByteMap(chunk.metadata->attributes, output);
  }
  if ((flags & kChunkHasRef) != 0) {
    WriteStandaloneNodeId(chunk.ref, output);
  }
  if ((flags & kChunkHasData) != 0) {
    AppendLengthPrefixedBytes(output, chunk.data);
  }
}

void CompactWireEncoder::WriteStorageCredentials(
    const data::StorageCredentials& creds, std::string* absl_nonnull output) {
  WriteInternedString(creds.scheme, output);
  absl::InlinedVector<const std::pair<const std::string, std::string>*, 4>
      entries;
  entries.reserve(creds.fields.size());
  for (const auto& entry : creds.fields) {
    entries.push_back(&entry);
  }
  std::sort(
      entries.begin(), entries.end(),
      [](const std::pair<const std::string, std::string>* absl_nonnull left,
         const std::pair<const std::string, std::string>* absl_nonnull right) {
        return left->first < right->first;
      });
  AppendVarint(output, static_cast<std::uint64_t>(entries.size()));
  for (const auto* entry : entries) {
    WriteInternedString(entry->first, output);
    AppendLengthPrefixedBytes(output, entry->second);
  }
}

void CompactWireEncoder::WriteStorageIdentity(
    const data::StorageIdentity& storage, std::string* absl_nonnull output) {
  WriteInternedString(storage.id, output);
  std::uint8_t flags = 0;
  if (storage.credentials.has_value()) {
    flags |= kStorageHasCredentials;
  }
  if (!storage.services.empty()) {
    flags |= kStorageHasServices;
  }
  AppendByte(output, flags);
  if (storage.credentials.has_value()) {
    WriteStorageCredentials(*storage.credentials, output);
  }
  if (!storage.services.empty()) {
    AppendVarint(output, static_cast<std::uint64_t>(storage.services.size()));
    for (const data::StorageService& service : storage.services) {
      WriteInternedString(service.role, output);
      AppendLengthPrefixedBytes(output, service.endpoint);
      AppendByte(output, service.credentials.has_value() ? 1 : 0);
      if (service.credentials.has_value()) {
        WriteStorageCredentials(*service.credentials, output);
      }
    }
  }
}

void CompactWireEncoder::WriteNodeRef(const data::NodeRef& ref,
                                      std::string* absl_nonnull output) {
  std::uint8_t flags = 0;
  if (ref.offset != 0) {
    flags |= kNodeRefHasOffset;
  }
  if (ref.length.has_value()) {
    flags |= kNodeRefHasLength;
  }
  if (ref.storage.has_value()) {
    flags |= kNodeRefHasStorage;
  }
  AppendByte(output, flags);
  WriteStandaloneNodeId(ref.id, output);
  if (ref.offset != 0) {
    AppendVarint(output, ref.offset);
  }
  if (ref.length.has_value()) {
    AppendVarint(output, *ref.length);
  }
  if (ref.storage.has_value()) {
    WriteStorageIdentity(*ref.storage, output);
  }
}

void CompactWireEncoder::WriteNodeFragment(const data::NodeFragment& fragment,
                                           std::string* absl_nonnull output) {
  const size_t hash = fragment.id.find('#');
  std::uint8_t id_mode = kNodeIdEmpty;
  if (!fragment.id.empty()) {
    id_mode = hash != std::string_view::npos ? kNodeIdSplit : kNodeIdPlain;
  }
  const bool is_node_ref = std::holds_alternative<data::NodeRef>(fragment.data);
  std::uint8_t seq_mode = kFragSeqNone;
  if (fragment.seq.has_value()) {
    seq_mode = *fragment.seq == 0 ? kFragSeqZero : kFragSeqVarint;
  }
  std::uint8_t flags = static_cast<std::uint8_t>(
      id_mode | (is_node_ref ? kFragIsNodeRef : 0U) |
      (seq_mode << kFragSeqShift) | (fragment.continued ? kFragContinued : 0U));
  AppendByte(output, flags);
  if (id_mode == kNodeIdSplit) {
    const std::string_view view(fragment.id);
    WritePrefix(view.substr(0, hash), output);
    WriteInternedString(view.substr(hash + 1), output);
  } else if (id_mode == kNodeIdPlain) {
    WriteInternedString(fragment.id, output);
  }
  if (seq_mode == kFragSeqVarint) {
    AppendVarint(output, *fragment.seq);
  }
  if (is_node_ref) {
    WriteNodeRef(std::get<data::NodeRef>(fragment.data), output);
  } else {
    WriteChunk(std::get<data::Chunk>(fragment.data), output);
  }
}

void CompactWireEncoder::WriteActionMessage(const data::ActionMessage& action,
                                            std::string* absl_nonnull output) {
  std::uint8_t flags = 0;
  if (!action.id.empty()) {
    flags |= kActionHasId;
  }
  if (!action.name.empty()) {
    flags |= kActionHasName;
  }
  if (!action.inputs.empty()) {
    flags |= kActionHasInputs;
  }
  if (!action.outputs.empty()) {
    flags |= kActionHasOutputs;
  }
  if (!action.headers.empty()) {
    flags |= kActionHasHeaders;
  }
  AppendByte(output, flags);
  if (!action.id.empty()) {
    WritePrefix(action.id, output);
  }
  if (!action.name.empty()) {
    WriteInternedString(action.name, output);
  }
  const auto write_ports = [&](const std::vector<data::Port>& ports) {
    AppendVarint(output, static_cast<std::uint64_t>(ports.size()));
    for (const data::Port& port : ports) {
      if (MatchesImplicitActionPortId(action.id, port)) {
        AppendByte(output, kPortImplicitActionId);
        WriteInternedString(port.name, output);
      } else {
        AppendByte(output, kPortExplicitId);
        WriteInternedString(port.name, output);
        WriteStandaloneNodeId(port.id, output);
      }
    }
  };
  if (!action.inputs.empty()) {
    write_ports(action.inputs);
  }
  if (!action.outputs.empty()) {
    write_ports(action.outputs);
  }
  if (!action.headers.empty()) {
    WriteByteMap(action.headers, output);
  }
}

absl::Status CompactWireEncoder::EncodeInto(const data::WireMessage& message,
                                            std::string* absl_nonnull output) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  return EncodeIntoValidated(message, output);
}

absl::Status CompactWireEncoder::EncodeIntoValidated(
    const data::WireMessage& message, std::string* absl_nonnull output) {
  const size_t approx = message.ApproxBytes();
  const size_t estimate = approx < 65536 ? approx + 32 : approx + 256;
  if (output->capacity() - output->size() < estimate) {
    output->reserve(output->size() + estimate);
  }
  std::uint8_t flags = 0;
  if (!message.node_fragments.empty()) {
    flags |= kMsgHasFragments;
  }
  if (!message.actions.empty()) {
    flags |= kMsgHasActions;
  }
  if (!message.headers.empty()) {
    flags |= kMsgHasHeaders;
  }
  AppendByte(output, kCompactWireVersion);
  AppendByte(output, flags);
  // Encode actions BEFORE fragments so any fresh action UUID is interned into
  // prefix_table_ before fragments in the same envelope reference "<uuid>#...".
  if (!message.actions.empty()) {
    AppendVarint(output, static_cast<std::uint64_t>(message.actions.size()));
    for (const data::ActionMessage& action : message.actions) {
      WriteActionMessage(action, output);
    }
  }
  if (!message.node_fragments.empty()) {
    AppendVarint(output,
                 static_cast<std::uint64_t>(message.node_fragments.size()));
    for (const data::NodeFragment& fragment : message.node_fragments) {
      WriteNodeFragment(fragment, output);
    }
  }
  if (!message.headers.empty()) {
    WriteByteMap(message.headers, output);
  }
  return absl::OkStatus();
}

absl::StatusOr<std::string> CompactWireEncoder::Encode(
    const data::WireMessage& message) {
  std::string encoded;
  // Reserve a tight initial estimate (most compact RPC frames are < 128 B).
  encoded.reserve(std::min<size_t>(message.ApproxBytes() + 16, 4096));
  ABSL_RETURN_IF_ERROR(EncodeInto(message, &encoded));
  return encoded;
}

// --- CompactWireDecoder::RingTable ---

absl::StatusOr<std::string_view> CompactWireDecoder::RingTable::Get(
    std::uint8_t slot) const {
  if (static_cast<std::uint16_t>(slot) >= count_) {
    return absl::InvalidArgumentError(
        absl::StrCat("Compact wire dictionary index out of range: ", slot));
  }
  return entries_[slot];
}

void CompactWireDecoder::RingTable::Insert(std::string_view value) {
  const std::uint8_t slot = next_slot_;
  next_slot_ = static_cast<std::uint8_t>(
      (static_cast<unsigned int>(next_slot_) + 1U) & 0xFFU);
  if (count_ < kCompactDictionaryCapacity) {
    ++count_;
  }
  entries_[slot].assign(value.data(), value.size());
}

void CompactWireDecoder::RingTable::Reset() {
  for (std::string& entry : entries_) {
    entry.clear();
  }
  next_slot_ = 0;
  count_ = 0;
}

// --- CompactWireDecoder ---

void CompactWireDecoder::Reset() {
  prefix_table_.Reset();
  string_table_.Reset();
}

absl::StatusOr<std::string> CompactWireDecoder::ReadInternedString(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t tag, ReadByte(bytes, pos));
  if (tag == kStrEmpty) {
    return std::string();
  }
  if (tag >= kStrStaticBase && tag <= kStrStaticMax) {
    const size_t index = static_cast<size_t>(tag - kStrStaticBase);
    if (index >= kStaticStrings.size()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Unknown static string code: ", tag));
    }
    return std::string(kStaticStrings[index]);
  }
  if (tag >= kStrDynInlineBase && tag <= kStrDynInlineMax) {
    const auto slot = static_cast<std::uint8_t>(tag - kStrDynInlineBase);
    ABSL_ASSIGN_OR_RETURN(const std::string_view entry,
                          string_table_.Get(slot));
    return std::string(entry);
  }
  if (tag == kStrDynExt) {
    ABSL_ASSIGN_OR_RETURN(const std::uint8_t slot, ReadByte(bytes, pos));
    ABSL_ASSIGN_OR_RETURN(const std::string_view entry,
                          string_table_.Get(slot));
    return std::string(entry);
  }
  if (tag == kStrLiteralIntern) {
    ABSL_ASSIGN_OR_RETURN(const std::string_view slice,
                          ReadLengthPrefixedSlice(bytes, pos));
    if (slice.size() > kMaxCompactInternedLength) {
      return absl::InvalidArgumentError(
          "Interned string exceeds maximum dictionary entry length");
    }
    string_table_.Insert(slice);
    return std::string(slice);
  }
  if (tag == kStrLiteralRaw) {
    ABSL_ASSIGN_OR_RETURN(const std::string_view slice,
                          ReadLengthPrefixedSlice(bytes, pos));
    return std::string(slice);
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Invalid compact string tag: ", tag));
}

absl::StatusOr<std::string> CompactWireDecoder::ReadPrefix(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t tag, ReadByte(bytes, pos));
  if (tag == kPrefixEmpty) {
    return std::string();
  }
  if (tag >= kPrefixDynInlineBase && tag <= kPrefixDynInlineMax) {
    const auto slot = static_cast<std::uint8_t>(tag - kPrefixDynInlineBase);
    ABSL_ASSIGN_OR_RETURN(const std::string_view entry,
                          prefix_table_.Get(slot));
    return std::string(entry);
  }
  if (tag == kPrefixDynExt) {
    ABSL_ASSIGN_OR_RETURN(const std::uint8_t slot, ReadByte(bytes, pos));
    ABSL_ASSIGN_OR_RETURN(const std::string_view entry,
                          prefix_table_.Get(slot));
    return std::string(entry);
  }
  if (tag == kPrefixLiteralIntern) {
    ABSL_ASSIGN_OR_RETURN(const std::string_view slice,
                          ReadLengthPrefixedSlice(bytes, pos));
    if (slice.size() > kMaxCompactInternedLength) {
      return absl::InvalidArgumentError(
          "Interned prefix exceeds maximum dictionary entry length");
    }
    prefix_table_.Insert(slice);
    return std::string(slice);
  }
  if (tag == kPrefixLiteralRaw) {
    ABSL_ASSIGN_OR_RETURN(const std::string_view slice,
                          ReadLengthPrefixedSlice(bytes, pos));
    return std::string(slice);
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Invalid compact prefix tag: ", tag));
}

absl::StatusOr<std::string> CompactWireDecoder::ReadStandaloneNodeId(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t mode, ReadByte(bytes, pos));
  if (mode == kNodeIdEmpty) {
    return std::string();
  }
  if (mode == kNodeIdSplit) {
    ABSL_ASSIGN_OR_RETURN(std::string prefix, ReadPrefix(bytes, pos));
    ABSL_ASSIGN_OR_RETURN(std::string suffix, ReadInternedString(bytes, pos));
    return absl::StrCat(prefix, "#", suffix);
  }
  if (mode == kNodeIdPlain) {
    return ReadInternedString(bytes, pos);
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Invalid compact node id mode: ", mode));
}

absl::StatusOr<data::ByteMap> CompactWireDecoder::ReadByteMap(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const size_t count, ReadBoundedCount(bytes, pos));
  data::ByteMap map;
  map.reserve(count);
  for (size_t index = 0; index < count; ++index) {
    ABSL_ASSIGN_OR_RETURN(std::string key, ReadInternedString(bytes, pos));
    ABSL_RETURN_IF_ERROR(data::ValidateName(key));
    ABSL_ASSIGN_OR_RETURN(const std::string_view value,
                          ReadLengthPrefixedSlice(bytes, pos));
    map.insert_or_assign(std::move(key), std::string(value));
  }
  return map;
}

absl::StatusOr<data::Chunk> CompactWireDecoder::ReadChunk(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t flags, ReadByte(bytes, pos));
  if ((flags & kChunkReservedMask) != 0) {
    return absl::InvalidArgumentError("Invalid reserved bits in Chunk flags");
  }
  if ((flags & kChunkHasMetadata) == 0 &&
      (flags &
       (kChunkHasMimetype | kChunkHasTimestamp | kChunkHasAttributes)) != 0) {
    return absl::InvalidArgumentError(
        "Chunk metadata sub-flags set without metadata presence flag");
  }
  data::Chunk chunk;
  if ((flags & kChunkHasMetadata) != 0) {
    data::ChunkMetadata metadata;
    if ((flags & kChunkHasMimetype) != 0) {
      ABSL_ASSIGN_OR_RETURN(metadata.mimetype, ReadInternedString(bytes, pos));
    }
    if ((flags & kChunkHasTimestamp) != 0) {
      ABSL_ASSIGN_OR_RETURN(const std::string_view raw_ts,
                            ReadBytesSlice(bytes, pos, sizeof(std::uint64_t)));
      const auto micros =
          static_cast<std::int64_t>(io::LoadBigEndian<std::uint64_t>(raw_ts));
      metadata.timestamp = absl::FromUnixMicros(micros);
    }
    if ((flags & kChunkHasAttributes) != 0) {
      ABSL_ASSIGN_OR_RETURN(metadata.attributes, ReadByteMap(bytes, pos));
    }
    chunk.metadata = std::move(metadata);
  }
  if ((flags & kChunkHasRef) != 0) {
    ABSL_ASSIGN_OR_RETURN(chunk.ref, ReadStandaloneNodeId(bytes, pos));
  }
  if ((flags & kChunkHasData) != 0) {
    ABSL_ASSIGN_OR_RETURN(const std::string_view payload,
                          ReadLengthPrefixedSlice(bytes, pos));
    chunk.data.assign(payload.data(), payload.size());
  }
  return chunk;
}

absl::StatusOr<data::StorageCredentials>
CompactWireDecoder::ReadStorageCredentials(std::string_view bytes,
                                           size_t* absl_nonnull pos) {
  data::StorageCredentials creds;
  ABSL_ASSIGN_OR_RETURN(creds.scheme, ReadInternedString(bytes, pos));
  ABSL_ASSIGN_OR_RETURN(const size_t count, ReadBoundedCount(bytes, pos));
  creds.fields.reserve(count);
  for (size_t index = 0; index < count; ++index) {
    ABSL_ASSIGN_OR_RETURN(std::string key, ReadInternedString(bytes, pos));
    ABSL_ASSIGN_OR_RETURN(const std::string_view value,
                          ReadLengthPrefixedSlice(bytes, pos));
    creds.fields.insert_or_assign(std::move(key), std::string(value));
  }
  return creds;
}

absl::StatusOr<data::StorageIdentity> CompactWireDecoder::ReadStorageIdentity(
    std::string_view bytes, size_t* absl_nonnull pos) {
  data::StorageIdentity storage;
  ABSL_ASSIGN_OR_RETURN(storage.id, ReadInternedString(bytes, pos));
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t flags, ReadByte(bytes, pos));
  if ((flags & kStorageReservedMask) != 0) {
    return absl::InvalidArgumentError(
        "Invalid reserved bits in StorageIdentity flags");
  }
  if ((flags & kStorageHasCredentials) != 0) {
    ABSL_ASSIGN_OR_RETURN(storage.credentials,
                          ReadStorageCredentials(bytes, pos));
  }
  if ((flags & kStorageHasServices) != 0) {
    ABSL_ASSIGN_OR_RETURN(const size_t count, ReadBoundedCount(bytes, pos));
    storage.services.reserve(count);
    for (size_t index = 0; index < count; ++index) {
      data::StorageService service;
      ABSL_ASSIGN_OR_RETURN(service.role, ReadInternedString(bytes, pos));
      ABSL_ASSIGN_OR_RETURN(const std::string_view endpoint,
                            ReadLengthPrefixedSlice(bytes, pos));
      service.endpoint.assign(endpoint.data(), endpoint.size());
      ABSL_ASSIGN_OR_RETURN(const std::uint8_t has_creds, ReadByte(bytes, pos));
      if (has_creds > 1) {
        return absl::InvalidArgumentError(
            "Invalid credentials flag in StorageService");
      }
      if (has_creds == 1) {
        ABSL_ASSIGN_OR_RETURN(service.credentials,
                              ReadStorageCredentials(bytes, pos));
      }
      storage.services.push_back(std::move(service));
    }
  }
  return storage;
}

absl::StatusOr<data::NodeRef> CompactWireDecoder::ReadNodeRef(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t flags, ReadByte(bytes, pos));
  if ((flags & kNodeRefReservedMask) != 0) {
    return absl::InvalidArgumentError("Invalid reserved bits in NodeRef flags");
  }
  data::NodeRef ref;
  ABSL_ASSIGN_OR_RETURN(ref.id, ReadStandaloneNodeId(bytes, pos));
  if ((flags & kNodeRefHasOffset) != 0) {
    ABSL_ASSIGN_OR_RETURN(const std::uint64_t offset, ReadVarint(bytes, pos));
    if (offset > std::numeric_limits<std::uint32_t>::max()) {
      return absl::OutOfRangeError("NodeRef.offset exceeds uint32");
    }
    ref.offset = static_cast<std::uint32_t>(offset);
  }
  if ((flags & kNodeRefHasLength) != 0) {
    ABSL_ASSIGN_OR_RETURN(const std::uint64_t length, ReadVarint(bytes, pos));
    ref.length = length;
  }
  if ((flags & kNodeRefHasStorage) != 0) {
    ABSL_ASSIGN_OR_RETURN(ref.storage, ReadStorageIdentity(bytes, pos));
  }
  return ref;
}

absl::StatusOr<data::NodeFragment> CompactWireDecoder::ReadNodeFragment(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t flags, ReadByte(bytes, pos));
  if ((flags & kFragReservedMask) != 0) {
    return absl::InvalidArgumentError(
        "Invalid reserved bits in NodeFragment flags");
  }
  const auto id_mode = static_cast<std::uint8_t>(flags & kFragIdModeMask);
  const bool is_node_ref = (flags & kFragIsNodeRef) != 0;
  const auto seq_mode =
      static_cast<std::uint8_t>((flags >> kFragSeqShift) & kFragSeqMask);
  const bool continued = (flags & kFragContinued) != 0;

  data::NodeFragment fragment;
  fragment.continued = continued;
  if (id_mode == kNodeIdSplit) {
    ABSL_ASSIGN_OR_RETURN(std::string prefix, ReadPrefix(bytes, pos));
    ABSL_ASSIGN_OR_RETURN(std::string suffix, ReadInternedString(bytes, pos));
    fragment.id = absl::StrCat(prefix, "#", suffix);
  } else if (id_mode == kNodeIdPlain) {
    ABSL_ASSIGN_OR_RETURN(fragment.id, ReadInternedString(bytes, pos));
  } else if (id_mode != kNodeIdEmpty) {
    return absl::InvalidArgumentError("Invalid NodeFragment id_mode");
  }

  if (seq_mode == kFragSeqZero) {
    fragment.seq = 0;
  } else if (seq_mode == kFragSeqVarint) {
    ABSL_ASSIGN_OR_RETURN(const std::uint64_t seq, ReadVarint(bytes, pos));
    if (seq > std::numeric_limits<std::uint32_t>::max()) {
      return absl::OutOfRangeError("NodeFragment.seq exceeds uint32");
    }
    fragment.seq = static_cast<std::uint32_t>(seq);
  } else if (seq_mode != kFragSeqNone) {
    return absl::InvalidArgumentError("Invalid NodeFragment seq_mode");
  }

  if (is_node_ref) {
    ABSL_ASSIGN_OR_RETURN(data::NodeRef ref, ReadNodeRef(bytes, pos));
    fragment.data = std::move(ref);
  } else {
    ABSL_ASSIGN_OR_RETURN(data::Chunk chunk, ReadChunk(bytes, pos));
    fragment.data = std::move(chunk);
  }
  return fragment;
}

absl::StatusOr<data::ActionMessage> CompactWireDecoder::ReadActionMessage(
    std::string_view bytes, size_t* absl_nonnull pos) {
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t flags, ReadByte(bytes, pos));
  if ((flags & kActionReservedMask) != 0) {
    return absl::InvalidArgumentError(
        "Invalid reserved bits in ActionMessage flags");
  }
  data::ActionMessage action;
  if ((flags & kActionHasId) != 0) {
    ABSL_ASSIGN_OR_RETURN(action.id, ReadPrefix(bytes, pos));
  }
  if ((flags & kActionHasName) != 0) {
    ABSL_ASSIGN_OR_RETURN(action.name, ReadInternedString(bytes, pos));
  }
  const auto read_ports = [&]() -> absl::StatusOr<std::vector<data::Port>> {
    ABSL_ASSIGN_OR_RETURN(const size_t count, ReadBoundedCount(bytes, pos));
    std::vector<data::Port> ports;
    ports.reserve(count);
    for (size_t index = 0; index < count; ++index) {
      ABSL_ASSIGN_OR_RETURN(const std::uint8_t mode, ReadByte(bytes, pos));
      data::Port port;
      if (mode == kPortImplicitActionId) {
        if (action.id.empty()) {
          return absl::InvalidArgumentError(
              "Implicit port id requires non-empty ActionMessage.id");
        }
        ABSL_ASSIGN_OR_RETURN(port.name, ReadInternedString(bytes, pos));
        port.id = absl::StrCat(action.id, "#", port.name);
      } else if (mode == kPortExplicitId) {
        ABSL_ASSIGN_OR_RETURN(port.name, ReadInternedString(bytes, pos));
        ABSL_ASSIGN_OR_RETURN(port.id, ReadStandaloneNodeId(bytes, pos));
      } else {
        return absl::InvalidArgumentError(
            absl::StrCat("Invalid compact port mode: ", mode));
      }
      ports.push_back(std::move(port));
    }
    return ports;
  };
  if ((flags & kActionHasInputs) != 0) {
    ABSL_ASSIGN_OR_RETURN(action.inputs, read_ports());
  }
  if ((flags & kActionHasOutputs) != 0) {
    ABSL_ASSIGN_OR_RETURN(action.outputs, read_ports());
  }
  if ((flags & kActionHasHeaders) != 0) {
    ABSL_ASSIGN_OR_RETURN(action.headers, ReadByteMap(bytes, pos));
  }
  return action;
}

absl::StatusOr<data::WireMessage> CompactWireDecoder::Decode(
    std::string_view bytes) {
  size_t pos = 0;
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t version, ReadByte(bytes, &pos));
  if (version != kCompactWireVersion) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported compact wire version: ", version));
  }
  ABSL_ASSIGN_OR_RETURN(const std::uint8_t flags, ReadByte(bytes, &pos));
  if ((flags & kMsgReservedMask) != 0) {
    return absl::InvalidArgumentError(
        "Invalid reserved bits in compact WireMessage flags");
  }
  data::WireMessage message;
  if ((flags & kMsgHasActions) != 0) {
    ABSL_ASSIGN_OR_RETURN(const size_t count, ReadBoundedCount(bytes, &pos));
    message.actions.reserve(count);
    for (size_t index = 0; index < count; ++index) {
      ABSL_ASSIGN_OR_RETURN(data::ActionMessage action,
                            ReadActionMessage(bytes, &pos));
      message.actions.push_back(std::move(action));
    }
  }
  if ((flags & kMsgHasFragments) != 0) {
    ABSL_ASSIGN_OR_RETURN(const size_t count, ReadBoundedCount(bytes, &pos));
    message.node_fragments.reserve(count);
    for (size_t index = 0; index < count; ++index) {
      ABSL_ASSIGN_OR_RETURN(data::NodeFragment fragment,
                            ReadNodeFragment(bytes, &pos));
      message.node_fragments.push_back(std::move(fragment));
    }
  }
  if ((flags & kMsgHasHeaders) != 0) {
    ABSL_ASSIGN_OR_RETURN(message.headers, ReadByteMap(bytes, &pos));
  }
  if (pos != bytes.size()) {
    return absl::InvalidArgumentError(
        "Trailing unread bytes in compact wire frame");
  }
  ABSL_RETURN_IF_ERROR(message.Validate());
  return message;
}

}  // namespace a11::net
