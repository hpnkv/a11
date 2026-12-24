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

#include "a11/json_codec.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <nlohmann/json.hpp>

#include "a11/io/bytes.h"
#include "a11/utf8.h"

namespace a11 {
namespace {

using Json = nlohmann::json;

/// Nesting depth a document may reach, matching data/msgpack.h's scanner.
constexpr int kMaxMsgpackNesting = 256;
constexpr size_t kMinNumericArrayBatch = 16;

// Decodes MessagePack markers into the same JSON representations as
// nlohmann::json::from_msgpack.
class MsgpackDecoder {
 public:
  explicit MsgpackDecoder(std::string_view bytes) : bytes_(bytes) {}

  /// Decode one value, advancing the cursor past it.
  absl::StatusOr<Json> Decode(int depth);

  /// Bytes consumed so far.
  [[nodiscard]] size_t position() const { return position_; }

 private:
  absl::Status Need(size_t count) const {
    if (position_ > bytes_.size() || count > bytes_.size() - position_) {
      return absl::InvalidArgumentError("truncated");
    }
    return absl::OkStatus();
  }

  /// Read the big-endian integer MessagePack uses for every length and number.
  template <typename Unsigned>
  absl::StatusOr<Unsigned> ReadBigEndian() {
    ABSL_RETURN_IF_ERROR(Need(sizeof(Unsigned)));
    const auto value =
        io::LoadBigEndian<Unsigned>(bytes_.substr(position_, sizeof(Unsigned)));
    position_ += sizeof(Unsigned);
    return value;
  }

  /// A view of the next @p length payload bytes, advancing past them.
  absl::StatusOr<std::string_view> ReadPayload(std::uint64_t length) {
    if (length > std::numeric_limits<size_t>::max()) {
      return absl::ResourceExhaustedError("value is too large");
    }
    const auto count = static_cast<size_t>(length);
    ABSL_RETURN_IF_ERROR(Need(count));
    const std::string_view payload = bytes_.substr(position_, count);
    position_ += count;
    return payload;
  }

  /// The length field of a str marker, or an error for any other marker.
  absl::StatusOr<std::uint64_t> ReadStringLength(std::uint8_t marker);
  absl::StatusOr<std::string> DecodeString(std::uint8_t marker);
  absl::StatusOr<Json> DecodeBinary(std::uint8_t marker);
  std::optional<Json> TryDecodeNumericArray(std::uint64_t count, int depth);
  template <typename Bits, typename Convert>
  Json DecodeNumericArray(size_t count, Convert convert);
  absl::StatusOr<Json> DecodeArray(std::uint64_t count, int depth);
  absl::StatusOr<Json> DecodeObject(std::uint64_t count, int depth);

  std::string_view bytes_;
  size_t position_ = 0;
};

absl::StatusOr<std::uint64_t> MsgpackDecoder::ReadStringLength(
    std::uint8_t marker) {
  if ((marker & 0xe0U) == 0xa0U) {  // fixstr
    return marker & 0x1fU;
  }
  switch (marker) {
    case 0xd9:
      return ReadBigEndian<std::uint8_t>();
    case 0xda:
      return ReadBigEndian<std::uint16_t>();
    case 0xdb:
      return ReadBigEndian<std::uint32_t>();
    default:
      return absl::InvalidArgumentError(
          absl::StrCat("expected a string, found marker 0x",
                       absl::Hex(marker, absl::kZeroPad2)));
  }
}

absl::StatusOr<std::string> MsgpackDecoder::DecodeString(std::uint8_t marker) {
  ABSL_ASSIGN_OR_RETURN(const std::uint64_t length, ReadStringLength(marker));
  ABSL_ASSIGN_OR_RETURN(const std::string_view payload, ReadPayload(length));
  return std::string(payload);
}

absl::StatusOr<Json> MsgpackDecoder::DecodeBinary(std::uint8_t marker) {
  std::uint64_t length = 0;
  bool has_subtype = false;
  switch (marker) {
    case 0xc4: {
      ABSL_ASSIGN_OR_RETURN(length, ReadBigEndian<std::uint8_t>());
      break;
    }
    case 0xc5: {
      ABSL_ASSIGN_OR_RETURN(length, ReadBigEndian<std::uint16_t>());
      break;
    }
    case 0xc6: {
      ABSL_ASSIGN_OR_RETURN(length, ReadBigEndian<std::uint32_t>());
      break;
    }
    // ext carries its length before the subtype byte; fixext has the subtype
    // byte and a length the marker names.
    case 0xc7: {
      ABSL_ASSIGN_OR_RETURN(length, ReadBigEndian<std::uint8_t>());
      has_subtype = true;
      break;
    }
    case 0xc8: {
      ABSL_ASSIGN_OR_RETURN(length, ReadBigEndian<std::uint16_t>());
      has_subtype = true;
      break;
    }
    case 0xc9: {
      ABSL_ASSIGN_OR_RETURN(length, ReadBigEndian<std::uint32_t>());
      has_subtype = true;
      break;
    }
    case 0xd4:
      length = 1;
      has_subtype = true;
      break;
    case 0xd5:
      length = 2;
      has_subtype = true;
      break;
    case 0xd6:
      length = 4;
      has_subtype = true;
      break;
    case 0xd7:
      length = 8;
      has_subtype = true;
      break;
    case 0xd8:
      length = 16;
      has_subtype = true;
      break;
    default:
      return absl::InternalError("Unreachable MessagePack binary marker");
  }
  std::uint8_t subtype = 0;
  if (has_subtype) {
    ABSL_ASSIGN_OR_RETURN(subtype, ReadBigEndian<std::uint8_t>());
  }
  ABSL_ASSIGN_OR_RETURN(const std::string_view payload, ReadPayload(length));
  std::vector<std::uint8_t> bytes(payload.begin(), payload.end());
  return has_subtype ? Json::binary(std::move(bytes), subtype)
                     : Json::binary(std::move(bytes));
}

template <typename Bits, typename Convert>
Json MsgpackDecoder::DecodeNumericArray(size_t count, Convert convert) {
  constexpr size_t stride = sizeof(Bits) + 1;
  Json value = Json::array();
  auto& elements = value.get_ref<Json::array_t&>();
  elements.reserve(count);
  const char* element = bytes_.data() + position_;
  for (size_t index = 0; index < count; ++index, element += stride) {
    const Bits bits = io::LoadBigEndian<Bits>({element + 1, sizeof(Bits)});
    elements.emplace_back(convert(bits));
  }
  position_ += count * stride;
  return value;
}

std::optional<Json> MsgpackDecoder::TryDecodeNumericArray(std::uint64_t count,
                                                          int depth) {
  if (count < kMinNumericArrayBatch || depth >= kMaxMsgpackNesting ||
      position_ >= bytes_.size()) {
    return std::nullopt;
  }
  const auto marker = static_cast<std::uint8_t>(bytes_[position_]);
  size_t width = 0;
  switch (marker) {
    case 0xce:
    case 0xca:
      width = 4;
      break;
    case 0xcf:
    case 0xcb:
      width = 8;
      break;
    default:
      return std::nullopt;
  }
  const size_t stride = width + 1;
  if (count > (bytes_.size() - position_) / stride) {
    return std::nullopt;
  }
  const auto size = static_cast<size_t>(count);
  for (size_t index = 0; index < size; ++index) {
    if (static_cast<std::uint8_t>(bytes_[position_ + index * stride]) !=
        marker) {
      return std::nullopt;
    }
  }
  switch (marker) {
    case 0xce:
      return DecodeNumericArray<std::uint32_t>(size, [](std::uint32_t bits) {
        return static_cast<std::uint64_t>(bits);
      });
    case 0xcf:
      return DecodeNumericArray<std::uint64_t>(
          size, [](std::uint64_t bits) { return bits; });
    case 0xca:
      return DecodeNumericArray<std::uint32_t>(size, [](std::uint32_t bits) {
        return static_cast<double>(std::bit_cast<float>(bits));
      });
    default:
      return DecodeNumericArray<std::uint64_t>(
          size, [](std::uint64_t bits) { return std::bit_cast<double>(bits); });
  }
}

absl::StatusOr<Json> MsgpackDecoder::DecodeArray(std::uint64_t count,
                                                 int depth) {
  if (auto value = TryDecodeNumericArray(count, depth); value.has_value()) {
    return std::move(*value);
  }
  Json value = Json::array();
  for (std::uint64_t index = 0; index < count; ++index) {
    ABSL_ASSIGN_OR_RETURN(Json element, Decode(depth + 1));
    value.emplace_back(std::move(element));
  }
  return value;
}

absl::StatusOr<Json> MsgpackDecoder::DecodeObject(std::uint64_t count,
                                                  int depth) {
  Json value = Json::object();
  for (std::uint64_t index = 0; index < count; ++index) {
    ABSL_RETURN_IF_ERROR(Need(1));
    const auto marker = static_cast<std::uint8_t>(bytes_[position_++]);
    ABSL_ASSIGN_OR_RETURN(const std::string key, DecodeString(marker));
    ABSL_ASSIGN_OR_RETURN(Json element, Decode(depth + 1));
    // Assignment preserves from_msgpack's last-value rule for repeated keys.
    value[key] = std::move(element);
  }
  return value;
}

absl::StatusOr<Json> MsgpackDecoder::Decode(int depth) {
  if (depth > kMaxMsgpackNesting) {
    return absl::ResourceExhaustedError("nesting is too deep");
  }
  ABSL_RETURN_IF_ERROR(Need(1));
  const auto marker = static_cast<std::uint8_t>(bytes_[position_++]);

  if (marker <= 0x7f) {  // positive fixint
    return Json(static_cast<std::uint64_t>(marker));
  }
  if (marker >= 0xe0) {  // negative fixint
    return Json(static_cast<std::int64_t>(static_cast<std::int8_t>(marker)));
  }
  if ((marker & 0xe0U) == 0xa0U) {  // fixstr
    ABSL_ASSIGN_OR_RETURN(std::string text, DecodeString(marker));
    return Json(std::move(text));
  }
  if ((marker & 0xf0U) == 0x90U) {  // fixarray
    return DecodeArray(marker & 0x0fU, depth);
  }
  if ((marker & 0xf0U) == 0x80U) {  // fixmap
    return DecodeObject(marker & 0x0fU, depth);
  }

  switch (marker) {
    case 0xc0:
      return Json(nullptr);
    case 0xc2:
      return Json(false);
    case 0xc3:
      return Json(true);
    case 0xc4:
    case 0xc5:
    case 0xc6:
    case 0xc7:
    case 0xc8:
    case 0xc9:
    case 0xd4:
    case 0xd5:
    case 0xd6:
    case 0xd7:
    case 0xd8:
      return DecodeBinary(marker);
    case 0xca: {
      ABSL_ASSIGN_OR_RETURN(const std::uint32_t bits,
                            ReadBigEndian<std::uint32_t>());
      return Json(static_cast<double>(std::bit_cast<float>(bits)));
    }
    case 0xcb: {
      ABSL_ASSIGN_OR_RETURN(const std::uint64_t bits,
                            ReadBigEndian<std::uint64_t>());
      return Json(std::bit_cast<double>(bits));
    }
    case 0xcc: {
      ABSL_ASSIGN_OR_RETURN(const std::uint8_t number,
                            ReadBigEndian<std::uint8_t>());
      return Json(static_cast<std::uint64_t>(number));
    }
    case 0xcd: {
      ABSL_ASSIGN_OR_RETURN(const std::uint16_t number,
                            ReadBigEndian<std::uint16_t>());
      return Json(static_cast<std::uint64_t>(number));
    }
    case 0xce: {
      ABSL_ASSIGN_OR_RETURN(const std::uint32_t number,
                            ReadBigEndian<std::uint32_t>());
      return Json(static_cast<std::uint64_t>(number));
    }
    case 0xcf: {
      ABSL_ASSIGN_OR_RETURN(const std::uint64_t number,
                            ReadBigEndian<std::uint64_t>());
      return Json(number);
    }
    case 0xd0: {
      ABSL_ASSIGN_OR_RETURN(const std::uint8_t raw,
                            ReadBigEndian<std::uint8_t>());
      return Json(static_cast<std::int64_t>(static_cast<std::int8_t>(raw)));
    }
    case 0xd1: {
      ABSL_ASSIGN_OR_RETURN(const std::uint16_t raw,
                            ReadBigEndian<std::uint16_t>());
      return Json(static_cast<std::int64_t>(static_cast<std::int16_t>(raw)));
    }
    case 0xd2: {
      ABSL_ASSIGN_OR_RETURN(const std::uint32_t raw,
                            ReadBigEndian<std::uint32_t>());
      return Json(static_cast<std::int64_t>(static_cast<std::int32_t>(raw)));
    }
    case 0xd3: {
      ABSL_ASSIGN_OR_RETURN(const std::uint64_t raw,
                            ReadBigEndian<std::uint64_t>());
      return Json(static_cast<std::int64_t>(raw));
    }
    case 0xd9:
    case 0xda:
    case 0xdb: {
      ABSL_ASSIGN_OR_RETURN(std::string text, DecodeString(marker));
      return Json(std::move(text));
    }
    case 0xdc: {
      ABSL_ASSIGN_OR_RETURN(const std::uint16_t count,
                            ReadBigEndian<std::uint16_t>());
      return DecodeArray(count, depth);
    }
    case 0xdd: {
      ABSL_ASSIGN_OR_RETURN(const std::uint32_t count,
                            ReadBigEndian<std::uint32_t>());
      return DecodeArray(count, depth);
    }
    case 0xde: {
      ABSL_ASSIGN_OR_RETURN(const std::uint16_t count,
                            ReadBigEndian<std::uint16_t>());
      return DecodeObject(count, depth);
    }
    case 0xdf: {
      ABSL_ASSIGN_OR_RETURN(const std::uint32_t count,
                            ReadBigEndian<std::uint32_t>());
      return DecodeObject(count, depth);
    }
    default:
      return absl::InvalidArgumentError(absl::StrCat(
          "unsupported marker 0x", absl::Hex(marker, absl::kZeroPad2)));
  }
}

template <typename JsonValue>
class StatusJsonParser final
    : public nlohmann::detail::json_sax_dom_parser<
          JsonValue, nlohmann::detail::iterator_input_adapter<const char*>> {
 public:
  explicit StatusJsonParser(JsonValue& value, int maximum_depth = 0)
      : nlohmann::detail::json_sax_dom_parser<
            JsonValue, nlohmann::detail::iterator_input_adapter<const char*>>(
            value, false),
        maximum_depth_(maximum_depth) {}

  bool start_object(size_t count) {
    if (!StartContainer()) {
      return false;
    }
    return Base::start_object(count);
  }

  bool end_object() {
    EndContainer();
    return Base::end_object();
  }

  bool start_array(size_t count) {
    if (!StartContainer()) {
      return false;
    }
    return Base::start_array(count);
  }

  bool end_array() {
    EndContainer();
    return Base::end_array();
  }

  bool key(typename JsonValue::string_t& value) {
    if (maximum_depth_ != 0 && !containers_.back().keys.insert(value).second) {
      diagnostic = "duplicate object key";
      return false;
    }
    return Base::key(value);
  }

  template <typename Exception>
  bool parse_error(size_t, const std::string&, const Exception& error) {
    diagnostic = error.what();
    return false;
  }

  std::string diagnostic;

 private:
  using Base = nlohmann::detail::json_sax_dom_parser<
      JsonValue, nlohmann::detail::iterator_input_adapter<const char*>>;

  struct Container {
    absl::flat_hash_set<std::string> keys;
  };

  bool StartContainer() {
    if (maximum_depth_ == 0) {
      return true;
    }
    if (containers_.size() >= static_cast<size_t>(maximum_depth_)) {
      diagnostic = "maximum container nesting depth exceeded";
      return false;
    }
    containers_.push_back(Container{.keys = {}});
    return true;
  }

  void EndContainer() {
    if (maximum_depth_ != 0) {
      containers_.pop_back();
    }
  }

  int maximum_depth_;
  std::vector<Container> containers_;
};

template <typename JsonValue>
absl::StatusOr<JsonValue> ParseJsonImpl(std::string_view encoded,
                                        std::string_view what,
                                        int maximum_depth = 0) {
  JsonValue value;
  StatusJsonParser<JsonValue> parser(value, maximum_depth);
  // The local SAX type keeps error handling independent of other translation
  // units' JSON_NOEXCEPTION instantiations and retains nlohmann's diagnostics.
  if (JsonValue::sax_parse(encoded.begin(), encoded.end(), &parser)) {
    return value;
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Failed to parse ", what, ": ", parser.diagnostic));
}
}  // namespace

absl::StatusOr<Json> ParseJson(std::string_view encoded,
                               std::string_view what) {
  return ParseJsonImpl<Json>(encoded, what);
}

absl::StatusOr<Json> ParseJsonStrict(std::string_view encoded,
                                     std::string_view what, int maximum_depth) {
  if (maximum_depth < 1 || maximum_depth > 256) {
    return absl::InvalidArgumentError("JSON maximum_depth must be in [1, 256]");
  }
  return ParseJsonImpl<Json>(encoded, what, maximum_depth);
}

absl::StatusOr<nlohmann::ordered_json> ParseOrderedJson(
    std::string_view encoded, std::string_view what) {
  return ParseJsonImpl<nlohmann::ordered_json>(encoded, what);
}

bool IsValidUtf8(std::string_view text) {
  return utf8::IsValid(text);
}

namespace {
template <typename JsonValue>
const JsonValue* FindUnencodableStringImpl(const JsonValue& value) {
  std::vector<const JsonValue*> pending{&value};
  while (!pending.empty()) {
    const JsonValue* one = pending.back();
    pending.pop_back();
    if (one->is_string()) {
      if (!IsValidUtf8(one->template get_ref<const std::string&>())) {
        return one;
      }
      continue;
    }
    if (one->is_object() || one->is_array()) {
      for (const auto& element : *one) {
        pending.push_back(&element);
      }
    }
  }
  return nullptr;
}

template <typename JsonValue>
absl::StatusOr<std::string> DumpJsonImpl(const JsonValue& value,
                                         std::string_view what) {
  // Validate UTF-8 before a linked no-exceptions dump() can abort on it.
  if (FindUnencodableStringImpl(value) != nullptr) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Failed to serialize ", what,
        ": it holds bytes that are not valid UTF-8, which JSON has no spelling "
        "for. MessagePack carries them exactly, and base64 carries them "
        "through JSON."));
  }
  // No non-throwing form of a strict dump exists: error_handler_t::strict is
  // the request to be told, and being told means a throw. Kept for everything
  // that is not a bad string, where a throw is still a throw here.
  try {
    return value.dump(-1, ' ', false, JsonValue::error_handler_t::strict);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to serialize ", what, ": ", error.what()));
  } catch (...) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Failed to serialize ", what, " with a non-standard exception"));
  }
}

}  // namespace

const Json* FindUnencodableString(const Json& value) {
  return FindUnencodableStringImpl(value);
}

absl::StatusOr<std::string> DumpJson(const Json& value, std::string_view what) {
  return DumpJsonImpl(value, what);
}

absl::StatusOr<std::string> DumpOrderedJson(const nlohmann::ordered_json& value,
                                            std::string_view what) {
  return DumpJsonImpl(value, what);
}

std::string DumpJsonLossy(const Json& value) {
  // Cannot fail: replace substitutes U+FFFD for anything that is not valid
  // UTF-8, which is why this one needs no Status and no try.
  return value.dump(-1, ' ', false, Json::error_handler_t::replace);
}

namespace {
template <typename JsonValue>
bool TryPackUint64Array(const JsonValue& value, std::string& encoded) {
  if (!value.is_array() || value.size() < kMinNumericArrayBatch ||
      value.size() > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  using Unsigned = typename JsonValue::number_unsigned_t;
  const auto& elements =
      value.template get_ref<const typename JsonValue::array_t&>();
  const auto* first = elements.front().template get_ptr<const Unsigned*>();
  const auto* last = elements.back().template get_ptr<const Unsigned*>();
  if (first == nullptr || last == nullptr ||
      *first <= std::numeric_limits<std::uint32_t>::max() ||
      *last <= std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  const size_t count = elements.size();
  const size_t header =
      count <= std::numeric_limits<std::uint16_t>::max() ? 3 : 5;
  constexpr size_t stride = 9;
  if (count > (encoded.max_size() - header) / stride) {
    return false;
  }
  absl::InlinedVector<std::uint64_t, kMinNumericArrayBatch> numbers;
  numbers.reserve(count);
  for (const auto& element : elements) {
    const auto* number = element.template get_ptr<const Unsigned*>();
    if (number == nullptr ||
        *number <= std::numeric_limits<std::uint32_t>::max()) {
      return false;
    }
    numbers.push_back(*number);
  }
  encoded.resize(header + count * stride);
  if (header == 3) {
    encoded[0] = static_cast<char>(0xdc);
    io::StoreBigEndian({encoded.data() + 1, 2},
                       static_cast<std::uint16_t>(count));
  } else {
    encoded[0] = static_cast<char>(0xdd);
    io::StoreBigEndian({encoded.data() + 1, 4},
                       static_cast<std::uint32_t>(count));
  }
  char* element = encoded.data() + header;
  for (const auto number : numbers) {
    element[0] = static_cast<char>(0xcf);
    io::StoreBigEndian({element + 1, 8}, number);
    element += stride;
  }
  return true;
}

template <typename JsonValue>
absl::StatusOr<std::string> PackMsgpackImpl(const JsonValue& value,
                                            std::string_view what) {
  // to_msgpack has no allow_exceptions overload, and it does raise: a string
  // field holding invalid UTF-8 is type_error.316.
  try {
    // The string-backed adapter writes directly into the returned buffer.
    std::string encoded;
    if (TryPackUint64Array(value, encoded)) {
      return encoded;
    }
    JsonValue::to_msgpack(value,
                          nlohmann::detail::output_adapter<char>(encoded));
    return encoded;
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Failed to encode ", what, " as MessagePack: ", error.what()));
  } catch (...) {
    return absl::InvalidArgumentError(
        absl::StrCat("Failed to encode ", what,
                     " as MessagePack with a non-standard exception"));
  }
}

}  // namespace

absl::StatusOr<std::string> PackMsgpack(const Json& value,
                                        std::string_view what) {
  return PackMsgpackImpl(value, what);
}

absl::StatusOr<std::string> PackOrderedMsgpack(
    const nlohmann::ordered_json& value, std::string_view what) {
  return PackMsgpackImpl(value, what);
}

absl::StatusOr<Json> UnpackMsgpack(std::string_view encoded,
                                   std::string_view what) {
  MsgpackDecoder decoder(encoded);
  absl::StatusOr<Json> value = decoder.Decode(0);
  if (!value.ok()) {
    return absl::Status(value.status().code(),
                        absl::StrCat("Invalid ", what, " MessagePack data: ",
                                     value.status().message()));
  }
  // One record contains exactly one value.
  if (decoder.position() != encoded.size()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid ", what, " MessagePack data: ",
                     encoded.size() - decoder.position(), " trailing bytes"));
  }
  return value;
}

}  // namespace a11
