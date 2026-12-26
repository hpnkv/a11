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

#include "a11/data/msgpack.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/functional/function_ref.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/cord.h>
#include <absl/strings/str_cat.h>
#include <nlohmann/json.hpp>

#include "a11/io/bytes.h"
#include "a11/json_codec.h"
#include "a11/status.h"

namespace a11::data {
namespace {

constexpr int kMaxNesting = 256;

absl::Status Need(size_t position, size_t count, size_t total) {
  if (position > total || count > total - position) {
    return absl::InvalidArgumentError("Truncated MessagePack data");
  }
  return absl::OkStatus();
}

absl::StatusOr<std::uint64_t> ReadUnsigned(std::string_view bytes,
                                           size_t* absl_nonnull position,
                                           size_t width) {
  ABSL_RETURN_IF_ERROR(Need(*position, width, bytes.size()));
  const std::string_view slice = bytes.substr(*position, width);
  std::uint64_t result = 0;
  switch (width) {
    case 1:
      result = static_cast<unsigned char>(slice[0]);
      break;
    case 2:
      result = io::LoadBigEndian<std::uint16_t>(slice);
      break;
    case 4:
      result = io::LoadBigEndian<std::uint32_t>(slice);
      break;
    case 8:
      result = io::LoadBigEndian<std::uint64_t>(slice);
      break;
    default:
      return absl::InternalError("Unsupported MessagePack integer width");
  }
  *position += width;
  return result;
}

absl::Status SkipValue(std::string_view bytes, size_t* position, int depth) {
  if (depth > kMaxNesting) {
    return absl::ResourceExhaustedError("MessagePack nesting is too deep");
  }
  ABSL_RETURN_IF_ERROR(Need(*position, 1, bytes.size()));
  const auto marker = static_cast<std::uint8_t>(bytes[(*position)++]);

  if (marker <= 0x7f || marker >= 0xe0 || marker == 0xc0 || marker == 0xc2 ||
      marker == 0xc3) {
    return absl::OkStatus();
  }
  if ((marker & 0xe0U) == 0xa0U) {
    const size_t length = marker & 0x1fU;
    const absl::Status status = Need(*position, length, bytes.size());
    if (status.ok()) {
      *position += length;
    }
    return status;
  }
  if ((marker & 0xf0U) == 0x90U || (marker & 0xf0U) == 0x80U) {
    const bool is_map = (marker & 0xf0U) == 0x80U;
    std::uint64_t count = marker & 0x0fU;
    if (is_map) {
      count *= 2;
    }
    for (std::uint64_t index = 0; index < count; ++index) {
      ABSL_RETURN_IF_ERROR(SkipValue(bytes, position, depth + 1));
    }
    return absl::OkStatus();
  }

  size_t fixed_width = 0;
  switch (marker) {
    case 0xc4:
    case 0xd9:
      fixed_width = 1;
      break;
    case 0xc5:
    case 0xda:
      fixed_width = 2;
      break;
    case 0xc6:
    case 0xdb:
      fixed_width = 4;
      break;
    case 0xca:
      fixed_width = 4;
      break;
    case 0xcb:
      fixed_width = 8;
      break;
    case 0xcc:
    case 0xd0:
      fixed_width = 1;
      break;
    case 0xcd:
    case 0xd1:
      fixed_width = 2;
      break;
    case 0xce:
    case 0xd2:
      fixed_width = 4;
      break;
    case 0xcf:
    case 0xd3:
      fixed_width = 8;
      break;
    case 0xd4:
      fixed_width = 2;  // one-byte payload plus extension type
      break;
    case 0xd5:
      fixed_width = 3;
      break;
    case 0xd6:
      fixed_width = 5;
      break;
    case 0xd7:
      fixed_width = 9;
      break;
    case 0xd8:
      fixed_width = 17;
      break;
    default:
      break;
  }
  if (fixed_width != 0) {
    const absl::Status status = Need(*position, fixed_width, bytes.size());
    if (status.ok()) {
      *position += fixed_width;
    }
    return status;
  }

  if (marker == 0xdc || marker == 0xdd || marker == 0xde || marker == 0xdf) {
    const size_t width = (marker == 0xdc || marker == 0xde) ? 2 : 4;
    ABSL_ASSIGN_OR_RETURN(std::uint64_t count,
                          ReadUnsigned(bytes, position, width));
    const bool is_map = marker == 0xde || marker == 0xdf;
    if (is_map) {
      if (count > std::numeric_limits<std::uint64_t>::max() / 2) {
        return absl::ResourceExhaustedError("MessagePack map is too large");
      }
      count *= 2;
    }
    for (std::uint64_t index = 0; index < count; ++index) {
      ABSL_RETURN_IF_ERROR(SkipValue(bytes, position, depth + 1));
    }
    return absl::OkStatus();
  }

  if (marker == 0xc7 || marker == 0xc8 || marker == 0xc9) {
    const size_t width = marker == 0xc7 ? 1 : marker == 0xc8 ? 2 : 4;
    ABSL_ASSIGN_OR_RETURN(std::uint64_t length,
                          ReadUnsigned(bytes, position, width));
    if (length > std::numeric_limits<size_t>::max() - 1) {
      return absl::ResourceExhaustedError("MessagePack extension is too large");
    }
    const absl::Status status =
        Need(*position, static_cast<size_t>(length) + 1, bytes.size());
    if (status.ok()) {
      *position += static_cast<size_t>(length) + 1;
    }
    return status;
  }

  if (marker == 0xc4 || marker == 0xc5 || marker == 0xc6 || marker == 0xd9 ||
      marker == 0xda || marker == 0xdb) {
    // Handled above through a length field, not a fixed payload width.
    return absl::InternalError("Unreachable MessagePack length marker");
  }

  return absl::InvalidArgumentError(
      absl::StrCat("Unsupported MessagePack marker: ", marker));
}

// Length-prefixed binary and string markers need payload-aware handling. This
// wrapper handles them before delegating the remaining marker classes.
absl::Status ScanValue(std::string_view bytes, size_t* position, int depth) {
  ABSL_RETURN_IF_ERROR(Need(*position, 1, bytes.size()));
  const auto marker = static_cast<std::uint8_t>(bytes[*position]);
  if (marker == 0xc4 || marker == 0xc5 || marker == 0xc6 || marker == 0xd9 ||
      marker == 0xda || marker == 0xdb) {
    ++*position;
    const size_t width = (marker == 0xc4 || marker == 0xd9)   ? 1
                         : (marker == 0xc5 || marker == 0xda) ? 2
                                                              : 4;
    ABSL_ASSIGN_OR_RETURN(std::uint64_t length,
                          ReadUnsigned(bytes, position, width));
    if (length > std::numeric_limits<size_t>::max()) {
      return absl::ResourceExhaustedError("MessagePack value is too large");
    }
    const absl::Status status =
        Need(*position, static_cast<size_t>(length), bytes.size());
    if (status.ok()) {
      *position += static_cast<size_t>(length);
    }
    return status;
  }

  // SkipValue recursively calls itself, so recursively encountered length
  // markers must also route through ScanValue. The array/map implementation is
  // duplicated here to preserve that routing.
  if ((marker & 0xf0U) == 0x90U || (marker & 0xf0U) == 0x80U ||
      marker == 0xdc || marker == 0xdd || marker == 0xde || marker == 0xdf) {
    if (depth > kMaxNesting) {
      return absl::ResourceExhaustedError("MessagePack nesting is too deep");
    }
    ++*position;
    std::uint64_t count = 0;
    bool is_map = false;
    if ((marker & 0xf0U) == 0x90U || (marker & 0xf0U) == 0x80U) {
      count = marker & 0x0fU;
      is_map = (marker & 0xf0U) == 0x80U;
    } else {
      const size_t width = (marker == 0xdc || marker == 0xde) ? 2 : 4;
      ABSL_ASSIGN_OR_RETURN(std::uint64_t parsed,
                            ReadUnsigned(bytes, position, width));
      count = parsed;
      is_map = marker == 0xde || marker == 0xdf;
    }
    if (is_map) {
      if (count > std::numeric_limits<std::uint64_t>::max() / 2) {
        return absl::ResourceExhaustedError("MessagePack map is too large");
      }
      count *= 2;
    }
    for (std::uint64_t index = 0; index < count; ++index) {
      ABSL_RETURN_IF_ERROR(ScanValue(bytes, position, depth + 1));
    }
    return absl::OkStatus();
  }
  return SkipValue(bytes, position, depth);
}

// Append @p value big-endian, which is the byte order MessagePack uses for
// every multi-byte length and integer.
template <typename T>
void AppendBigEndian(std::string* absl_nonnull out, T value) {
  static_assert(std::is_unsigned_v<T>);
  io::AppendBigEndian(*out, value);
}

void AppendByte(std::string* absl_nonnull out, std::uint8_t byte) {
  out->push_back(static_cast<char>(byte));
}

// Encode buffers, reused per thread.
constexpr size_t kMaxPooledBuffers = 8;
// A buffer that grew to hold one large message is not worth keeping alive for
// the rest of the thread's life; the pool exists for the steady stream of small
// ones.
constexpr size_t kMaxPooledCapacity = 1U << 20U;

std::vector<std::string>& ScratchPool() {
  static thread_local std::vector<std::string> pool;
  return pool;
}

// Borrows an encode buffer for a scope, returning it to the pool with its
// capacity intact.
class ScratchBytes {
 public:
  ScratchBytes() {
    std::vector<std::string>& pool = ScratchPool();
    if (!pool.empty()) {
      bytes_ = std::move(pool.back());
      pool.pop_back();
      bytes_.clear();
    }
  }

  ~ScratchBytes() {
    bytes_.clear();
    std::vector<std::string>& pool = ScratchPool();
    if (pool.size() < kMaxPooledBuffers &&
        bytes_.capacity() <= kMaxPooledCapacity) {
      pool.push_back(std::move(bytes_));
    }
  }

  ScratchBytes(const ScratchBytes&) = delete;
  ScratchBytes& operator=(const ScratchBytes&) = delete;

  std::string& get() { return bytes_; }

 private:
  std::string bytes_;
};

}  // namespace

absl::Status MsgpackWriter::Pack(const nlohmann::json& value) {
  ABSL_ASSIGN_OR_RETURN(const std::string encoded,
                        PackMsgpack(value, "a value"));
  if (!Reserve(encoded.size())) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  bytes_->append(encoded);
  return absl::OkStatus();
}

bool MsgpackWriter::Reserve(size_t extra) {
  if (extra > bytes_->max_size() - bytes_->size()) {
    return false;
  }
  if (bytes_->capacity() - bytes_->size() < extra) {
    bytes_->reserve(bytes_->size() + extra);
  }
  return true;
}

void MsgpackWriter::PackNil() {
  AppendByte(bytes_, 0xc0U);
}

void MsgpackWriter::PackBool(bool value) {
  AppendByte(bytes_, value ? 0xc3U : 0xc2U);
}

void MsgpackWriter::PackUint(std::uint64_t value) {
  if (value < 128U) {  // positive fixint
    AppendByte(bytes_, static_cast<std::uint8_t>(value));
  } else if (value <= std::numeric_limits<std::uint8_t>::max()) {
    AppendByte(bytes_, 0xccU);
    AppendByte(bytes_, static_cast<std::uint8_t>(value));
  } else if (value <= std::numeric_limits<std::uint16_t>::max()) {
    AppendByte(bytes_, 0xcdU);
    AppendBigEndian(bytes_, static_cast<std::uint16_t>(value));
  } else if (value <= std::numeric_limits<std::uint32_t>::max()) {
    AppendByte(bytes_, 0xceU);
    AppendBigEndian(bytes_, static_cast<std::uint32_t>(value));
  } else {
    AppendByte(bytes_, 0xcfU);
    AppendBigEndian(bytes_, value);
  }
}

void MsgpackWriter::PackInt(std::int64_t value) {
  // MessagePack does not distinguish non-negative signed integers from unsigned
  // integers. Use nlohmann's unsigned encoding to keep the bytes identical.
  if (value >= 0) {
    PackUint(static_cast<std::uint64_t>(value));
    return;
  }
  if (value >= -32) {  // negative fixint
    AppendByte(bytes_, static_cast<std::uint8_t>(value));
  } else if (value >= std::numeric_limits<std::int8_t>::min()) {
    AppendByte(bytes_, 0xd0U);
    AppendByte(bytes_, static_cast<std::uint8_t>(value));
  } else if (value >= std::numeric_limits<std::int16_t>::min()) {
    AppendByte(bytes_, 0xd1U);
    AppendBigEndian(bytes_, static_cast<std::uint16_t>(value));
  } else if (value >= std::numeric_limits<std::int32_t>::min()) {
    AppendByte(bytes_, 0xd2U);
    AppendBigEndian(bytes_, static_cast<std::uint32_t>(value));
  } else {
    AppendByte(bytes_, 0xd3U);
    AppendBigEndian(bytes_, static_cast<std::uint64_t>(value));
  }
}

absl::Status MsgpackWriter::PackString(std::string_view value) {
  if (value.size() > std::numeric_limits<std::uint32_t>::max()) {
    return absl::OutOfRangeError("MessagePack string is too large");
  }
  char header[5];
  size_t header_size = 0;
  if (value.size() < 32U) {  // fixstr
    header[0] = static_cast<char>(0xa0U | value.size());
    header_size = 1;
  } else if (value.size() <= std::numeric_limits<std::uint8_t>::max()) {
    header[0] = static_cast<char>(0xd9U);
    header[1] = static_cast<char>(value.size());
    header_size = 2;
  } else if (value.size() <= std::numeric_limits<std::uint16_t>::max()) {
    header[0] = static_cast<char>(0xdaU);
    io::StoreBigEndian(std::span<char>(header + 1, 2),
                       static_cast<std::uint16_t>(value.size()));
    header_size = 3;
  } else {
    header[0] = static_cast<char>(0xdbU);
    io::StoreBigEndian(std::span<char>(header + 1, 4),
                       static_cast<std::uint32_t>(value.size()));
    header_size = 5;
  }
  if (!io::AppendPrefixed(*bytes_, std::string_view(header, header_size),
                          value)) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  return absl::OkStatus();
}

absl::Status MsgpackWriter::PackBinary(std::string_view value) {
  if (value.size() > std::numeric_limits<std::uint32_t>::max()) {
    return absl::OutOfRangeError("MessagePack binary is too large");
  }
  char header[5];
  size_t header_size = 0;
  if (value.size() <= std::numeric_limits<std::uint8_t>::max()) {
    header[0] = static_cast<char>(0xc4U);
    header[1] = static_cast<char>(value.size());
    header_size = 2;
  } else if (value.size() <= std::numeric_limits<std::uint16_t>::max()) {
    header[0] = static_cast<char>(0xc5U);
    io::StoreBigEndian(std::span<char>(header + 1, 2),
                       static_cast<std::uint16_t>(value.size()));
    header_size = 3;
  } else {
    header[0] = static_cast<char>(0xc6U);
    io::StoreBigEndian(std::span<char>(header + 1, 4),
                       static_cast<std::uint32_t>(value.size()));
    header_size = 5;
  }
  if (!io::AppendPrefixed(*bytes_, std::string_view(header, header_size),
                          value)) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  return absl::OkStatus();
}

absl::Status MsgpackWriter::PackArrayHeader(size_t length) {
  if (length > std::numeric_limits<std::uint32_t>::max()) {
    return absl::OutOfRangeError("MessagePack array is too large");
  }
  const size_t header_size = ArrayHeaderSize(length);
  if (!Reserve(header_size)) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  if (length < 16U) {  // fixarray
    AppendByte(bytes_, static_cast<std::uint8_t>(0x90U | length));
  } else if (length <= std::numeric_limits<std::uint16_t>::max()) {
    AppendByte(bytes_, 0xdcU);
    AppendBigEndian(bytes_, static_cast<std::uint16_t>(length));
  } else {
    AppendByte(bytes_, 0xddU);
    AppendBigEndian(bytes_, static_cast<std::uint32_t>(length));
  }
  return absl::OkStatus();
}

absl::Status MsgpackWriter::PackMapHeader(size_t length) {
  if (length > std::numeric_limits<std::uint32_t>::max()) {
    return absl::OutOfRangeError("MessagePack map is too large");
  }
  const size_t header_size = MapHeaderSize(length);
  if (!Reserve(header_size)) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  if (length < 16U) {  // fixmap
    AppendByte(bytes_, static_cast<std::uint8_t>(0x80U | length));
  } else if (length <= std::numeric_limits<std::uint16_t>::max()) {
    AppendByte(bytes_, 0xdeU);
    AppendBigEndian(bytes_, static_cast<std::uint16_t>(length));
  } else {
    AppendByte(bytes_, 0xdfU);
    AppendBigEndian(bytes_, static_cast<std::uint32_t>(length));
  }
  return absl::OkStatus();
}

absl::Status MsgpackWriter::PackBinaryHeader(size_t size) {
  if (size > std::numeric_limits<std::uint32_t>::max()) {
    return absl::OutOfRangeError("MessagePack binary is too large");
  }
  const size_t header_size = BinaryHeaderSize(size);
  if (!Reserve(header_size)) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  if (size <= std::numeric_limits<std::uint8_t>::max()) {
    AppendByte(bytes_, 0xc4U);
    AppendByte(bytes_, static_cast<std::uint8_t>(size));
  } else if (size <= std::numeric_limits<std::uint16_t>::max()) {
    AppendByte(bytes_, 0xc5U);
    AppendBigEndian(bytes_, static_cast<std::uint16_t>(size));
  } else {
    AppendByte(bytes_, 0xc6U);
    AppendBigEndian(bytes_, static_cast<std::uint32_t>(size));
  }
  return absl::OkStatus();
}

absl::Status MsgpackWriter::PackRecord(
    absl::FunctionRef<absl::Status(MsgpackWriter* absl_nonnull)> encode) {
  ScratchBytes scratch;
  A11_CREATE_OR_RETURN(auto child, MsgpackWriter::Create(&scratch.get()));
  ABSL_RETURN_IF_ERROR(encode(&*child));
  return PackBinary(scratch.get());
}

absl::Status MsgpackWriter::PackRecordWithSize(
    size_t record_size,
    absl::FunctionRef<absl::Status(MsgpackWriter* absl_nonnull)> encode) {
  if (record_size > std::numeric_limits<std::uint32_t>::max()) {
    return absl::OutOfRangeError("MessagePack binary is too large");
  }
  const size_t header_size = BinaryHeaderSize(record_size);
  if (record_size > bytes_->max_size() - header_size ||
      !Reserve(header_size + record_size)) {
    return absl::OutOfRangeError("MessagePack record is too large");
  }
  const size_t checkpoint = bytes_->size();
  ABSL_RETURN_IF_ERROR(PackBinaryHeader(record_size));
  const size_t payload_start = bytes_->size();
  absl::Status status = encode(this);
  if (!status.ok()) {
    bytes_->resize(checkpoint);
    return status;
  }
  const size_t written = bytes_->size() - payload_start;
  if (written != record_size) {
    bytes_->resize(checkpoint);
    return absl::InternalError(absl::StrCat("MessagePack nested record wrote ",
                                            written, " bytes, expected ",
                                            record_size));
  }
  return absl::OkStatus();
}

absl::StatusOr<nlohmann::json> MsgpackReader::Read() {
  const size_t begin = position_;
  absl::Status status = ScanValue(bytes_, &position_, 0);
  if (!status.ok()) {
    position_ = begin;
    return status;
  }
  absl::StatusOr<nlohmann::json> value = UnpackMsgpack(
      std::string_view(bytes_).substr(begin, position_ - begin), "a value");
  if (!value.ok()) {
    position_ = begin;
    return value.status();
  }
  return value;
}

absl::StatusOr<std::string_view> MsgpackReader::ReadStringView() {
  const size_t begin = position_;
  ABSL_RETURN_IF_ERROR(Need(position_, 1, bytes_.size()));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  std::uint64_t length = 0;
  if ((marker & 0xe0U) == 0xa0U) {  // fixstr
    ++position_;
    length = marker & 0x1fU;
  } else if (marker == 0xd9U || marker == 0xdaU || marker == 0xdbU) {
    ++position_;
    const size_t width = marker == 0xd9U ? 1 : (marker == 0xdaU ? 2 : 4);
    absl::StatusOr<std::uint64_t> parsed =
        ReadUnsigned(bytes_, &position_, width);
    if (!parsed.ok()) {
      position_ = begin;
      return parsed.status();
    }
    length = *parsed;
  } else {
    position_ = begin;
    return absl::InvalidArgumentError(
        "Expected a MessagePack string at this field");
  }
  if (length > std::numeric_limits<size_t>::max()) {
    position_ = begin;
    return absl::ResourceExhaustedError("MessagePack string is too large");
  }
  const auto size = static_cast<size_t>(length);
  absl::Status available = Need(position_, size, bytes_.size());
  if (!available.ok()) {
    position_ = begin;
    return available;
  }
  const std::string_view view = bytes_.substr(position_, size);
  position_ += size;
  return view;
}

absl::StatusOr<std::uint64_t> MsgpackReader::ReadUint() {
  const size_t begin = position_;
  ABSL_RETURN_IF_ERROR(Need(position_, 1, bytes_.size()));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  if (marker <= 0x7fU) {  // positive fixint
    ++position_;
    return static_cast<std::uint64_t>(marker);
  }
  if (marker >= 0xccU && marker <= 0xcfU) {
    ++position_;
    const size_t width = size_t{1} << (marker - 0xccU);
    absl::StatusOr<std::uint64_t> parsed =
        ReadUnsigned(bytes_, &position_, width);
    if (!parsed.ok()) {
      position_ = begin;
      return parsed.status();
    }
    return *parsed;
  }
  if (marker >= 0xd0U && marker <= 0xd3U) {
    ++position_;
    const size_t width = size_t{1} << (marker - 0xd0U);
    absl::StatusOr<std::uint64_t> parsed =
        ReadUnsigned(bytes_, &position_, width);
    if (!parsed.ok()) {
      position_ = begin;
      return parsed.status();
    }
    std::int64_t signed_value = 0;
    if (marker == 0xd0U) {
      signed_value =
          static_cast<std::int8_t>(static_cast<std::uint8_t>(*parsed));
    } else if (marker == 0xd1U) {
      signed_value =
          static_cast<std::int16_t>(static_cast<std::uint16_t>(*parsed));
    } else if (marker == 0xd2U) {
      signed_value =
          static_cast<std::int32_t>(static_cast<std::uint32_t>(*parsed));
    } else {
      signed_value = static_cast<std::int64_t>(*parsed);
    }
    if (signed_value < 0) {
      position_ = begin;
      return absl::InvalidArgumentError(
          "Expected a non-negative MessagePack integer at this field");
    }
    return static_cast<std::uint64_t>(signed_value);
  }
  position_ = begin;
  return absl::InvalidArgumentError(
      "Expected a non-negative MessagePack integer at this field");
}

absl::StatusOr<std::int64_t> MsgpackReader::ReadInt() {
  const size_t begin = position_;
  ABSL_RETURN_IF_ERROR(Need(position_, 1, bytes_.size()));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  if (marker <= 0x7fU) {  // positive fixint
    ++position_;
    return static_cast<std::int64_t>(marker);
  }
  if (marker >= 0xe0U) {  // negative fixint
    ++position_;
    return static_cast<std::int64_t>(static_cast<std::int8_t>(marker));
  }
  if (marker >= 0xccU && marker <= 0xcfU) {
    ++position_;
    const size_t width = size_t{1} << (marker - 0xccU);
    absl::StatusOr<std::uint64_t> parsed =
        ReadUnsigned(bytes_, &position_, width);
    if (!parsed.ok()) {
      position_ = begin;
      return parsed.status();
    }
    if (*parsed >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      position_ = begin;
      return absl::OutOfRangeError("MessagePack integer exceeds int64");
    }
    return static_cast<std::int64_t>(*parsed);
  }
  if (marker >= 0xd0U && marker <= 0xd3U) {
    ++position_;
    const size_t width = size_t{1} << (marker - 0xd0U);
    absl::StatusOr<std::uint64_t> parsed =
        ReadUnsigned(bytes_, &position_, width);
    if (!parsed.ok()) {
      position_ = begin;
      return parsed.status();
    }
    if (marker == 0xd0U) {
      return static_cast<std::int64_t>(
          static_cast<std::int8_t>(static_cast<std::uint8_t>(*parsed)));
    }
    if (marker == 0xd1U) {
      return static_cast<std::int64_t>(
          static_cast<std::int16_t>(static_cast<std::uint16_t>(*parsed)));
    }
    if (marker == 0xd2U) {
      return static_cast<std::int64_t>(
          static_cast<std::int32_t>(static_cast<std::uint32_t>(*parsed)));
    }
    return static_cast<std::int64_t>(*parsed);
  }
  position_ = begin;
  return absl::InvalidArgumentError(
      "Expected a MessagePack integer at this field");
}

absl::StatusOr<bool> MsgpackReader::ReadBool() {
  ABSL_RETURN_IF_ERROR(Need(position_, 1, bytes_.size()));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  if (marker == 0xc2U) {
    ++position_;
    return false;
  }
  if (marker == 0xc3U) {
    ++position_;
    return true;
  }
  return absl::InvalidArgumentError(
      "Expected a MessagePack boolean at this field");
}

bool MsgpackReader::TryReadNil() {
  if (position_ < bytes_.size() &&
      static_cast<std::uint8_t>(bytes_[position_]) == 0xc0U) {
    ++position_;
    return true;
  }
  return false;
}

absl::StatusOr<std::string_view> MsgpackReader::ReadBinaryView() {
  const size_t begin = position_;
  ABSL_RETURN_IF_ERROR(Need(position_, 1, bytes_.size()));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  if (marker != 0xc4 && marker != 0xc5 && marker != 0xc6) {
    position_ = begin;
    return absl::InvalidArgumentError(
        "Expected MessagePack binary data at this field");
  }
  ++position_;
  const size_t width = marker == 0xc4 ? 1 : (marker == 0xc5 ? 2 : 4);
  absl::StatusOr<std::uint64_t> length =
      ReadUnsigned(bytes_, &position_, width);
  if (!length.ok()) {
    position_ = begin;
    return length.status();
  }
  if (*length > std::numeric_limits<size_t>::max()) {
    position_ = begin;
    return absl::ResourceExhaustedError("MessagePack binary is too large");
  }
  const auto size = static_cast<size_t>(*length);
  absl::Status available = Need(position_, size, bytes_.size());
  if (!available.ok()) {
    position_ = begin;
    return available;
  }
  const std::string_view view = bytes_.substr(position_, size);
  position_ += size;
  return view;
}

absl::StatusOr<size_t> MsgpackReader::ReadArrayLength() {
  const size_t begin = position_;
  ABSL_RETURN_IF_ERROR(Need(position_, 1, bytes_.size()));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  std::uint64_t count = 0;
  if ((marker & 0xf0U) == 0x90U) {
    ++position_;
    count = marker & 0x0fU;
  } else if (marker == 0xdcU || marker == 0xddU) {
    ++position_;
    absl::StatusOr<std::uint64_t> parsed =
        ReadUnsigned(bytes_, &position_, marker == 0xdcU ? 2 : 4);
    if (!parsed.ok()) {
      position_ = begin;
      return parsed.status();
    }
    count = *parsed;
  } else {
    position_ = begin;
    return absl::InvalidArgumentError(
        "Expected a MessagePack array at this field");
  }
  if (count > std::numeric_limits<size_t>::max()) {
    position_ = begin;
    return absl::ResourceExhaustedError("MessagePack array is too large");
  }
  const auto size = static_cast<size_t>(count);
  if (size > bytes_.size() - position_) {
    position_ = begin;
    return absl::InvalidArgumentError("Truncated MessagePack data");
  }
  return size;
}

absl::StatusOr<size_t> MsgpackReader::ReadMapLength() {
  const size_t begin = position_;
  ABSL_RETURN_IF_ERROR(Need(position_, 1, bytes_.size()));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  std::uint64_t count = 0;
  if ((marker & 0xf0U) == 0x80U) {
    ++position_;
    count = marker & 0x0fU;
  } else if (marker == 0xdeU || marker == 0xdfU) {
    ++position_;
    absl::StatusOr<std::uint64_t> parsed =
        ReadUnsigned(bytes_, &position_, marker == 0xdeU ? 2 : 4);
    if (!parsed.ok()) {
      position_ = begin;
      return parsed.status();
    }
    count = *parsed;
  } else {
    position_ = begin;
    return absl::InvalidArgumentError(
        "Expected a MessagePack map at this field");
  }
  if (count > std::numeric_limits<size_t>::max()) {
    position_ = begin;
    return absl::ResourceExhaustedError("MessagePack map is too large");
  }
  const auto size = static_cast<size_t>(count);
  if (size > (bytes_.size() - position_) / 2) {
    position_ = begin;
    return absl::InvalidArgumentError("Truncated MessagePack data");
  }
  return size;
}

absl::Status MsgpackReader::EnsureFullyConsumed() const {
  if (position_ != bytes_.size()) {
    return absl::InvalidArgumentError("Extra data after deserialization");
  }
  return absl::OkStatus();
}

nlohmann::json Binary(std::string_view bytes) {
  return nlohmann::json::binary(
      std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
}

absl::StatusOr<std::string> GetBinary(const nlohmann::json& value,
                                      std::string_view field_name) {
  if (!value.is_binary()) {
    return absl::InvalidArgumentError(
        absl::StrCat(field_name, " must be MessagePack binary data"));
  }
  const auto& bytes = value.get_binary();
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

absl::StatusOr<std::string> PackStatus(const absl::Status& status) {
  bool has_payloads = false;
  status.ForEachPayload([&has_payloads](std::string_view, const absl::Cord&) {
    has_payloads = true;
  });
  if (!has_payloads) {
    A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
    writer->PackInt(static_cast<std::int64_t>(status.code()));
    ABSL_RETURN_IF_ERROR(writer->PackString(status.message()));
    ABSL_RETURN_IF_ERROR(writer->PackArrayHeader(0));
    return writer->TakeBytes();
  }
  ABSL_ASSIGN_OR_RETURN(auto encoded, StatusToJson(status));
  A11_CREATE_OR_RETURN(auto writer, MsgpackWriter::Create());
  writer->PackInt(static_cast<std::int64_t>(status.code()));
  ABSL_RETURN_IF_ERROR(writer->PackString(status.message()));
  ABSL_RETURN_IF_ERROR(writer->Pack(encoded["details"]));
  return writer->TakeBytes();
}

absl::StatusOr<absl::Status> UnpackStatus(std::string_view bytes) {
  const auto fail = [](absl::Status error) {
    absl::StatusOr<absl::Status> result;
    result.AssignStatus(std::move(error));
    return result;
  };
  MsgpackReader reader(bytes);
  absl::StatusOr<std::int64_t> code = reader.ReadInt();
  if (!code.ok()) {
    if (absl::IsOutOfRange(code.status())) {
      return fail(absl::InvalidArgumentError(
          "MessagePack status code is not canonical"));
    }
    return fail(code.status());
  }
  absl::StatusOr<std::string_view> message = reader.ReadStringView();
  if (!message.ok()) {
    return fail(message.status());
  }
  if (*code < 0 || *code > 16) {
    return fail(
        absl::InvalidArgumentError("MessagePack status code is not canonical"));
  }
  if (reader.TryReadNil()) {
    absl::Status consumed = reader.EnsureFullyConsumed();
    if (!consumed.ok()) {
      return fail(std::move(consumed));
    }
    return absl::StatusOr<absl::Status>(
        std::in_place, static_cast<absl::StatusCode>(*code), *message);
  }
  absl::StatusOr<size_t> detail_count = reader.ReadArrayLength();
  if (!detail_count.ok()) {
    return fail(detail_count.status());
  }
  if (*detail_count == 0) {
    absl::Status consumed = reader.EnsureFullyConsumed();
    if (!consumed.ok()) {
      return fail(std::move(consumed));
    }
    return absl::StatusOr<absl::Status>(
        std::in_place, static_cast<absl::StatusCode>(*code), *message);
  }
  nlohmann::json detail_array = nlohmann::json::array();
  detail_array.get_ref<nlohmann::json::array_t&>().reserve(*detail_count);
  for (size_t index = 0; index < *detail_count; ++index) {
    absl::StatusOr<nlohmann::json> detail = reader.Read();
    if (!detail.ok()) {
      return fail(detail.status());
    }
    if (!detail->is_object()) {
      return fail(
          absl::InvalidArgumentError("Each Status detail must be an object"));
    }
    detail_array.push_back(*std::move(detail));
  }
  absl::Status consumed = reader.EnsureFullyConsumed();
  if (!consumed.ok()) {
    return fail(std::move(consumed));
  }
  return StatusFromJson({{"code", *code},
                         {"message", std::string(*message)},
                         {"details", std::move(detail_array)}});
}

}  // namespace a11::data
