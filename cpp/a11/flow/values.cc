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

#include "a11/flow/values.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <set>
#include <utility>
#include <variant>

#include <absl/base/thread_annotations.h>
#include <absl/functional/function_ref.h>
#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/ascii.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/strings/str_join.h>
#include <absl/strings/str_split.h>
#include <absl/time/clock.h>
#include <cmath>
#include <nlohmann/json.hpp>

#include "a11/data/serial_tags.h"
#include "a11/data/serialization.h"
#include "a11/flow/casefold.h"
#include "a11/flow/escape.h"
#include "a11/flow/regex_literal.h"
#include "a11/flow/vocabulary.h"
#include "a11/internal/regex.h"
#include "a11/json_codec.h"
#include "a11/status.h"
#include "a11/time.h"
#include "a11/utf8.h"
#include "thread/boost_primitives.h"

namespace a11::flow {
namespace {

absl::Status Invalid(std::string_view message) {
  return absl::InvalidArgumentError(message);
}

struct IntegerSpec {
  int bits;
  bool is_signed;
};

std::optional<IntegerSpec> IntegerType(std::string_view name) {
  if (name == "int" || name == "integer") {
    return IntegerSpec{64, true};
  }
  if (name.size() < 2 || (name.front() != 'i' && name.front() != 'u')) {
    return std::nullopt;
  }
  const bool is_signed = name.front() == 'i';
  const std::string_view width = name.substr(1);
  if (width == "8") {
    return IntegerSpec{8, is_signed};
  }
  if (width == "16") {
    return IntegerSpec{16, is_signed};
  }
  if (width == "32") {
    return IntegerSpec{32, is_signed};
  }
  if (width == "64") {
    return IntegerSpec{64, is_signed};
  }
  if (width == "128") {
    return IntegerSpec{128, is_signed};
  }
  return std::nullopt;
}

absl::uint128 Maximum(IntegerSpec type, bool negative) {
  const int magnitude_bits = type.bits - (type.is_signed ? 1 : 0);
  if (negative) {
    return absl::uint128(1) << magnitude_bits;
  }
  if (magnitude_bits == 128) {
    return ~absl::uint128(0);
  }
  return (absl::uint128(1) << magnitude_bits) - 1;
}

std::string UnsignedText(absl::uint128 value) {
  if (value == 0) {
    return "0";
  }
  std::string text;
  while (value != 0) {
    const unsigned digit = static_cast<unsigned>(value % 10);
    text.push_back(static_cast<char>('0' + digit));
    value /= 10;
  }
  std::reverse(text.begin(), text.end());
  return text;
}

std::string IntegerText(absl::uint128 magnitude, bool negative) {
  std::string text = UnsignedText(magnitude);
  if (negative && magnitude != 0) {
    text.insert(text.begin(), '-');
  }
  return text;
}

absl::StatusOr<std::pair<absl::uint128, bool>> ParseInteger(
    std::string_view text) {
  bool negative = false;
  if (!text.empty() && (text.front() == '-' || text.front() == '+')) {
    negative = text.front() == '-';
    text.remove_prefix(1);
  }
  if (text.empty()) {
    return Invalid("An integer requires decimal digits.");
  }
  absl::uint128 magnitude = 0;
  const absl::uint128 maximum = ~absl::uint128(0);
  for (const char digit : text) {
    if (digit < '0' || digit > '9') {
      return Invalid("An integer requires decimal digits.");
    }
    const unsigned next = static_cast<unsigned>(digit - '0');
    if (magnitude > (maximum - next) / 10) {
      return absl::OutOfRangeError("An integer exceeds 128 bits.");
    }
    magnitude = magnitude * 10 + next;
  }
  return std::pair{magnitude, negative && magnitude != 0};
}

std::optional<std::pair<absl::uint128, bool>> IntegerParts(const Value& value) {
  if (value.kind() == Value::Kind::kTypedInteger) {
    return std::pair{value.magnitude(), value.negative()};
  }
  if (value.kind() != Value::Kind::kInteger) {
    return std::nullopt;
  }
  const std::int64_t number = value.integer();
  const bool negative = number < 0;
  const std::uint64_t magnitude =
      negative ? static_cast<std::uint64_t>(-(number + 1)) + 1
               : static_cast<std::uint64_t>(number);
  return std::pair{absl::uint128(magnitude), negative};
}

absl::StatusOr<Value> CheckedInteger(const Value& value, IntegerSpec type) {
  std::pair<absl::uint128, bool> parts;
  if (const auto integer = IntegerParts(value); integer.has_value()) {
    parts = *integer;
  } else if (value.kind() == Value::Kind::kString) {
    ABSL_ASSIGN_OR_RETURN(parts, ParseInteger(value.text()));
  } else if (value.kind() == Value::Kind::kDouble ||
             value.kind() == Value::Kind::kTypedFloat) {
    const double number = value.number();
    if (!std::isfinite(number) || std::trunc(number) != number) {
      return Invalid("An integer requires a finite whole number.");
    }
    char buffer[400];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), number,
                                      std::chars_format::fixed, 0);
    if (result.ec != std::errc{}) {
      return absl::OutOfRangeError("An integer exceeds 128 bits.");
    }
    ABSL_ASSIGN_OR_RETURN(parts,
                          ParseInteger(std::string_view(buffer, result.ptr)));
  } else {
    return Invalid("An integer requires a number or decimal text.");
  }
  if (parts.second && !type.is_signed) {
    return absl::OutOfRangeError("An unsigned integer cannot be negative.");
  }
  if (parts.first > Maximum(type, parts.second)) {
    return absl::OutOfRangeError("An integer is outside its type's range.");
  }
  if (type.bits == 64 && type.is_signed) {
    const std::int64_t number =
        parts.second ? (parts.first == (absl::uint128(1) << 63)
                            ? std::numeric_limits<std::int64_t>::min()
                            : -static_cast<std::int64_t>(parts.first))
                     : static_cast<std::int64_t>(parts.first);
    return Value::Integer(number);
  }
  return Value::TypedInteger(parts.first, parts.second, type.bits,
                             type.is_signed);
}

absl::StatusOr<Value> ReadJson(std::string_view text);
absl::StatusOr<Value> ReadMsgpack(std::string_view bytes);

// absl's predicates take an `unsigned char`; the casts are the conversion the
// standard library asks for rather than anything about the character.
bool IsDigit(char letter) {
  return absl::ascii_isdigit(static_cast<unsigned char>(letter));
}

/// A double as Python's `repr` writes it: the shortest text that reads back as
/// the same number, with a `.0` where it would otherwise look like an integer.
///
/// The spelling is part of the contract -- `text 3.0` has always been `"3.0"`
/// -- and the round-trip search is what `repr` itself does.
std::string FormatDouble(double value) {
  if (std::isnan(value)) {
    return "nan";
  }
  if (std::isinf(value)) {
    return value > 0 ? "inf" : "-inf";
  }
  if (value == 0.0) {
    return std::signbit(value) ? "-0.0" : "0.0";
  }
  // How many significant digits it takes to read the same number back.
  int digits = 17;
  std::string scientific;
  for (int precision = 1; precision <= 17; ++precision) {
    scientific = absl::StrFormat("%.*e", precision - 1, value);
    if (std::strtod(scientific.c_str(), nullptr) == value) {
      digits = precision;
      break;
    }
  }
  const size_t marker = scientific.find('e');
  const int exponent = static_cast<int>(
      std::strtol(scientific.c_str() + marker + 1, nullptr, 10));
  // `repr` switches to an exponent outside this window, and only outside it:
  // `%g` would switch as soon as the exponent reached the digit count, which
  // renders 90.0 as `9e+01` and is not what the language has ever written.
  if (exponent < -4 || exponent >= 16) {
    return scientific;
  }
  std::string fixed =
      absl::StrFormat("%.*f", std::max(0, digits - 1 - exponent), value);
  if (!absl::StrContains(fixed, '.')) {
    return absl::StrCat(fixed, ".0");
  }
  while (fixed.size() > 1 && fixed.back() == '0' &&
         fixed[fixed.size() - 2] != '.') {
    fixed.pop_back();
  }
  return fixed;
}

/// A number without a pointless trailing `.0`, which is what a `%(ms)d`-style
/// unit conversion wants: a bare count, ready to go into a metric.
std::string TrimNumber(double value) {
  if (std::isfinite(value) && value == std::floor(value) &&
      std::abs(value) < 1e18) {
    return absl::StrCat(static_cast<std::int64_t>(value));
  }
  return FormatDouble(value);
}

/// Counts UTF-8 code points for Flow string lengths.
size_t Utf8Length(std::string_view text) {
  size_t count = 0;
  for (const char letter : text) {
    if ((static_cast<unsigned char>(letter) & 0xC0) != 0x80) {
      ++count;
    }
  }
  return count;
}

/// The byte offset `index` code points into `text`, clamped to its end.
size_t Utf8Offset(std::string_view text, size_t index) {
  size_t seen = 0;
  for (size_t at = 0; at < text.size(); ++at) {
    if ((static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) {
      continue;
    }
    if (seen == index) {
      return at;
    }
    ++seen;
  }
  return text.size();
}

/// `text` between two code-point positions, as Python's slicing would cut it.
std::string Utf8Slice(std::string_view text, std::int64_t start,
                      std::optional<std::int64_t> stop) {
  const auto length = static_cast<std::int64_t>(Utf8Length(text));
  auto resolve = [length](std::int64_t at) {
    if (at < 0) {
      at += length;
    }
    return std::clamp<std::int64_t>(at, 0, length);
  };
  const std::int64_t from = resolve(start);
  const std::int64_t to = stop.has_value() ? resolve(*stop) : length;
  if (to <= from) {
    return {};
  }
  const size_t begin = Utf8Offset(text, static_cast<size_t>(from));
  const size_t end = Utf8Offset(text, static_cast<size_t>(to));
  return std::string(text.substr(begin, end - begin));
}

/// A string as a JSON string literal, escaped the way `json.dumps` escapes one.
///
/// `ensure_ascii` is the default there, so anything outside ASCII becomes a
/// `\uXXXX` escape -- surrogate pair and all -- and a rendered object is the
/// same text whichever engine rendered it.
void AppendJsonString(std::string_view text, std::string& out) {
  out.push_back('"');
  size_t at = 0;
  while (at < text.size()) {
    const auto letter = static_cast<unsigned char>(text[at]);
    if (letter == '"' || letter == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(letter));
      ++at;
      continue;
    }
    if (letter == '\n') {
      out += "\\n";
      ++at;
      continue;
    }
    if (letter == '\r') {
      out += "\\r";
      ++at;
      continue;
    }
    if (letter == '\t') {
      out += "\\t";
      ++at;
      continue;
    }
    if (letter == '\b') {
      out += "\\b";
      ++at;
      continue;
    }
    if (letter == '\f') {
      out += "\\f";
      ++at;
      continue;
    }
    if (letter < 0x20) {
      absl::StrAppendFormat(&out, "\\u%04x", letter);
      ++at;
      continue;
    }
    if (letter < 0x80) {
      out.push_back(static_cast<char>(letter));
      ++at;
      continue;
    }
    // One code point, then the escape it is written as. A code point above the
    // basic plane is a surrogate pair, which is what `json.dumps` writes.
    size_t width = 1;
    std::uint32_t point = letter;
    if ((letter & 0xE0) == 0xC0) {
      width = 2;
      point = letter & 0x1Fu;
    } else if ((letter & 0xF0) == 0xE0) {
      width = 3;
      point = letter & 0x0Fu;
    } else if ((letter & 0xF8) == 0xF0) {
      width = 4;
      point = letter & 0x07u;
    }
    if (at + width > text.size()) {
      // Malformed tail: written as the replacement character rather than
      // dropped, so the output is still valid JSON.
      out += "\\ufffd";
      break;
    }
    for (size_t more = 1; more < width; ++more) {
      point =
          (point << 6) | (static_cast<unsigned char>(text[at + more]) & 0x3Fu);
    }
    at += width;
    if (point > 0xFFFF) {
      point -= 0x10000;
      absl::StrAppendFormat(&out, "\\u%04x\\u%04x", 0xD800 + (point >> 10),
                            0xDC00 + (point & 0x3FF));
    } else {
      absl::StrAppendFormat(&out, "\\u%04x", point);
    }
  }
  out.push_back('"');
}

void AppendJson(const Value& value, std::string& out);

void AppendJsonObject(const Value::Pairs& pairs, std::string& out) {
  // Sorted, because `json.dumps(sort_keys=True)` is what rendered a value
  // before and a flow's own output should not change under a port.
  std::vector<const std::pair<std::string, Value>*> ordered;
  ordered.reserve(pairs.size());
  for (const auto& pair : pairs) {
    ordered.push_back(&pair);
  }
  std::sort(ordered.begin(), ordered.end(),
            [](const auto* left, const auto* right) {
              return left->first < right->first;
            });
  out.push_back('{');
  bool first = true;
  for (const auto* pair : ordered) {
    if (!first) {
      out += ", ";
    }
    first = false;
    AppendJsonString(pair->first, out);
    out += ": ";
    AppendJson(pair->second, out);
  }
  out.push_back('}');
}

void AppendJson(const Value& value, std::string& out) {
  switch (value.kind()) {
    case Value::Kind::kNull:
      out += "null";
      return;
    case Value::Kind::kBool:
      out += value.boolean() ? "true" : "false";
      return;
    case Value::Kind::kInteger:
      absl::StrAppend(&out, value.integer());
      return;
    case Value::Kind::kTypedInteger:
      out += IntegerText(value.magnitude(), value.negative());
      return;
    case Value::Kind::kDouble:
    case Value::Kind::kTypedFloat:
      if (std::isnan(value.number())) {
        out += "NaN";
      } else if (std::isinf(value.number())) {
        out += value.number() > 0 ? "Infinity" : "-Infinity";
      } else {
        out += FormatDouble(value.number());
      }
      return;
    case Value::Kind::kString:
    case Value::Kind::kRegex:
      AppendJsonString(value.text(), out);
      return;
    case Value::Kind::kList: {
      out.push_back('[');
      for (size_t index = 0; index < value.list_size(); ++index) {
        if (index != 0) {
          out += ", ";
        }
        AppendJson(value.list_at(index), out);
      }
      out.push_back(']');
      return;
    }
    case Value::Kind::kObject:
      AppendJsonObject(value.pairs(), out);
      return;
    default:
      // Bytes, durations, instants, chunks and host values are not JSON. The
      // reference passed `default=str`, which rendered whatever the value's own
      // text was; that is exactly `AsText`, so it is what goes in.
      AppendJsonString(AsText(value), out);
      return;
  }
}

/// The canonical casing of a word the language gives meaning to.
///
/// Every significant word may be written in lower case or upper case but not
/// mixed, so an all-upper word folds down and anything else is left as written.
std::string Canonical(std::string_view word) {
  return std::string(vocabulary::Canonical(word));
}

bool NumericEqual(const Value& left, const Value& right) {
  const bool integral =
      (IntegerParts(left).has_value() || left.kind() == Value::Kind::kBool) &&
      (IntegerParts(right).has_value() || right.kind() == Value::Kind::kBool);
  if (integral) {
    auto whole = [](const Value& value) -> std::pair<absl::uint128, bool> {
      return value.kind() == Value::Kind::kBool
                 ? std::pair{absl::uint128(value.boolean() ? 1 : 0), false}
                 : *IntegerParts(value);
    };
    return whole(left) == whole(right);
  }
  if (IntegerParts(left).has_value() &&
      (right.kind() == Value::Kind::kDouble ||
       right.kind() == Value::Kind::kTypedFloat)) {
    const auto converted =
        CheckedInteger(right, {128, IntegerParts(left)->second});
    return converted.ok() && IntegerParts(left) == IntegerParts(*converted);
  }
  if (IntegerParts(right).has_value() &&
      (left.kind() == Value::Kind::kDouble ||
       left.kind() == Value::Kind::kTypedFloat)) {
    const auto converted =
        CheckedInteger(left, {128, IntegerParts(right)->second});
    return converted.ok() && IntegerParts(right) == IntegerParts(*converted);
  }
  return AsDouble(left) == AsDouble(right);
}

int CompareIntegerParts(const std::pair<absl::uint128, bool>& left,
                        const std::pair<absl::uint128, bool>& right) {
  if (left.second != right.second) {
    return left.second ? -1 : 1;
  }
  if (left.first == right.first) {
    return 0;
  }
  const bool less = left.first < right.first;
  return (less != left.second) ? -1 : 1;
}

int CompareIntegerFloat(const std::pair<absl::uint128, bool>& integer,
                        double number) {
  if (std::isnan(number)) {
    return 0;
  }
  if (std::isinf(number)) {
    return number > 0 ? -1 : 1;
  }
  const bool negative = number != 0 && std::signbit(number);
  int exponent = 0;
  const double fraction = std::frexp(std::abs(number), &exponent);
  if (exponent > 128) {
    return negative ? 1 : -1;
  }
  const std::uint64_t significand =
      static_cast<std::uint64_t>(std::ldexp(fraction, 53));
  const int shift = exponent - 53;
  absl::uint128 whole = 0;
  bool fractional = false;
  if (shift >= 0) {
    whole = absl::uint128(significand) << shift;
  } else if (shift > -64) {
    whole = significand >> -shift;
    fractional = (significand & ((std::uint64_t(1) << -shift) - 1)) != 0;
  } else {
    fractional = significand != 0;
  }
  const int comparison = CompareIntegerParts(integer, {whole, negative});
  return comparison != 0 ? comparison : fractional ? (negative ? 1 : -1) : 0;
}

/// Whether the value is one that compares with a number rather than as text.
bool CountsAsNumber(const Value& value) {
  return value.IsNumber() || value.kind() == Value::Kind::kBool;
}

/// A bridge over A11's own registry, for the tool and the C++ tests.
class NativeBridge final : public HostBridge {
 public:
  absl::StatusOr<Value> Coerce(std::string_view tag,
                               const Value& /*value*/) override {
    // The C++ registry is keyed by `typeid`, so a tag names a type this process
    // was compiled with rather than one it can look up and construct.
    return absl::UnimplementedError(absl::StrCat(
        "Nothing here knows the type '", tag,
        "'. A tag names a type a serialization registry has been told about, so"
        " the module defining it has to be imported where the flow runs."));
  }

  absl::StatusOr<Value> FromChunk(const data::Chunk& chunk) override {
    if (data::IsStatusChunk(chunk)) {
      ABSL_ASSIGN_OR_RETURN(const absl::Status status,
                            data::StatusFromStatusChunk(chunk));
      return StatusRecord(status);
    }
    data::Chunk materialized;
    const data::Chunk* readable = &chunk;
    if (chunk.HasObject()) {
      materialized = chunk;
      ABSL_RETURN_IF_ERROR(materialized.Materialize());
      readable = &materialized;
    }
    const std::string mimetype = readable->GetMimetype();
    if (absl::StartsWith(mimetype, data::kMsgpackMimetype)) {
      return ReadMsgpack(readable->data);
    }
    if (absl::StrContains(mimetype, "json") || mimetype.empty()) {
      auto parsed = ReadJson(readable->data);
      if (parsed.ok()) {
        return *std::move(parsed);
      }
      if (absl::IsOutOfRange(parsed.status())) {
        return parsed.status();
      }
      return Value::String(readable->data);
    }
    if (absl::StartsWith(mimetype, "text/")) {
      return Value::String(readable->data);
    }
    return Value::Bytes(readable->data);
  }

  absl::StatusOr<data::Chunk> ToChunk(const Value& value,
                                      std::string_view mimetype) override {
    if (value.native_status() != nullptr) {
      return data::MakeStatusChunk(*value.native_status());
    }
    if (value.kind() == Value::Kind::kHost) {
      if (const auto* fragment =
              dynamic_cast<const NodeFragmentObject*>(&value.host());
          fragment != nullptr) {
        return data::GlobalSerializationRegistry().ToChunk(fragment->fragment(),
                                                           mimetype);
      }
      if (const auto* reference =
              dynamic_cast<const NodeReferenceObject*>(&value.host());
          reference != nullptr) {
        return data::GlobalSerializationRegistry().ToChunk(
            reference->reference(), mimetype);
      }
    }
    data::Chunk chunk;
    data::ChunkMetadata metadata;
    if (value.kind() == Value::Kind::kBytes) {
      metadata.mimetype =
          mimetype.empty() ? "application/octet-stream" : std::string(mimetype);
      chunk.data = value.text();
    } else {
      metadata.mimetype =
          mimetype.empty() ? "application/json" : std::string(mimetype);
      chunk.data = JsonText(value);
    }
    chunk.metadata = std::move(metadata);
    return chunk;
  }
};

}  // namespace

std::string NodeReferenceObject::Tag() const {
  return std::string(data::kNodeRefTag);
}

std::string NodeReferenceObject::Text() const {
  return reference_.DebugString();
}

bool NodeReferenceObject::Truthy() const {
  return true;
}

std::optional<size_t> NodeReferenceObject::Size() const {
  return 4;
}

Value NodeReferenceObject::Field(std::string_view name) const {
  if (name == "id") {
    return Value::String(reference_.id);
  }
  if (name == "offset") {
    return Value::Integer(reference_.offset);
  }
  if (name == "length") {
    return reference_.length.has_value()
               ? Value::Integer(static_cast<std::int64_t>(*reference_.length))
               : Value::Null();
  }
  if (name == "storage" && reference_.storage.has_value()) {
    return Value::String(reference_.storage->id);
  }
  return Value::Null();
}

Value NodeReferenceObject::Element(const Value& key) const {
  return key.kind() == Value::Kind::kString ? Field(key.text()) : Value::Null();
}

std::optional<Value> NodeReferenceObject::FindField(
    std::string_view name) const {
  if (name == "id" || name == "offset" || name == "length" ||
      name == "storage") {
    return Field(name);
  }
  return std::nullopt;
}

bool NodeReferenceObject::Equals(const HostObject& other) const {
  const auto* reference = dynamic_cast<const NodeReferenceObject*>(&other);
  return reference != nullptr && reference_ == reference->reference_;
}

std::string NodeFragmentObject::Tag() const {
  return std::string(data::kNodeFragmentTag);
}

std::string NodeFragmentObject::Text() const {
  return fragment_.DebugString();
}

bool NodeFragmentObject::Truthy() const {
  return true;
}

std::optional<size_t> NodeFragmentObject::Size() const {
  return 4;
}

Value NodeFragmentObject::Field(std::string_view name) const {
  if (name == "id") {
    return Value::String(fragment_.id);
  }
  if (name == "seq") {
    return fragment_.seq.has_value() ? Value::Integer(*fragment_.seq)
                                     : Value::Null();
  }
  if (name == "continued") {
    return Value::Bool(fragment_.continued);
  }
  if (name == "data") {
    if (const auto* chunk = std::get_if<data::Chunk>(&fragment_.data)) {
      return Value::Chunk(*chunk);
    }
    return Value::Host(std::make_shared<NodeReferenceObject>(
        std::get<data::NodeRef>(fragment_.data)));
  }
  return Value::Null();
}

Value NodeFragmentObject::Element(const Value& key) const {
  return key.kind() == Value::Kind::kString ? Field(key.text()) : Value::Null();
}

std::optional<Value> NodeFragmentObject::FindField(
    std::string_view name) const {
  if (name == "id" || name == "seq" || name == "continued" || name == "data") {
    return Field(name);
  }
  return std::nullopt;
}

bool NodeFragmentObject::Equals(const HostObject& other) const {
  const auto* fragment = dynamic_cast<const NodeFragmentObject*>(&other);
  return fragment != nullptr && fragment_ == fragment->fragment_;
}

// --- Value -------------------------------------------------------------------

struct Value::StatusPayload {
  Pairs pairs;
  absl::Status status;
};

namespace {

std::string PackedTypeName(std::string_view name) {
  std::string canonical = Canonical(name);
  if (absl::StartsWith(canonical, "std::") &&
      vocabulary::TypeNames().contains(std::string_view(canonical).substr(5))) {
    canonical.erase(0, 5);
  }
  return canonical;
}

}  // namespace

struct Value::PackedList {
  enum class Kind { kInteger, kFloat, kBool, kDuration, kTime };
  Kind kind;
  int bits = 0;
  bool is_signed = false;
  size_t count = 0;
  std::variant<std::vector<std::byte>, std::vector<absl::Duration>,
               std::vector<absl::Time>>
      data;
  mutable thread::Mutex mu;
  mutable std::optional<std::vector<Value>> expanded ABSL_GUARDED_BY(mu);

  Value At(size_t index) const {
    CHECK_LT(index, count);
    if (kind == Kind::kDuration) {
      return Value::Duration(
          std::get<std::vector<absl::Duration>>(data)[index]);
    }
    if (kind == Kind::kTime) {
      return Value::Time(std::get<std::vector<absl::Time>>(data)[index]);
    }
    const auto& bytes = std::get<std::vector<std::byte>>(data);
    const size_t width =
        kind == Kind::kBool ? 1u : static_cast<size_t>(bits / 8);
    const std::byte* start = bytes.data() + index * width;
    if (kind == Kind::kBool) {
      return Value::Bool(start[0] != std::byte{0});
    }
    if (kind == Kind::kFloat) {
      if (bits == 32) {
        float number;
        std::memcpy(&number, start, sizeof(number));
        return Value::TypedFloat(number, 32);
      }
      double number;
      std::memcpy(&number, start, sizeof(number));
      return Value::TypedFloat(number, 64);
    }
    absl::uint128 raw = 0;
    for (size_t byte = 0; byte < width; ++byte) {
      raw |= absl::uint128(std::to_integer<unsigned char>(start[byte]))
             << static_cast<int>(byte * 8);
    }
    const bool negative =
        is_signed &&
        (std::to_integer<unsigned char>(start[width - 1]) & 0x80) != 0;
    if (negative) {
      raw = (~raw + 1) &
            (bits == 128 ? ~absl::uint128(0) : (absl::uint128(1) << bits) - 1);
    }
    return Value::TypedInteger(raw, negative, bits, is_signed);
  }

  const std::vector<Value>& Items() const {
    thread::MutexLock lock(&mu);
    if (!expanded.has_value()) {
      std::vector<Value> values;
      values.reserve(count);
      for (size_t index = 0; index < count; ++index) {
        values.push_back(At(index));
      }
      expanded.emplace(std::move(values));
    }
    return *expanded;
  }
};

struct WindowBuffer::Block {
  mutable thread::Mutex mu;
  std::vector<Value> values ABSL_GUARDED_BY(mu);

  size_t Append(Value value) {
    thread::MutexLock lock(&mu);
    values.push_back(std::move(value));
    return values.size();
  }

  Value At(size_t index) const {
    thread::MutexLock lock(&mu);
    CHECK_LT(index, values.size());
    return values[index];
  }
};

struct Value::WindowList {
  std::shared_ptr<WindowBuffer::Block> first;
  std::shared_ptr<WindowBuffer::Block> second;
  size_t first_start = 0;
  size_t first_count = 0;
  size_t second_count = 0;
  mutable thread::Mutex mu;
  mutable std::optional<std::vector<Value>> expanded ABSL_GUARDED_BY(mu);

  size_t Size() const { return first_count + second_count; }

  Value At(size_t index) const {
    CHECK_LT(index, Size());
    return index < first_count ? first->At(first_start + index)
                               : second->At(index - first_count);
  }

  const std::vector<Value>& Items() const {
    thread::MutexLock lock(&mu);
    if (!expanded.has_value()) {
      std::vector<Value> values;
      values.reserve(Size());
      for (size_t index = 0; index < Size(); ++index) {
        values.push_back(At(index));
      }
      expanded.emplace(std::move(values));
    }
    return *expanded;
  }
};

WindowBuffer::WindowBuffer(size_t width) : width_(width) {
  CHECK_GT(width_, 0);
}

std::optional<Value> WindowBuffer::Push(Value value) {
  if (width_ <= 2) {
    small_.push_back(std::move(value));
    if (small_.size() < width_) {
      return std::nullopt;
    }
    if (small_.size() > width_) {
      small_.pop_front();
    }
    return Value::List(std::vector<Value>(small_.begin(), small_.end()));
  }
  if (current_ == nullptr) {
    current_ = std::make_shared<Block>();
  }
  size_t position = current_->Append(std::move(value));
  if (seen_ < width_) {
    ++seen_;
  }
  if (seen_ < width_) {
    return std::nullopt;
  }

  auto window = std::make_shared<Value::WindowList>();
  if (position == width_) {
    window->first = current_;
    window->first_count = width_;
  } else {
    CHECK_NE(previous_, nullptr);
    window->first = previous_;
    window->first_start = position;
    window->first_count = width_ - position;
    window->second = current_;
    window->second_count = position;
  }
  Value result;
  result.kind_ = Value::Kind::kList;
  result.payload_.emplace<Value::WindowListPtr>(std::move(window));
  if (position == width_) {
    previous_ = current_;
    current_.reset();
  }
  return result;
}

namespace {

template <typename T, typename Variant>
const T& PayloadAs(const Variant& payload) {
  const T* held = std::get_if<T>(&payload);
  CHECK_NE(held, nullptr);
  return *held;
}

const size_t kInlineTextBytes = std::min<size_t>(15, std::string{}.capacity());

}  // namespace

bool Value::boolean() const {
  return PayloadAs<bool>(payload_);
}

std::int64_t Value::integer() const {
  return PayloadAs<std::int64_t>(payload_);
}

double Value::number() const {
  return PayloadAs<double>(payload_);
}

absl::uint128 Value::magnitude() const {
  return PayloadAs<absl::uint128>(payload_);
}

const std::string& Value::text() const {
  if (const auto* inline_text = std::get_if<std::string>(&payload_);
      inline_text != nullptr) {
    return *inline_text;
  }
  return *PayloadAs<TextPtr>(payload_);
}

const std::vector<Value>& Value::items() const {
  if (const auto* packed = std::get_if<PackedListPtr>(&payload_)) {
    return (*packed)->Items();
  }
  if (const auto* window = std::get_if<WindowListPtr>(&payload_)) {
    return (*window)->Items();
  }
  return *PayloadAs<ListPtr>(payload_);
}

size_t Value::list_size() const {
  if (const auto* packed = std::get_if<PackedListPtr>(&payload_)) {
    return (*packed)->count;
  }
  if (const auto* window = std::get_if<WindowListPtr>(&payload_)) {
    return (*window)->Size();
  }
  return PayloadAs<ListPtr>(payload_)->size();
}

Value Value::list_at(size_t index) const {
  if (const auto* packed = std::get_if<PackedListPtr>(&payload_)) {
    return (*packed)->At(index);
  }
  if (const auto* window = std::get_if<WindowListPtr>(&payload_)) {
    return (*window)->At(index);
  }
  return PayloadAs<ListPtr>(payload_)->at(index);
}

bool Value::has_packed_element_type(std::string_view name) const {
  const auto* packed = std::get_if<PackedListPtr>(&payload_);
  if (packed == nullptr) {
    return false;
  }
  const PackedList& list = **packed;
  const std::string type = PackedTypeName(name);
  name = type;
  if (const auto integer = IntegerType(name); integer.has_value()) {
    return list.kind == PackedList::Kind::kInteger &&
           list.bits == integer->bits && list.is_signed == integer->is_signed;
  }
  return (name == "f32" && list.kind == PackedList::Kind::kFloat &&
          list.bits == 32) ||
         (name == "f64" && list.kind == PackedList::Kind::kFloat &&
          list.bits == 64) ||
         ((name == "bool" || name == "boolean") &&
          list.kind == PackedList::Kind::kBool) ||
         (name == "duration" && list.kind == PackedList::Kind::kDuration) ||
         (name == "time" && list.kind == PackedList::Kind::kTime);
}

const Value::Pairs& Value::pairs() const {
  if (const auto* fields = std::get_if<ObjectPtr>(&payload_);
      fields != nullptr) {
    return **fields;
  }
  return PayloadAs<StatusPtr>(payload_)->pairs;
}

const absl::Status* Value::native_status() const {
  if (const auto* record = std::get_if<StatusPtr>(&payload_);
      record != nullptr) {
    return &(*record)->status;
  }
  return nullptr;
}

absl::Duration Value::duration() const {
  return PayloadAs<absl::Duration>(payload_);
}

absl::Time Value::time() const {
  return PayloadAs<absl::Time>(payload_);
}

const data::Chunk& Value::chunk() const {
  return *PayloadAs<ChunkPtr>(payload_);
}

const HostObject& Value::host() const {
  return *host_object();
}

const std::shared_ptr<const HostObject>& Value::host_object() const {
  return PayloadAs<HostPtr>(payload_);
}

Value Value::Option(std::optional<Value> value) {
  Pairs fields;
  fields.emplace_back("has_value", Bool(value.has_value()));
  if (value.has_value()) {
    fields.emplace_back("value", std::move(*value));
  }
  Value result = Object(std::move(fields));
  result.option_ = true;
  return result;
}

Value Value::Status(absl::Status status, Pairs fields) {
  Value made;
  made.kind_ = Kind::kObject;
  made.payload_.emplace<StatusPtr>(std::make_shared<const StatusPayload>(
      StatusPayload{std::move(fields), std::move(status)}));
  return made;
}

Value Value::Bool(bool value) {
  Value made;
  made.kind_ = Kind::kBool;
  made.payload_.emplace<bool>(value);
  return made;
}

Value Value::Integer(std::int64_t value) {
  Value made;
  made.kind_ = Kind::kInteger;
  made.payload_.emplace<std::int64_t>(value);
  return made;
}

Value Value::Double(double value) {
  Value made;
  made.kind_ = Kind::kDouble;
  made.payload_.emplace<double>(value);
  made.legacy_number_ = true;
  return made;
}

Value Value::TypedInteger(absl::uint128 magnitude, bool negative, int bits,
                          bool is_signed) {
  Value made;
  made.kind_ = Kind::kTypedInteger;
  made.payload_.emplace<absl::uint128>(magnitude);
  made.negative_ = negative && magnitude != 0;
  made.numeric_bits_ = static_cast<std::uint8_t>(bits);
  made.numeric_signed_ = is_signed;
  return made;
}

Value Value::TypedFloat(double value, int bits) {
  Value made;
  made.kind_ = Kind::kTypedFloat;
  made.payload_.emplace<double>(value);
  made.numeric_bits_ = static_cast<std::uint8_t>(bits);
  return made;
}

Value Value::LegacyNumber(Value value) {
  value.legacy_number_ = true;
  return value;
}

Value Value::TextValue(Kind kind, std::string value) {
  Value made;
  made.kind_ = kind;
  if (value.size() <= kInlineTextBytes) {
    made.payload_.emplace<std::string>(std::move(value));
  } else {
    made.payload_.emplace<TextPtr>(
        std::make_shared<const std::string>(std::move(value)));
  }
  return made;
}

Value Value::String(std::string value) {
  return TextValue(Kind::kString, std::move(value));
}

Value Value::Regex(std::string value) {
  return TextValue(Kind::kRegex, std::move(value));
}

Value Value::Bytes(data::Bytes value) {
  return TextValue(Kind::kBytes, std::move(value));
}

Value Value::List(std::vector<Value> items) {
  Value made;
  made.kind_ = Kind::kList;
  made.payload_.emplace<ListPtr>(
      std::make_shared<const std::vector<Value>>(std::move(items)));
  return made;
}

Value Value::List(std::vector<Value> items, std::string_view element_type) {
  const std::string type = PackedTypeName(element_type);
  element_type = type;
  PackedList::Kind kind;
  int bits = 0;
  bool is_signed = false;
  if (const auto integer = IntegerType(element_type); integer.has_value()) {
    kind = PackedList::Kind::kInteger;
    bits = integer->bits;
    is_signed = integer->is_signed;
  } else if (element_type == "f32" || element_type == "f64") {
    kind = PackedList::Kind::kFloat;
    bits = element_type == "f32" ? 32 : 64;
  } else if (element_type == "bool" || element_type == "boolean") {
    kind = PackedList::Kind::kBool;
  } else if (element_type == "duration") {
    kind = PackedList::Kind::kDuration;
  } else if (element_type == "time") {
    kind = PackedList::Kind::kTime;
  } else {
    return List(std::move(items));
  }
  for (const Value& item : items) {
    const bool matches =
        kind == PackedList::Kind::kInteger
            ? ((item.kind() == Kind::kTypedInteger &&
                item.numeric_bits() == bits &&
                item.numeric_signed() == is_signed) ||
               (item.kind() == Kind::kInteger && bits == 64 && is_signed))
        : kind == PackedList::Kind::kFloat
            ? ((item.kind() == Kind::kTypedFloat &&
                item.numeric_bits() == bits) ||
               (item.kind() == Kind::kDouble && bits == 64))
        : kind == PackedList::Kind::kBool     ? item.kind() == Kind::kBool
        : kind == PackedList::Kind::kDuration ? item.kind() == Kind::kDuration
                                              : item.kind() == Kind::kTime;
    if (!matches) {
      return List(std::move(items));
    }
  }
  auto packed = std::make_shared<PackedList>();
  packed->kind = kind;
  packed->bits = bits;
  packed->is_signed = is_signed;
  packed->count = items.size();
  if (kind == PackedList::Kind::kDuration) {
    std::vector<absl::Duration> values;
    values.reserve(items.size());
    for (const Value& item : items) {
      values.push_back(item.duration());
    }
    packed->data = std::move(values);
  } else if (kind == PackedList::Kind::kTime) {
    std::vector<absl::Time> values;
    values.reserve(items.size());
    for (const Value& item : items) {
      values.push_back(item.time());
    }
    packed->data = std::move(values);
  } else {
    const size_t width =
        kind == PackedList::Kind::kBool ? 1u : static_cast<size_t>(bits / 8);
    std::vector<std::byte> bytes(items.size() * width);
    for (size_t index = 0; index < items.size(); ++index) {
      const Value& item = items[index];
      std::byte* start = bytes.data() + index * width;
      if (kind == PackedList::Kind::kBool) {
        start[0] = item.boolean() ? std::byte{1} : std::byte{0};
      } else if (kind == PackedList::Kind::kFloat) {
        if (bits == 32) {
          const float number = static_cast<float>(item.number());
          std::memcpy(start, &number, sizeof(number));
        } else {
          const double number = item.number();
          std::memcpy(start, &number, sizeof(number));
        }
      } else {
        absl::uint128 raw = item.kind() == Kind::kInteger
                                ? absl::uint128(item.integer())
                                : item.magnitude();
        if (item.negative()) {
          raw = ~raw + 1;
        }
        for (size_t byte = 0; byte < width; ++byte) {
          start[byte] = std::byte{static_cast<unsigned char>(raw & 0xff)};
          raw >>= 8;
        }
      }
    }
    packed->data = std::move(bytes);
  }
  Value made;
  made.kind_ = Kind::kList;
  made.payload_.emplace<PackedListPtr>(std::move(packed));
  return made;
}

Value Value::Object(Pairs pairs) {
  Value made;
  made.kind_ = Kind::kObject;
  if (pairs.empty()) {
    static const auto empty = std::make_shared<const Pairs>();
    made.payload_.emplace<ObjectPtr>(empty);
    return made;
  }
  made.payload_.emplace<ObjectPtr>(
      std::make_shared<const Pairs>(std::move(pairs)));
  return made;
}

Value Value::Duration(absl::Duration value) {
  Value made;
  made.kind_ = Kind::kDuration;
  made.payload_.emplace<absl::Duration>(value);
  return made;
}

Value Value::Time(absl::Time value) {
  Value made;
  made.kind_ = Kind::kTime;
  made.payload_.emplace<absl::Time>(value);
  return made;
}

Value Value::Chunk(data::Chunk chunk) {
  Value made;
  made.kind_ = Kind::kChunk;
  made.payload_.emplace<ChunkPtr>(
      std::make_shared<const data::Chunk>(std::move(chunk)));
  return made;
}

Value Value::Host(std::shared_ptr<const HostObject> object) {
  if (object == nullptr) {
    return Null();
  }
  Value made;
  made.kind_ = Kind::kHost;
  made.payload_.emplace<HostPtr>(std::move(object));
  return made;
}

Value Value::Of(const syntax::Constant& constant) {
  switch (constant.kind) {
    case syntax::Constant::Kind::kNull:
      return Null();
    case syntax::Constant::Kind::kBool:
      return Bool(constant.boolean);
    case syntax::Constant::Kind::kInteger:
      return Integer(constant.integer);
    case syntax::Constant::Kind::kDouble:
      return Double(constant.number);
    case syntax::Constant::Kind::kString:
      return String(constant.text);
    case syntax::Constant::Kind::kBytes:
      return Bytes(constant.text);
    case syntax::Constant::Kind::kRegex:
      return Regex(constant.text);
    case syntax::Constant::Kind::kDuration:
      return Duration(constant.duration);
    case syntax::Constant::Kind::kList: {
      std::vector<Value> items;
      items.reserve(constant.items.size());
      for (const syntax::Constant& item : constant.items) {
        items.push_back(Of(item));
      }
      return List(std::move(items));
    }
    case syntax::Constant::Kind::kObject: {
      Pairs pairs;
      pairs.reserve(constant.pairs.size());
      for (const auto& [key, item] : constant.pairs) {
        pairs.emplace_back(key, Of(item));
      }
      return Object(std::move(pairs));
    }
  }
  return Null();
}

const Value* absl_nullable Value::Get(std::string_view key) const {
  if (kind_ != Kind::kObject) {
    return nullptr;
  }
  for (const auto& [name, value] : pairs()) {
    if (name == key) {
      return &value;
    }
  }
  return nullptr;
}

bool operator==(const Value& left, const Value& right) {
  if (CountsAsNumber(left) && CountsAsNumber(right)) {
    return NumericEqual(left, right);
  }
  if (left.kind() != right.kind()) {
    return false;
  }
  switch (left.kind()) {
    case Value::Kind::kNull:
      return true;
    case Value::Kind::kBool:
      return left.boolean() == right.boolean();
    case Value::Kind::kInteger:
      return left.integer() == right.integer();
    case Value::Kind::kDouble:
      return left.number() == right.number();
    case Value::Kind::kTypedInteger:
      return left.magnitude() == right.magnitude() &&
             left.negative() == right.negative();
    case Value::Kind::kTypedFloat:
      return left.number() == right.number();
    case Value::Kind::kString:
    case Value::Kind::kRegex:
    case Value::Kind::kBytes:
      return left.text() == right.text();
    case Value::Kind::kList:
      if (left.list_size() != right.list_size()) {
        return false;
      }
      for (size_t index = 0; index < left.list_size(); ++index) {
        if (left.list_at(index) != right.list_at(index)) {
          return false;
        }
      }
      return true;
    case Value::Kind::kObject: {
      if (left.pairs().size() != right.pairs().size()) {
        return false;
      }
      // By key, not by order: two objects with the same pairs written in a
      // different order are the same value, as they are in the reference.
      for (const auto& [key, value] : left.pairs()) {
        const Value* other = right.Get(key);
        if (other == nullptr || !(*other == value)) {
          return false;
        }
      }
      return true;
    }
    case Value::Kind::kDuration:
      return left.duration() == right.duration();
    case Value::Kind::kTime:
      return left.time() == right.time();
    case Value::Kind::kChunk:
      return left.chunk() == right.chunk();
    case Value::Kind::kHost:
      return left.host().Equals(right.host());
  }
  return false;
}

std::unique_ptr<HostBridge> NativeHostBridge() {
  return std::make_unique<NativeBridge>();
}

bool HostBridge::CanPassChunkObject(const data::Chunk& chunk,
                                    std::string_view declared_type) const {
  return chunk.HasObject() && chunk.data.empty() && chunk.ref.empty() &&
         chunk.Validate().ok() &&
         !vocabulary::TypeNames().contains(Canonical(declared_type)) &&
         chunk.object->tag() == declared_type &&
         chunk.GetMimetype() == chunk.object->mimetype();
}

// --- Reading values ----------------------------------------------------------

std::optional<Value> HostObject::FindField(std::string_view name) const {
  Value found = Field(name);
  return found.IsNull() ? std::nullopt : std::optional<Value>(std::move(found));
}

std::optional<Value> HostObject::FindElement(const Value& key) const {
  if (key.kind() == Value::Kind::kString) {
    return FindField(key.text());
  }
  Value found = Element(key);
  return found.IsNull() ? std::nullopt : std::optional<Value>(std::move(found));
}

std::optional<Value> LookupOptional(const Value& value, const Value& key) {
  const Value* base = &value;
  if (value.is_option()) {
    base = value.Get("value");
    if (base == nullptr) {
      return std::nullopt;
    }
  }
  if (base->kind() == Value::Kind::kObject &&
      key.kind() == Value::Kind::kString) {
    const Value* found = base->Get(key.text());
    return found == nullptr ? std::nullopt : std::optional<Value>(*found);
  }
  if (base->kind() == Value::Kind::kList &&
      (ExactInt64(key).has_value() || key.kind() == Value::Kind::kBool)) {
    std::int64_t at = key.kind() == Value::Kind::kBool
                          ? static_cast<std::int64_t>(key.boolean())
                          : *ExactInt64(key);
    if (at < 0) {
      at += static_cast<std::int64_t>(base->list_size());
    }
    if (at >= 0 && at < static_cast<std::int64_t>(base->list_size())) {
      return base->list_at(static_cast<size_t>(at));
    }
  }
  if (base->kind() == Value::Kind::kHost) {
    return key.kind() == Value::Kind::kString
               ? base->host().FindField(key.text())
               : base->host().FindElement(key);
  }
  return std::nullopt;
}

absl::StatusOr<Value> LookupChecked(const Value& value, const Value& key) {
  if (value.is_option() && key.kind() == Value::Kind::kString &&
      key.text() == "value" && value.Get("value") == nullptr) {
    return absl::FailedPreconditionError(
        "An absent option has no value; check its has_value flag before "
        "reading "
        "value.");
  }
  return Lookup(value, key);
}

Value Lookup(const Value& value, const Value& key) {
  switch (value.kind()) {
    case Value::Kind::kNull:
      return Value::Null();
    case Value::Kind::kObject: {
      if (key.kind() != Value::Kind::kString) {
        return Value::Null();
      }
      const Value* found = value.Get(key.text());
      return found == nullptr ? Value::Null() : *found;
    }
    case Value::Kind::kList: {
      if (!ExactInt64(key).has_value() && key.kind() != Value::Kind::kBool) {
        return Value::Null();
      }
      const size_t size = value.list_size();
      auto at = key.kind() == Value::Kind::kBool
                    ? static_cast<std::int64_t>(key.boolean())
                    : *ExactInt64(key);
      if (at < 0) {
        at += static_cast<std::int64_t>(size);
      }
      if (at < 0 || at >= static_cast<std::int64_t>(size)) {
        return Value::Null();
      }
      return value.list_at(static_cast<size_t>(at));
    }
    case Value::Kind::kHost:
      if (key.kind() == Value::Kind::kString) {
        return value.host().Field(key.text());
      }
      return value.host().Element(key);
    default:
      // A string is not a container of values here: `text.length` is nothing,
      // and answering nothing is what lets a flow ask without checking first.
      return Value::Null();
  }
}

bool Truthy(const Value& value) {
  switch (value.kind()) {
    case Value::Kind::kNull:
      return false;
    case Value::Kind::kBool:
      return value.boolean();
    case Value::Kind::kInteger:
      return value.integer() != 0;
    case Value::Kind::kTypedInteger:
      return value.magnitude() != 0;
    case Value::Kind::kDouble:
    case Value::Kind::kTypedFloat:
      return value.number() != 0.0;
    case Value::Kind::kString:
    case Value::Kind::kRegex:
    case Value::Kind::kBytes:
      return !value.text().empty();
    case Value::Kind::kList:
      return value.list_size() != 0;
    case Value::Kind::kObject:
      return !value.pairs().empty();
    case Value::Kind::kHost:
      return value.host().Truthy();
    default:
      // A duration, an instant and a chunk are objects in the reference, and an
      // object with no `__bool__` is true. Zero is a length, not a nothing.
      return true;
  }
}

std::string AsText(const Value& value) {
  switch (value.kind()) {
    case Value::Kind::kNull:
      return {};
    case Value::Kind::kString:
    case Value::Kind::kRegex:
    case Value::Kind::kBytes:
      return value.text();
    case Value::Kind::kBool:
      return value.boolean() ? "true" : "false";
    case Value::Kind::kInteger:
      return absl::StrCat(value.integer());
    case Value::Kind::kTypedInteger:
      return IntegerText(value.magnitude(), value.negative());
    case Value::Kind::kDouble:
    case Value::Kind::kTypedFloat:
      return FormatDouble(value.number());
    case Value::Kind::kDuration:
      return DurationText(value.duration());
    case Value::Kind::kTime:
      return TimeText(value.time());
    case Value::Kind::kChunk:
      // The payload, not a description of the wrapper: a chunk in a flow is a
      // value that has not been decoded yet, and asking for its text is asking
      // for what it holds.
      return value.chunk().data;
    case Value::Kind::kHost:
      return value.host().Text();
    case Value::Kind::kList:
    case Value::Kind::kObject:
      return JsonText(value);
  }
  return {};
}

Value AsNumber(const Value& value) {
  switch (value.kind()) {
    case Value::Kind::kBool:
      return Value::Integer(value.boolean() ? 1 : 0);
    case Value::Kind::kInteger:
    case Value::Kind::kDouble:
      return value;
    case Value::Kind::kTypedInteger: {
      const auto parsed = std::strtod(AsText(value).c_str(), nullptr);
      return Value::Double(parsed);
    }
    case Value::Kind::kTypedFloat:
      return Value::Double(value.number());
    case Value::Kind::kDuration:
      return Value::Double(DurationSeconds(value.duration()));
    case Value::Kind::kTime: {
      const absl::StatusOr<std::int64_t> nanoseconds =
          TimeNanosecondsSinceEpoch(value.time());
      if (!nanoseconds.ok()) {
        return Value::Integer(0);
      }
      return Value::Double(static_cast<double>(*nanoseconds) / 1e9);
    }
    case Value::Kind::kString:
    case Value::Kind::kRegex:
    case Value::Kind::kBytes: {
      const std::string trimmed(absl::StripAsciiWhitespace(value.text()));
      if (trimmed.empty()) {
        return Value::Integer(0);
      }
      std::string_view digits = trimmed;
      if (absl::StartsWith(digits, "-")) {
        digits.remove_prefix(1);
      }
      const bool whole =
          !digits.empty() &&
          std::all_of(digits.begin(), digits.end(), absl::ascii_isdigit);
      char* end = nullptr;
      if (whole) {
        const long long parsed = std::strtoll(trimmed.c_str(), &end, 10);
        if (end != nullptr && *end == '\0') {
          return Value::Integer(parsed);
        }
      }
      const double parsed = std::strtod(trimmed.c_str(), &end);
      if (end == nullptr || *end != '\0') {
        return Value::Integer(0);
      }
      return Value::Double(parsed);
    }
    case Value::Kind::kNull:
      return Value::Integer(0);
    case Value::Kind::kList:
      return Value::Integer(static_cast<std::int64_t>(value.list_size()));
    case Value::Kind::kObject:
      return Value::Integer(static_cast<std::int64_t>(value.pairs().size()));
    case Value::Kind::kChunk:
      return Value::Integer(
          static_cast<std::int64_t>(value.chunk().data.size()));
    case Value::Kind::kHost: {
      const std::optional<size_t> size = value.host().Size();
      return Value::Integer(size.has_value() ? static_cast<std::int64_t>(*size)
                                             : 0);
    }
  }
  return Value::Integer(0);
}

std::optional<std::int64_t> ExactInt64(const Value& value) {
  const auto parts = IntegerParts(value);
  if (!parts.has_value() || parts->first > Maximum({64, true}, parts->second)) {
    return std::nullopt;
  }
  if (parts->second && parts->first == (absl::uint128(1) << 63)) {
    return std::numeric_limits<std::int64_t>::min();
  }
  const std::int64_t magnitude = static_cast<std::int64_t>(parts->first);
  return parts->second ? -magnitude : magnitude;
}

double AsDouble(const Value& value) {
  const Value number = AsNumber(value);
  return number.kind() == Value::Kind::kInteger
             ? static_cast<double>(number.integer())
             : number.number();
}

/// One hole's text, read as the hole said to read it.
Value AsHole(pattern::HoleType type, std::string_view text) {
  Value written = Value::String(std::string(text));
  switch (type) {
    case pattern::HoleType::kInt:
    case pattern::HoleType::kNumber:
      return AsNumber(written);
    case pattern::HoleType::kBool:
      // The matcher only ever hands `true` or `false` here, in some case.
      return Value::Bool(absl::EqualsIgnoreCase(text, "true"));
    case pattern::HoleType::kDuration:
      return Value::Duration(AsDuration(written));
    case pattern::HoleType::kTime:
      return Value::Time(AsTime(written));
    case pattern::HoleType::kJson:
      return AsJson(written);
    case pattern::HoleType::kString:
    case pattern::HoleType::kWord:
    case pattern::HoleType::kLine:
    case pattern::HoleType::kRest:
      return written;
  }
  return written;
}

namespace {

absl::StatusOr<Value> WithSpans(Value value, std::optional<size_t> offset,
                                SpanFields spans) {
  if (spans.offset.empty()) {
    return value;
  }
  if (spans.offset == "value") {
    return absl::InvalidArgumentError("Offset name must differ from 'value'.");
  }
  Value::Pairs fields;
  fields.emplace_back("value", std::move(value));
  if (offset.has_value() &&
      *offset > static_cast<size_t>(std::numeric_limits<std::int64_t>::max())) {
    return absl::ResourceExhaustedError("A capture offset exceeds int64.");
  }
  fields.emplace_back(std::string(spans.offset),
                      offset.has_value()
                          ? Value::Integer(static_cast<std::int64_t>(*offset))
                          : Value::Null());
  return Value::Object(std::move(fields));
}

}  // namespace

absl::StatusOr<Value> MatchPattern(std::string_view text,
                                   std::string_view subject, SpanFields spans) {
  const pattern::Compiled compiled = pattern::Compile(text);
  if (!compiled.ok()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "The pattern '", text, "' cannot be read: ", compiled.error));
  }
  return MatchCompiled(compiled.pattern, subject, spans);
}

absl::StatusOr<Value> MatchCompiled(const pattern::Pattern& compiled,
                                    std::string_view subject,
                                    SpanFields spans) {
  const std::optional<pattern::MatchResult> match =
      pattern::MatchWithSpans(compiled, subject);
  if (!match.has_value()) {
    return Value::Null();
  }
  const auto offset_of = [&](size_t byte) -> std::optional<size_t> {
    return spans.offset.empty()
               ? std::nullopt
               : std::optional<size_t>(Utf8Length(subject.substr(0, byte)));
  };

  if (!compiled.AllNamed()) {
    std::vector<Value> items;
    items.reserve(match->captures.size());
    for (size_t index = 0; index < match->captures.size(); ++index) {
      const auto& capture = match->captures[index];
      ABSL_ASSIGN_OR_RETURN(
          Value item,
          WithSpans(AsHole(compiled.holes[index].type, capture.text),
                    offset_of(capture.start), spans));
      items.push_back(std::move(item));
    }
    return Value::List(std::move(items));
  }
  Value::Pairs pairs;
  pairs.reserve(match->captures.size());
  for (size_t index = 0; index < match->captures.size(); ++index) {
    const pattern::Hole& hole = compiled.holes[index];
    const auto& capture = match->captures[index];
    ABSL_ASSIGN_OR_RETURN(Value item,
                          WithSpans(AsHole(hole.type, capture.text),
                                    offset_of(capture.start), spans));
    pairs.emplace_back(hole.name, std::move(item));
  }
  return Value::Object(std::move(pairs));
}

namespace {

absl::StatusOr<std::shared_ptr<const a11::internal::Regex>> RegexForLiteral(
    std::string_view literal, const PreparedExpressions* prepared) {
  if (prepared != nullptr) {
    const auto found = prepared->regexes.find(literal);
    if (found != prepared->regexes.end()) {
      return found->second;
    }
  }
  ABSL_ASSIGN_OR_RETURN(std::string expression, RegexExpression(literal));
  ABSL_ASSIGN_OR_RETURN(auto compiled, a11::internal::CompileRegex(expression));
  if (compiled.CaptureCount() > 32) {
    return absl::InvalidArgumentError("A regex may capture at most 32 groups.");
  }
  bool named = false;
  bool positional = false;
  for (size_t group = 1; group <= compiled.CaptureCount(); ++group) {
    named |= !compiled.CaptureName(group).empty();
    positional |= compiled.CaptureName(group).empty();
  }
  if (named && positional) {
    return absl::InvalidArgumentError(
        "Use either named or positional capture groups in one regex.");
  }
  return std::make_shared<const a11::internal::Regex>(std::move(compiled));
}

absl::StatusOr<Value> RegexCaptureValue(const a11::internal::Regex& regex,
                                        const a11::internal::RegexMatch& match,
                                        std::string_view subject,
                                        size_t base_byte, size_t base_chars,
                                        SpanFields spans) {
  const auto offset_of =
      [&](const a11::internal::RegexCapture& capture) -> std::optional<size_t> {
    if (spans.offset.empty() || !capture.offset.has_value()) {
      return std::nullopt;
    }
    return base_chars +
           Utf8Length(subject.substr(base_byte, *capture.offset - base_byte));
  };
  if (regex.CaptureCount() == 0) {
    const auto& capture = match.groups[0];
    ABSL_ASSIGN_OR_RETURN(Value value,
                          WithSpans(Value::String(std::string(*capture.text)),
                                    offset_of(capture), spans));
    Value::Pairs pair;
    pair.emplace_back("match", std::move(value));
    return Value::Object(std::move(pair));
  }
  if (!regex.CaptureName(1).empty()) {
    Value::Pairs pairs;
    pairs.reserve(regex.CaptureCount());
    for (size_t group = 1; group < match.groups.size(); ++group) {
      const auto& capture = match.groups[group];
      ABSL_ASSIGN_OR_RETURN(
          Value item, WithSpans(capture.text.has_value()
                                    ? Value::String(std::string(*capture.text))
                                    : Value::Null(),
                                offset_of(capture), spans));
      pairs.emplace_back(std::string(regex.CaptureName(group)),
                         std::move(item));
    }
    return Value::Object(std::move(pairs));
  }
  std::vector<Value> items;
  items.reserve(regex.CaptureCount());
  for (size_t group = 1; group < match.groups.size(); ++group) {
    const auto& capture = match.groups[group];
    ABSL_ASSIGN_OR_RETURN(
        Value item, WithSpans(capture.text.has_value()
                                  ? Value::String(std::string(*capture.text))
                                  : Value::Null(),
                              offset_of(capture), spans));
    items.push_back(std::move(item));
  }
  return Value::List(std::move(items));
}

}  // namespace

absl::StatusOr<Value> MatchRegexLiteral(std::string_view literal,
                                        std::string_view subject,
                                        const PreparedExpressions* prepared,
                                        SpanFields spans) {
  ABSL_ASSIGN_OR_RETURN(auto regex, RegexForLiteral(literal, prepared));
  ABSL_ASSIGN_OR_RETURN(auto match, regex->Find(subject));
  if (!match.has_value()) {
    return Value::Null();
  }
  return RegexCaptureValue(*regex, *match, subject, 0, 0, spans);
}

absl::StatusOr<std::vector<Value>> MatchAllRegexLiteral(
    std::string_view literal, std::string_view subject,
    const PreparedExpressions* prepared, SpanFields spans) {
  ABSL_ASSIGN_OR_RETURN(auto regex, RegexForLiteral(literal, prepared));
  std::vector<Value> results;
  size_t offset = 0;
  size_t counted_byte = 0;
  size_t counted_chars = 0;
  while (offset <= subject.size()) {
    ABSL_ASSIGN_OR_RETURN(auto match, regex->Find(subject, offset));
    if (!match.has_value()) {
      break;
    }
    if (results.size() >= 65536) {
      return absl::ResourceExhaustedError(
          "Too many regex matches in one value.");
    }
    if (!spans.offset.empty()) {
      counted_chars +=
          Utf8Length(subject.substr(counted_byte, match->start - counted_byte));
    }
    counted_byte = match->start;
    ABSL_ASSIGN_OR_RETURN(
        Value captured, RegexCaptureValue(*regex, *match, subject, counted_byte,
                                          counted_chars, spans));
    results.push_back(std::move(captured));
    offset = match->end;
    if (match->start == match->end) {
      if (offset == subject.size()) {
        break;
      }
      ++offset;
      while (offset < subject.size() && utf8::IsContinuation(subject[offset])) {
        ++offset;
      }
    }
    counted_chars +=
        Utf8Length(subject.substr(counted_byte, offset - counted_byte));
    counted_byte = offset;
  }
  return results;
}

namespace {

// SAX retains the decimal token when a JSON integer exceeds 64 bits. The DOM
// parser would turn that token into a double before Flow can check its width.
class ValueJsonSax final : public nlohmann::json_sax<nlohmann::json> {
 public:
  using Json = nlohmann::json;
  using string_t = Json::string_t;
  using binary_t = Json::binary_t;
  using number_integer_t = Json::number_integer_t;
  using number_unsigned_t = Json::number_unsigned_t;
  using number_float_t = Json::number_float_t;

  bool null() override { return Put(Value::Null()); }

  bool boolean(bool value) override { return Put(Value::Bool(value)); }

  bool number_integer(number_integer_t value) override {
    return Put(Value::Integer(value));
  }

  bool number_unsigned(number_unsigned_t value) override {
    return Put(value <= static_cast<std::uint64_t>(
                            std::numeric_limits<std::int64_t>::max())
                   ? Value::Integer(static_cast<std::int64_t>(value))
                   : Value::TypedInteger(value, false, 64, false));
  }

  bool number_float(number_float_t value, const string_t& raw) override {
    std::string_view digits = raw;
    if (!digits.empty() && digits.front() == '-') {
      digits.remove_prefix(1);
    }
    if (!digits.empty() && std::all_of(digits.begin(), digits.end(), IsDigit)) {
      const auto parts = ParseInteger(raw);
      if (!parts.ok()) {
        return Fail(parts.status());
      }
      const bool is_signed =
          parts->second || parts->first <= Maximum({128, true}, false);
      const auto integer = CheckedInteger(Value::String(raw), {128, is_signed});
      return integer.ok() ? Put(*integer) : Fail(integer.status());
    }
    if (!std::isfinite(value)) {
      return Fail(absl::OutOfRangeError("A JSON number is not finite."));
    }
    return Put(Value::Double(value));
  }

  bool string(string_t& value) override {
    return Put(Value::String(std::move(value)));
  }

  bool binary(binary_t& value) override {
    return Put(Value::Bytes(std::string(value.begin(), value.end())));
  }

  bool start_object(std::size_t /*elements*/) override {
    stack_.push_back(Frame{.object = true});
    return true;
  }

  bool key(string_t& value) override {
    stack_.back().key = std::move(value);
    return true;
  }

  bool end_object() override {
    auto pairs = std::move(stack_.back().pairs);
    stack_.pop_back();
    std::sort(pairs.begin(), pairs.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return Put(Value::Object(std::move(pairs)));
  }

  bool start_array(std::size_t /*elements*/) override {
    stack_.push_back(Frame{.object = false});
    return true;
  }

  bool end_array() override {
    auto items = std::move(stack_.back().items);
    stack_.pop_back();
    return Put(Value::List(std::move(items)));
  }

  bool parse_error(std::size_t /*position*/, const std::string& /*last_token*/,
                   const nlohmann::detail::exception& error) override {
    return Fail(Invalid(error.what()));
  }

  [[nodiscard]] const absl::Status& error() const { return error_; }

  Value Take() { return std::move(*root_); }

 private:
  struct Frame {
    bool object = false;
    Value::Pairs pairs;
    std::vector<Value> items;
    std::string key;
  };

  bool Fail(absl::Status error) {
    if (error_.ok()) {
      error_ = std::move(error);
    }
    return false;
  }

  bool Put(Value value) {
    if (stack_.empty()) {
      root_ = std::move(value);
    } else if (Frame& frame = stack_.back(); frame.object) {
      auto found = std::find_if(
          frame.pairs.begin(), frame.pairs.end(),
          [&](const auto& pair) { return pair.first == frame.key; });
      if (found == frame.pairs.end()) {
        frame.pairs.emplace_back(std::move(frame.key), std::move(value));
      } else {
        found->second = std::move(value);
      }
    } else {
      stack_.back().items.push_back(std::move(value));
    }
    return true;
  }

  std::vector<Frame> stack_;
  std::optional<Value> root_;
  absl::Status error_;
};

absl::StatusOr<Value> ReadJson(std::string_view text) {
  ValueJsonSax sax;
  if (!nlohmann::json::sax_parse(text, &sax)) {
    return sax.error().ok() ? Invalid("Invalid JSON.") : sax.error();
  }
  return sax.Take();
}

absl::StatusOr<Value> ReadMsgpack(std::string_view bytes) {
  ValueJsonSax sax;
  if (!nlohmann::json::sax_parse(bytes, &sax,
                                 nlohmann::json::input_format_t::msgpack)) {
    return sax.error().ok() ? Invalid("Invalid MessagePack.") : sax.error();
  }
  return sax.Take();
}

}  // namespace

Value AsJson(const Value& value) {
  if (!value.IsTextlike()) {
    return value;
  }
  const auto parsed = ReadJson(value.text());
  return parsed.ok() ? *parsed : value;
}

Value Truncate(const Value& value, std::int64_t size) {
  const std::int64_t kept = std::max<std::int64_t>(size, 0);
  switch (value.kind()) {
    case Value::Kind::kString:
      return Value::String(Utf8Slice(value.text(), 0, kept));
    case Value::Kind::kBytes:
      return Value::Bytes(value.text().substr(
          0, std::min<size_t>(value.text().size(), static_cast<size_t>(kept))));
    case Value::Kind::kObject: {
      const Value::Pairs& pairs = value.pairs();
      const auto take = std::min<std::ptrdiff_t>(
          static_cast<std::ptrdiff_t>(pairs.size()), kept);
      Value::Pairs head(pairs.begin(), pairs.begin() + take);
      return Value::Object(std::move(head));
    }
    case Value::Kind::kList: {
      const std::vector<Value>& items = value.items();
      const auto take = std::min<std::ptrdiff_t>(
          static_cast<std::ptrdiff_t>(items.size()), kept);
      std::vector<Value> head(items.begin(), items.begin() + take);
      return Value::List(std::move(head));
    }
    default:
      return value;
  }
}

std::string JsonText(const Value& value) {
  std::string out;
  AppendJson(value, out);
  return out;
}

// --- Times and durations -----------------------------------------------------

double DurationSeconds(absl::Duration value) {
  if (value == absl::InfiniteDuration()) {
    return std::numeric_limits<double>::infinity();
  }
  if (value == -absl::InfiniteDuration()) {
    return -std::numeric_limits<double>::infinity();
  }
  return absl::ToDoubleSeconds(value);
}

absl::Duration AsDuration(const Value& value) {
  if (value.kind() == Value::Kind::kDuration) {
    return value.duration();
  }
  if (value.IsTextlike()) {
    const std::optional<absl::Duration> parsed = ParseDuration(value.text());
    if (parsed.has_value()) {
      return *parsed;
    }
  }
  return SecondsDuration(AsDouble(value));
}

absl::Time AsTime(const Value& value) {
  if (value.kind() == Value::Kind::kTime) {
    return value.time();
  }
  if (value.IsTextlike()) {
    const std::optional<absl::Time> parsed = ParseTime(value.text());
    if (parsed.has_value()) {
      return *parsed;
    }
  }
  return absl::UnixEpoch() + SecondsDuration(AsDouble(value));
}

std::string DurationText(absl::Duration value, std::string_view spec) {
  if (value == absl::InfiniteDuration()) {
    return "forever";
  }
  if (value == -absl::InfiniteDuration()) {
    return "-forever";
  }
  // Counted in nanoseconds, which is what a duration is: `1500us + 500ns`
  // renders as `1500.5us`, and not as float arithmetic's opinion of it.
  const absl::StatusOr<std::int64_t> exact = DurationNanoseconds(value);
  if (!exact.ok()) {
    if (const auto seconds = vocabulary::DurationUnitSeconds(spec);
        seconds.has_value()) {
      return TrimNumber(absl::FDivDuration(value, absl::Seconds(*seconds)));
    }
    return absl::FormatDuration(value);
  }
  const std::int64_t total = *exact;
  if (const auto seconds = vocabulary::DurationUnitSeconds(spec);
      seconds.has_value()) {
    return TrimNumber(static_cast<double>(total) / (*seconds * 1e9));
  }
  if (total == 0) {
    return "0s";
  }
  const std::string sign = total < 0 ? "-" : "";
  std::uint64_t left = total < 0 ? static_cast<std::uint64_t>(-(total + 1)) + 1
                                 : static_cast<std::uint64_t>(total);
  std::string pieces;
  bool coarse = false;
  const auto units = vocabulary::DurationUnits();
  for (auto at = units.rbegin(); at != units.rend(); ++at) {
    const auto unit = *at;
    const double seconds = *vocabulary::DurationUnitSeconds(unit);
    // Microseconds of an hour are noise; microseconds of a millisecond and a
    // half are the value. So the fine units are dropped only once a whole
    // second or more has already been written.
    if ((unit == "us" || unit == "ns") && coarse) {
      break;
    }
    if (seconds >= 1.0 && !pieces.empty()) {
      coarse = true;
    }
    const auto step = static_cast<std::int64_t>(std::llround(seconds * 1e9));
    const std::uint64_t count = left / static_cast<std::uint64_t>(step);
    if (count != 0) {
      absl::StrAppend(&pieces, count, unit);
      left -= count * static_cast<std::uint64_t>(step);
    }
    if (left <= 0) {
      break;
    }
  }
  return absl::StrCat(sign, pieces.empty() ? "0s" : pieces);
}

std::string TimeText(absl::Time value, std::string_view spec) {
  if (value == absl::InfiniteFuture()) {
    return "infinite-future";
  }
  if (value == absl::InfinitePast()) {
    return "infinite-past";
  }
  const absl::StatusOr<std::int64_t> nanoseconds =
      TimeNanosecondsSinceEpoch(value);
  if (spec == "epoch") {
    return TrimNumber(nanoseconds.ok() ? static_cast<double>(*nanoseconds) / 1e9
                                       : 0.0);
  }
  if (!spec.empty()) {
    return absl::FormatTime(spec, value, absl::UTCTimeZone());
  }
  const bool whole = nanoseconds.ok() && *nanoseconds % 1000000000 == 0;
  return absl::FormatTime(whole ? "%Y-%m-%dT%H:%M:%SZ" : "%Y-%m-%dT%H:%M:%E6SZ",
                          value, absl::UTCTimeZone());
}

// --- Formatting --------------------------------------------------------------

namespace {

/// A value with a `%(SPEC)` applied.
///
/// Only times and durations have anything a spec could mean -- printf's own
/// flags and precision cover the rest -- so anything else is handed on
/// untouched rather than a spec being invented for it.
Value WithSpec(const Value& value, std::string_view spec) {
  if (value.kind() == Value::Kind::kDuration) {
    return Value::String(DurationText(value.duration(), spec));
  }
  if (value.kind() == Value::Kind::kTime) {
    return Value::String(TimeText(value.time(), spec));
  }
  return value;
}

/// One value through one printf conversion, coercing rather than failing.
std::string Printf(const Value& value, std::string_view flags,
                   std::string_view width,
                   std::optional<std::string_view> precision, char conversion) {
  if (conversion == 'i') {
    conversion = 'd';  // printf's synonym for the same.
  }
  const bool numeric =
      absl::StrContains(std::string_view("difeEgGxXo"), conversion);
  std::string pattern = "%";
  for (const char flag : flags) {
    // Only left alignment affects a string conversion.
    if (!numeric && flag != '-') {
      continue;
    }
    pattern.push_back(flag);
  }
  absl::StrAppend(&pattern, width);
  if (precision.has_value()) {
    absl::StrAppend(&pattern, ".", *precision);
  }
  std::string out(64, '\0');
  int written = 0;
  if (conversion == 'd' || conversion == 'x' || conversion == 'X' ||
      conversion == 'o') {
    absl::StrAppend(&pattern, "ll", std::string_view(&conversion, 1));
    const auto number = static_cast<long long>(AsDouble(value));
    written = std::snprintf(out.data(), out.size(), pattern.c_str(), number);
    if (written >= static_cast<int>(out.size())) {
      out.resize(static_cast<size_t>(written) + 1);
      written = std::snprintf(out.data(), out.size(), pattern.c_str(), number);
    }
  } else if (numeric) {
    pattern.push_back(conversion);
    const double number = AsDouble(value);
    written = std::snprintf(out.data(), out.size(), pattern.c_str(), number);
    if (written >= static_cast<int>(out.size())) {
      out.resize(static_cast<size_t>(written) + 1);
      written = std::snprintf(out.data(), out.size(), pattern.c_str(), number);
    }
  } else {
    pattern.push_back('s');
    const std::string text = AsText(value);
    out.clear();
    if (!absl::FormatUntyped(&out, absl::UntypedFormatSpec(pattern),
                             {absl::FormatArg(text)})) {
      return text;
    }
    return out;
  }
  if (written < 0) {
    return AsText(value);
  }
  out.resize(static_cast<size_t>(written));
  return out;
}

}  // namespace

namespace {
void VisitFormatParts(std::string_view text,
                      absl::FunctionRef<void(FormatPart&&)> emit) {
  std::string out;
  const auto flush = [&] {
    if (!out.empty()) {
      emit(FormatPart{.text = std::move(out),
                      .index = 0,
                      .spec = {},
                      .flags = {},
                      .width = {},
                      .precision = {},
                      .conversion = 0});
      out.clear();
    }
  };
  size_t at = 0;
  size_t next = 0;
  while (at < text.size()) {
    if (text[at] != '%') {
      out.push_back(text[at++]);
      continue;
    }
    if (at + 1 < text.size() && text[at + 1] == '%') {
      out.push_back('%');
      at += 2;
      continue;
    }
    // `%[N$][(spec)][flags][width][.precision]conversion`: printf's own shape
    // with one addition, the parenthesised spec.
    size_t cursor = at + 1;
    std::optional<size_t> chosen;
    const size_t digits = cursor;
    while (cursor < text.size() && IsDigit(text[cursor])) {
      ++cursor;
    }
    if (cursor > digits && cursor < text.size() && text[cursor] == '$') {
      chosen = static_cast<size_t>(std::strtoll(
          std::string(text.substr(digits, cursor - digits)).c_str(), nullptr,
          10));
      ++cursor;
    } else {
      cursor = at + 1;
    }
    std::string_view spec;
    if (cursor < text.size() && text[cursor] == '(') {
      const size_t closes = text.find(')', cursor);
      if (closes == std::string::npos) {
        out.push_back('%');
        ++at;
        continue;
      }
      spec = std::string_view(text).substr(cursor + 1, closes - cursor - 1);
      cursor = closes + 1;
    }
    const size_t flags = cursor;
    while (cursor < text.size() &&
           absl::StrContains(std::string_view("-+ 0#"), text[cursor])) {
      ++cursor;
    }
    const size_t width = cursor;
    while (cursor < text.size() && IsDigit(text[cursor])) {
      ++cursor;
    }
    const size_t width_end = cursor;
    std::optional<std::string_view> precision;
    if (cursor < text.size() && text[cursor] == '.') {
      const size_t began = ++cursor;
      while (cursor < text.size() && IsDigit(text[cursor])) {
        ++cursor;
      }
      if (cursor == began) {
        out.push_back('%');
        ++at;
        continue;
      }
      precision = std::string_view(text).substr(began, cursor - began);
    }
    if (cursor >= text.size() ||
        !absl::StrContains(std::string_view("sdifeEgGxXo"), text[cursor])) {
      // A `%` that starts nothing recognisable is left alone, so `"100% done"`
      // says what it looks like.
      out.push_back('%');
      ++at;
      continue;
    }
    const char conversion = text[cursor];
    const size_t index = chosen.has_value() ? *chosen - 1 : next;
    if (!chosen.has_value()) {
      ++next;
    }
    flush();
    FormatPart part;
    part.text = std::string(text.substr(at, cursor + 1 - at));
    part.index = index;
    part.spec = std::string(spec);
    part.flags = std::string(text.substr(flags, width - flags));
    part.width = std::string(text.substr(width, width_end - width));
    if (precision.has_value()) {
      part.precision = std::string(*precision);
    }
    part.conversion = conversion;
    emit(std::move(part));
    at = cursor + 1;
  }
  flush();
}

void RenderFormatPart(std::string& out, const FormatPart& part,
                      absl::Span<const Value> arguments) {
  if (part.conversion == 0 || part.index >= arguments.size()) {
    out += part.text;
    return;
  }
  Value value = arguments[part.index];
  if (!part.spec.empty()) {
    value = WithSpec(value, part.spec);
  }
  const auto precision = part.precision.has_value()
                             ? std::optional<std::string_view>(*part.precision)
                             : std::nullopt;
  out += Printf(value, part.flags, part.width, precision, part.conversion);
}
}  // namespace

FormatTemplate CompileStrformat(std::string_view text) {
  FormatTemplate parts;
  VisitFormatParts(
      text, [&](FormatPart&& part) { parts.push_back(std::move(part)); });
  return parts;
}

std::string StrformatCompiled(const FormatTemplate& parts,
                              absl::Span<const Value> arguments) {
  std::string out;
  for (const auto& part : parts) {
    RenderFormatPart(out, part, arguments);
  }
  return out;
}

std::string Strformat(const Value& format, absl::Span<const Value> arguments) {
  std::string out;
  const auto text = AsText(format);
  VisitFormatParts(
      text, [&](FormatPart&& part) { RenderFormatPart(out, part, arguments); });
  return out;
}

// --- Builtins ----------------------------------------------------------------

namespace {

const Value& Argument(absl::Span<const Value> arguments, size_t index) {
  static const Value kMissing;
  return index < arguments.size() ? arguments[index] : kMissing;
}

/// Whether `container` holds `member`, as `in` and `contains` decide it.
bool Contains(const Value& container, const Value& member) {
  switch (container.kind()) {
    case Value::Kind::kObject:
      return member.kind() == Value::Kind::kString &&
             container.Get(member.text()) != nullptr;
    case Value::Kind::kList:
      for (size_t index = 0; index < container.list_size(); ++index) {
        if (container.list_at(index) == member) {
          return true;
        }
      }
      return false;
    case Value::Kind::kString:
    case Value::Kind::kBytes:
      return absl::StrContains(container.text(), AsText(member));
    default:
      return false;
  }
}

/// The endings `startswith`/`endswith` were given: one, or a list of them.
///
/// A list of candidates is one question, not three: a piece that ends a
/// sentence ends with any of `[".", "?", "!"]`.
std::vector<std::string> Endings(const Value& value) {
  std::vector<std::string> options;
  if (value.kind() == Value::Kind::kList) {
    for (const Value& item : value.items()) {
      options.push_back(AsText(item));
    }
    return options;
  }
  options.push_back(AsText(value));
  return options;
}

absl::StatusOr<std::string> RegexReplacement(
    std::string_view replacement, const a11::internal::Regex& regex,
    const a11::internal::RegexMatch& match) {
  std::string result;
  for (size_t at = 0; at < replacement.size(); ++at) {
    if (replacement[at] != '$' || at + 1 == replacement.size()) {
      result.push_back(replacement[at]);
      continue;
    }
    const char next = replacement[at + 1];
    if (next == '$') {
      result.push_back('$');
      ++at;
      continue;
    }
    size_t group = 0;
    if (next == '{') {
      const size_t end = replacement.find('}', at + 2);
      if (end == std::string_view::npos || end == at + 2) {
        return Invalid("A named regex replacement needs ${name}.");
      }
      const std::string_view name = replacement.substr(at + 2, end - at - 2);
      group = regex.CaptureCount() + 1;
      for (size_t candidate = 1; candidate <= regex.CaptureCount();
           ++candidate) {
        if (regex.CaptureName(candidate) == name) {
          group = candidate;
          break;
        }
      }
      at = end;
    } else if (next >= '0' && next <= '9') {
      group = static_cast<size_t>(next - '0');
      ++at;
      if (at + 1 < replacement.size() && replacement[at + 1] >= '0' &&
          replacement[at + 1] <= '9') {
        group = group * 10 + static_cast<size_t>(replacement[++at] - '0');
      }
    } else {
      result.push_back('$');
      continue;
    }
    if (group > regex.CaptureCount()) {
      return Invalid("Regex replacement names a missing capture group.");
    }
    if (match.groups[group].text.has_value()) {
      result.append(*match.groups[group].text);
    }
  }
  return result;
}

absl::StatusOr<Value> RegexSplit(std::string_view source,
                                 std::string_view literal,
                                 const PreparedExpressions* prepared) {
  ABSL_ASSIGN_OR_RETURN(auto regex, RegexForLiteral(literal, prepared));
  std::vector<Value> pieces;
  size_t cursor = 0;
  size_t emitted_through = 0;
  while (cursor <= source.size()) {
    ABSL_ASSIGN_OR_RETURN(auto match, regex->Find(source, cursor));
    if (!match.has_value()) {
      break;
    }
    if (pieces.size() >= 65536) {
      return absl::ResourceExhaustedError(
          "Too many regex splits in one value.");
    }
    pieces.push_back(Value::String(std::string(
        source.substr(emitted_through, match->start - emitted_through))));
    emitted_through = match->end;
    cursor = match->end;
    if (match->start == match->end) {
      if (cursor == source.size()) {
        break;
      }
      ++cursor;
      while (cursor < source.size() && utf8::IsContinuation(source[cursor])) {
        ++cursor;
      }
    }
  }
  pieces.push_back(Value::String(std::string(source.substr(emitted_through))));
  return Value::List(std::move(pieces));
}

absl::StatusOr<Value> RegexReplace(std::string_view source,
                                   std::string_view literal,
                                   std::string_view replacement,
                                   const PreparedExpressions* prepared) {
  ABSL_ASSIGN_OR_RETURN(auto regex, RegexForLiteral(literal, prepared));
  std::string result;
  size_t cursor = 0;
  size_t emitted_through = 0;
  size_t matches = 0;
  while (cursor <= source.size()) {
    ABSL_ASSIGN_OR_RETURN(auto match, regex->Find(source, cursor));
    if (!match.has_value()) {
      break;
    }
    if (++matches > 65536) {
      return absl::ResourceExhaustedError(
          "Too many regex replacements in one value.");
    }
    result.append(
        source.substr(emitted_through, match->start - emitted_through));
    ABSL_ASSIGN_OR_RETURN(std::string inserted,
                          RegexReplacement(replacement, *regex, *match));
    result.append(inserted);
    emitted_through = match->end;
    cursor = match->end;
    if (match->start == match->end) {
      if (cursor == source.size()) {
        break;
      }
      ++cursor;
      while (cursor < source.size() && utf8::IsContinuation(source[cursor])) {
        ++cursor;
      }
    }
  }
  result.append(source.substr(emitted_through));
  return Value::String(std::move(result));
}

}  // namespace

absl::StatusOr<Value> CallBuiltin(std::string_view name,
                                  absl::Span<const Value> arguments,
                                  HostBridge* absl_nullable bridge,
                                  const PreparedExpressions* prepared) {
  if (name.starts_with("std::")) {
    name.remove_prefix(5);
  }
  const Value& first = Argument(arguments, 0);
  SpanFields spans;
  if (name == "match" || name == "matches") {
    if (arguments.size() < 2 || arguments.size() > 3) {
      return Invalid("A match needs a pattern, text and optional offset name.");
    }
    if (first.kind() == Value::Kind::kBytes ||
        arguments[1].kind() == Value::Kind::kBytes) {
      return Invalid("Regex matching needs UTF-8 text.");
    }
    if (arguments.size() == 3) {
      const Value& field = arguments[2];
      if (field.IsNull()) {
        // Null leaves capture values unchanged.
      } else if (field.kind() != Value::Kind::kString || field.text().empty()) {
        return Invalid("A span field name must be a nonempty string or null.");
      } else {
        spans.offset = field.text();
      }
    }
  }
  if (prepared != nullptr && first.kind() == Value::Kind::kString) {
    if (name == "match") {
      const auto cached = prepared->patterns.find(first.text());
      if (cached != prepared->patterns.end()) {
        return MatchCompiled(cached->second, AsText(Argument(arguments, 1)),
                             spans);
      }
    }
  }

  if (vocabulary::TypeNames().contains(name) && name != "stream") {
    if (arguments.size() != 1) {
      return Invalid("A conversion requires exactly one value.");
    }
    syntax::TypeExpression type;
    type.name = name;
    return Coerce(first, type,
                  CoerceContext{.bridge = bridge, .shapes = nullptr});
  }
  if (name == "match" || name == "matches") {
    const std::string subject = AsText(arguments[1]);
    if (first.kind() == Value::Kind::kRegex) {
      if (name == "matches") {
        ABSL_ASSIGN_OR_RETURN(
            auto found,
            MatchAllRegexLiteral(first.text(), subject, prepared, spans));
        return Value::List(std::move(found));
      }
      return MatchRegexLiteral(first.text(), subject, prepared, spans);
    }
    if (name == "matches") {
      return Invalid("std::matches requires a regex literal.");
    }
    return MatchPattern(AsText(first), subject, spans);
  }
  if (name == "strformat") {
    if (!first.IsTextlike()) {
      return Invalid("strformat needs a text or byte format.");
    }
    const FormatTemplate* format = nullptr;
    FormatTemplate local;
    if (prepared != nullptr) {
      const auto cached = prepared->formats.find(first.text());
      if (cached != prepared->formats.end()) {
        format = &cached->second;
      }
    }
    if (format == nullptr) {
      local = CompileStrformat(first.text());
      format = &local;
    }
    const auto values = arguments.subspan(1);
    const bool bytes = first.kind() == Value::Kind::kBytes;
    for (const FormatPart& part : *format) {
      if (part.conversion != 's' || part.index >= values.size()) {
        continue;
      }
      const bool argument_bytes =
          values[part.index].kind() == Value::Kind::kBytes;
      if ((bytes && !argument_bytes) || (!bytes && argument_bytes)) {
        return Invalid(
            "A %s format argument must match the format's text or byte type.");
      }
    }
    std::string written = StrformatCompiled(*format, values);
    if (bytes) {
      return Value::Bytes(std::move(written));
    }
    if (!utf8::IsValid(written)) {
      return Invalid("strformat produced invalid UTF-8 text.");
    }
    return Value::String(std::move(written));
  }
  if (name == "now") {
    return Value::Time(a11::Now());
  }
  if (name == "infinite_future" || name == "infnite_future") {
    if (!arguments.empty()) {
      return Invalid("This time constant takes no arguments.");
    }
    return Value::Time(absl::InfiniteFuture());
  }
  if (name == "infinite_past") {
    if (!arguments.empty()) {
      return Invalid("This time constant takes no arguments.");
    }
    return Value::Time(absl::InfinitePast());
  }
  if (name == "infinite_duration") {
    if (!arguments.empty()) {
      return Invalid("This duration constant takes no arguments.");
    }
    return Value::Duration(absl::InfiniteDuration());
  }
  if (name == "zero_duration") {
    if (!arguments.empty()) {
      return Invalid("This duration constant takes no arguments.");
    }
    return Value::Duration(absl::ZeroDuration());
  }
  if (name == "parse_duration" || name == "parse_time") {
    if (arguments.size() != 1 || !first.IsTextlike()) {
      return Invalid("A checked time parser requires one text value.");
    }
    if (name == "parse_duration") {
      const auto parsed = ParseDuration(first.text());
      return parsed.has_value()
                 ? absl::StatusOr<Value>(Value::Duration(*parsed))
                 : absl::StatusOr<Value>(
                       Invalid("Cannot parse duration text."));
    }
    const auto parsed = ParseTime(first.text());
    return parsed.has_value()
               ? absl::StatusOr<Value>(Value::Time(*parsed))
               : absl::StatusOr<Value>(Invalid("Cannot parse time text."));
  }
  if (name == "floor" || name == "ceil" || name == "round") {
    if (arguments.size() != 1 || !first.IsNumber()) {
      return Invalid("A rounding function requires one number.");
    }
    if (IntegerParts(first).has_value()) {
      return first;
    }
    const double input = first.number();
    if (!std::isfinite(input)) {
      return Invalid("A rounding function requires a finite number.");
    }
    const double rounded = name == "floor"  ? std::floor(input)
                           : name == "ceil" ? std::ceil(input)
                                            : std::round(input);
    if (first.kind() == Value::Kind::kTypedFloat) {
      return Value::TypedFloat(rounded, first.numeric_bits());
    }
    Value result = Value::Double(rounded);
    return first.is_legacy_number() ? Value::LegacyNumber(std::move(result))
                                    : result;
  }
  if (name == "nanoseconds" || name == "microseconds" ||
      name == "milliseconds" || name == "seconds" || name == "minutes" ||
      name == "hours") {
    if (arguments.size() != 1) {
      return Invalid("A duration unit requires one value.");
    }
    if (first.kind() == Value::Kind::kDuration) {
      const absl::Duration duration = first.duration();
      if (duration == absl::InfiniteDuration() ||
          duration == -absl::InfiniteDuration()) {
        return absl::OutOfRangeError(
            "An infinite duration has no finite count.");
      }
      std::int64_t count;
      absl::Duration minimum;
      absl::Duration maximum;
      absl::Duration quantum;
      if (name == "nanoseconds") {
        count = absl::ToInt64Nanoseconds(duration);
        minimum = absl::Nanoseconds(std::numeric_limits<std::int64_t>::min());
        maximum = absl::Nanoseconds(std::numeric_limits<std::int64_t>::max());
        quantum = absl::Nanoseconds(1);
      } else if (name == "microseconds") {
        count = absl::ToInt64Microseconds(duration);
        minimum = absl::Microseconds(std::numeric_limits<std::int64_t>::min());
        maximum = absl::Microseconds(std::numeric_limits<std::int64_t>::max());
        quantum = absl::Microseconds(1);
      } else if (name == "milliseconds") {
        count = absl::ToInt64Milliseconds(duration);
        minimum = absl::Milliseconds(std::numeric_limits<std::int64_t>::min());
        maximum = absl::Milliseconds(std::numeric_limits<std::int64_t>::max());
        quantum = absl::Milliseconds(1);
      } else if (name == "minutes") {
        count = absl::ToInt64Minutes(duration);
        minimum = absl::Minutes(std::numeric_limits<std::int64_t>::min());
        maximum = absl::Minutes(std::numeric_limits<std::int64_t>::max());
        quantum = absl::Minutes(1);
      } else if (name == "hours") {
        count = absl::ToInt64Hours(duration);
        minimum = absl::Hours(std::numeric_limits<std::int64_t>::min());
        maximum = absl::Hours(std::numeric_limits<std::int64_t>::max());
        quantum = absl::Hours(1);
      } else {
        count = absl::ToInt64Seconds(duration);
        minimum = absl::Seconds(std::numeric_limits<std::int64_t>::min());
        maximum = absl::Seconds(std::numeric_limits<std::int64_t>::max());
        quantum = absl::Seconds(1);
      }
      if (duration <= minimum - quantum || duration >= maximum + quantum) {
        return absl::OutOfRangeError("Duration count exceeds i64 range.");
      }
      return Value::Integer(count);
    }
    if (!first.IsNumber()) {
      return Invalid("A duration unit requires a number or duration.");
    }
    absl::Duration duration;
    if (const auto parts = IntegerParts(first); parts.has_value()) {
      if (const auto count = ExactInt64(first); count.has_value()) {
        if (name == "nanoseconds") {
          duration = absl::Nanoseconds(*count);
        } else if (name == "microseconds") {
          duration = absl::Microseconds(*count);
        } else if (name == "milliseconds") {
          duration = absl::Milliseconds(*count);
        } else if (name == "seconds") {
          duration = absl::Seconds(*count);
        } else if (name == "minutes") {
          duration = absl::Minutes(*count);
        } else {
          duration = absl::Hours(*count);
        }
      } else {
        const absl::uint128 per_second = name == "nanoseconds"    ? 1000000000
                                         : name == "microseconds" ? 1000000
                                         : name == "milliseconds" ? 1000
                                                                  : 0;
        if (per_second == 0 ||
            parts->first / per_second > Maximum({64, true}, parts->second)) {
          return absl::OutOfRangeError("Duration overflow.");
        }
        const absl::uint128 whole = parts->first / per_second;
        const std::int64_t seconds =
            parts->second ? (whole == (absl::uint128(1) << 63)
                                 ? std::numeric_limits<std::int64_t>::min()
                                 : -static_cast<std::int64_t>(whole))
                          : static_cast<std::int64_t>(whole);
        const std::int64_t nanoseconds = static_cast<std::int64_t>(
            (parts->first % per_second) * (1000000000 / per_second));
        duration =
            absl::Seconds(seconds) +
            absl::Nanoseconds(parts->second ? -nanoseconds : nanoseconds);
      }
    } else {
      const double count = first.number();
      if (!std::isfinite(count)) {
        return Invalid("A duration unit requires a finite number.");
      }
      if (name == "nanoseconds") {
        duration = absl::Nanoseconds(count);
      } else if (name == "microseconds") {
        duration = absl::Microseconds(count);
      } else if (name == "milliseconds") {
        duration = absl::Milliseconds(count);
      } else if (name == "seconds") {
        duration = absl::Seconds(count);
      } else if (name == "minutes") {
        duration = absl::Minutes(count);
      } else {
        duration = absl::Hours(count);
      }
      if (count != 0 && duration == absl::ZeroDuration()) {
        return absl::OutOfRangeError("Duration underflow.");
      }
    }
    if (duration == absl::InfiniteDuration() ||
        duration == -absl::InfiniteDuration()) {
      return absl::OutOfRangeError("Duration overflow.");
    }
    return Value::Duration(duration);
  }
  if (name == "len") {
    switch (first.kind()) {
      case Value::Kind::kString:
        return Value::Integer(
            static_cast<std::int64_t>(Utf8Length(first.text())));
      case Value::Kind::kBytes:
        return Value::Integer(static_cast<std::int64_t>(first.text().size()));
      case Value::Kind::kList:
        return Value::Integer(static_cast<std::int64_t>(first.items().size()));
      case Value::Kind::kObject:
        return Value::Integer(static_cast<std::int64_t>(first.pairs().size()));
      case Value::Kind::kHost: {
        const std::optional<size_t> size = first.host().Size();
        return Value::Integer(
            size.has_value() ? static_cast<std::int64_t>(*size) : 0);
      }
      default:
        return Value::Integer(0);
    }
  }
  if (name == "lower") {
    std::string changed = absl::AsciiStrToLower(AsText(first));
    return first.kind() == Value::Kind::kBytes
               ? Value::Bytes(std::move(changed))
               : Value::String(std::move(changed));
  }
  if (name == "casefold") {
    if (first.kind() == Value::Kind::kBytes) {
      return Invalid("casefold needs UTF-8 text; decode bytes first.");
    }
    ABSL_ASSIGN_OR_RETURN(std::string folded, CasefoldUtf8(AsText(first)));
    return Value::String(std::move(folded));
  }
  if (name == "upper") {
    std::string changed = absl::AsciiStrToUpper(AsText(first));
    return first.kind() == Value::Kind::kBytes
               ? Value::Bytes(std::move(changed))
               : Value::String(std::move(changed));
  }
  if (name == "trim") {
    std::string changed(absl::StripAsciiWhitespace(AsText(first)));
    return first.kind() == Value::Kind::kBytes
               ? Value::Bytes(std::move(changed))
               : Value::String(std::move(changed));
  }
  if (name == "escape") {
    if (!first.IsTextlike() || arguments.size() != 1) {
      return Invalid("escape needs one text or byte value.");
    }
    const bool bytes = first.kind() == Value::Kind::kBytes;
    if (!bytes && !utf8::IsValid(first.text())) {
      return Invalid("escape needs valid UTF-8 text.");
    }
    return Value::String(EscapeLiteralBody(first.text(), bytes));
  }
  if (name == "unescape" || name == "unescape_bytes") {
    if (arguments.size() != 1 || first.kind() != Value::Kind::kString) {
      return Invalid("unescape needs one text value.");
    }
    const bool bytes = name == "unescape_bytes";
    EscapeResult decoded = DecodeLiteralBody(first.text(), bytes, false);
    if (decoded.failure.has_value()) {
      return Invalid(decoded.failure->message);
    }
    return bytes ? Value::Bytes(std::move(decoded.value))
                 : Value::String(std::move(decoded.value));
  }
  if (name == "hexencode") {
    if (arguments.size() != 1 || !first.IsTextlike()) {
      return Invalid("hexencode needs one text or byte value.");
    }
    return Value::String(absl::BytesToHexString(first.text()));
  }
  if (name == "hexdecode") {
    if (arguments.size() != 1 || first.kind() != Value::Kind::kString) {
      return Invalid("hexdecode needs one text value.");
    }
    std::string decoded;
    if (!absl::HexStringToBytes(first.text(), &decoded)) {
      return Invalid("hexdecode needs complete pairs of hex digits.");
    }
    return Value::Bytes(std::move(decoded));
  }
  // Base64, both alphabets, both ways.
  if (name == "b64encode") {
    return Value::String(absl::Base64Escape(AsText(first)));
  }
  if (name == "b64urlencode") {
    return Value::String(absl::WebSafeBase64Escape(AsText(first)));
  }
  if (name == "b64decode" || name == "b64urldecode") {
    const std::string encoded = AsText(first);
    std::string decoded;
    const bool ok = name == "b64decode"
                        ? absl::Base64Unescape(encoded, &decoded)
                        : absl::WebSafeBase64Unescape(encoded, &decoded);
    if (!ok) {
      return absl::InvalidArgumentError(
          absl::StrCat(name, " was given text that is not base64."));
    }
    return Value::Bytes(data::Bytes(std::move(decoded)));
  }
  if (name == "utf8encode") {
    return Value::Bytes(data::Bytes(AsText(first)));
  }
  if (name == "utf8decode") {
    const std::string decoded = AsText(first);
    if (!utf8::IsValid(decoded)) {
      return absl::InvalidArgumentError(
          "utf8decode was given bytes that are not valid UTF-8.");
    }
    return Value::String(decoded);
  }
  if (name == "keys") {
    std::vector<Value> keys;
    if (first.kind() == Value::Kind::kObject) {
      std::set<std::string> sorted;
      for (const auto& [key, unused] : first.pairs()) {
        sorted.insert(key);
      }
      for (const std::string& key : sorted) {
        keys.push_back(Value::String(key));
      }
    }
    return Value::List(std::move(keys));
  }
  if (name == "values") {
    std::vector<Value> found;
    if (first.kind() == Value::Kind::kObject) {
      std::vector<const std::pair<std::string, Value>*> ordered;
      for (const auto& pair : first.pairs()) {
        ordered.push_back(&pair);
      }
      std::sort(ordered.begin(), ordered.end(),
                [](const auto* left, const auto* right) {
                  return left->first < right->first;
                });
      for (const auto* pair : ordered) {
        found.push_back(pair->second);
      }
    } else if (first.kind() == Value::Kind::kList) {
      found = first.items();
    }
    return Value::List(std::move(found));
  }
  if (name == "join") {
    const Value& delimiter = Argument(arguments, 1);
    const bool bytes = delimiter.kind() == Value::Kind::kBytes;
    const std::string separator = AsText(delimiter);
    if (first.kind() != Value::Kind::kList) {
      if (bytes && first.kind() != Value::Kind::kBytes) {
        return Invalid("A byte join needs byte values.");
      }
      if (!bytes && first.kind() == Value::Kind::kBytes) {
        return Invalid("A text join needs text; decode bytes first.");
      }
      return bytes ? Value::Bytes(AsText(first)) : Value::String(AsText(first));
    }
    std::vector<std::string> pieces;
    pieces.reserve(first.items().size());
    for (const Value& item : first.items()) {
      if (bytes && item.kind() != Value::Kind::kBytes) {
        return Invalid("A byte join needs byte values.");
      }
      if (!bytes && item.kind() == Value::Kind::kBytes) {
        return Invalid("A text join needs text; decode bytes first.");
      }
      pieces.push_back(AsText(item));
    }
    std::string joined = absl::StrJoin(pieces, separator);
    if (bytes) {
      return Value::Bytes(std::move(joined));
    }
    if (!utf8::IsValid(joined)) {
      return Invalid("join produced invalid UTF-8 text.");
    }
    return Value::String(std::move(joined));
  }
  if (name == "split") {
    const Value& separator = Argument(arguments, 1);
    const bool bytes = first.kind() == Value::Kind::kBytes;
    if ((bytes && !separator.IsNull() &&
         separator.kind() != Value::Kind::kBytes) ||
        (!bytes && separator.kind() == Value::Kind::kBytes)) {
      return Invalid(
          "A split separator must match the input's text or byte type.");
    }
    const std::string text = AsText(first);
    if (separator.kind() == Value::Kind::kRegex) {
      if (bytes) {
        return Invalid("Regex splitting needs UTF-8 text.");
      }
      return RegexSplit(text, separator.text(), prepared);
    }
    std::vector<Value> pieces;
    const auto append = [&](std::string_view piece) {
      pieces.push_back(bytes ? Value::Bytes(std::string(piece))
                             : Value::String(std::string(piece)));
    };
    if (Truthy(separator)) {
      for (std::string_view piece : absl::StrSplit(text, AsText(separator))) {
        append(piece);
      }
    } else {
      // No separator splits on runs of whitespace and keeps nothing empty,
      // which is what `str.split()` with no argument does.
      for (std::string_view piece : absl::StrSplit(
               text, absl::ByAnyChar(" \t\n\r\f\v"), absl::SkipEmpty())) {
        append(piece);
      }
    }
    return Value::List(std::move(pieces));
  }
  if (name == "merge") {
    Value::Pairs merged;
    for (const Value& value : arguments) {
      if (value.kind() != Value::Kind::kObject) {
        continue;
      }
      for (const auto& [key, item] : value.pairs()) {
        auto found = std::find_if(
            merged.begin(), merged.end(),
            [&key](const auto& pair) { return pair.first == key; });
        if (found == merged.end()) {
          merged.emplace_back(key, item);
        } else {
          found->second = item;
        }
      }
    }
    return Value::Object(std::move(merged));
  }
  if (name == "contains") {
    const Value& member = Argument(arguments, 1);
    if ((first.kind() == Value::Kind::kBytes &&
         member.kind() != Value::Kind::kBytes) ||
        (first.kind() == Value::Kind::kString &&
         member.kind() == Value::Kind::kBytes)) {
      return Invalid("A substring must match the input's text or byte type.");
    }
    return Value::Bool(Contains(first, Argument(arguments, 1)));
  }
  if (name == "matches_pattern") {
    if (arguments.size() != 2 || arguments[1].kind() != Value::Kind::kRegex ||
        first.kind() == Value::Kind::kBytes) {
      return Invalid("std::matches_pattern needs text, then a regex literal.");
    }
    ABSL_ASSIGN_OR_RETURN(auto regex,
                          RegexForLiteral(arguments[1].text(), prepared));
    ABSL_ASSIGN_OR_RETURN(auto found, regex->Find(AsText(first)));
    return Value::Bool(found.has_value());
  }
  if (name == "startswith" || name == "endswith") {
    const Value& choices = Argument(arguments, 1);
    const auto matching = [&](const Value& choice) {
      return first.kind() == Value::Kind::kBytes
                 ? choice.kind() == Value::Kind::kBytes
                 : choice.kind() != Value::Kind::kBytes;
    };
    if (choices.kind() == Value::Kind::kList) {
      for (const Value& choice : choices.items()) {
        if (!matching(choice)) {
          return Invalid(
              "A prefix or suffix must match the input's text or byte type.");
        }
      }
    } else if (!matching(choices)) {
      return Invalid(
          "A prefix or suffix must match the input's text or byte type.");
    }
    const std::string text = AsText(first);
    const std::vector<std::string> options = Endings(Argument(arguments, 1));
    const bool front = name == "startswith";
    for (const std::string& option : options) {
      if (front ? absl::StartsWith(text, option)
                : absl::EndsWith(text, option)) {
        return Value::Bool(true);
      }
    }
    return Value::Bool(false);
  }
  if (name == "replace") {
    const bool bytes = first.kind() == Value::Kind::kBytes;
    const Value& old = Argument(arguments, 1);
    const Value& replacement = Argument(arguments, 2);
    if (bytes ? old.kind() != Value::Kind::kBytes ||
                    replacement.kind() != Value::Kind::kBytes
              : old.kind() == Value::Kind::kBytes ||
                    replacement.kind() == Value::Kind::kBytes) {
      return Invalid(
          "Replacement values must match the input's text or byte type.");
    }
    std::string text = AsText(first);
    if (old.kind() == Value::Kind::kRegex) {
      if (bytes) {
        return Invalid("Regex replacement needs UTF-8 text.");
      }
      return RegexReplace(text, Argument(arguments, 1).text(),
                          AsText(Argument(arguments, 2)), prepared);
    }
    const std::string from = AsText(Argument(arguments, 1));
    const std::string to = AsText(Argument(arguments, 2));
    if (from.empty()) {
      return bytes ? Value::Bytes(std::move(text))
                   : Value::String(std::move(text));
    }
    std::string out;
    size_t at = 0;
    while (true) {
      const size_t found = text.find(from, at);
      if (found == std::string::npos) {
        break;
      }
      out.append(text, at, found - at);
      out += to;
      at = found + from.size();
    }
    out.append(text, at, std::string::npos);
    return bytes ? Value::Bytes(std::move(out)) : Value::String(std::move(out));
  }
  if (name == "slice") {
    const auto start =
        static_cast<std::int64_t>(AsDouble(Argument(arguments, 1)));
    const Value& stop = Argument(arguments, 2);
    std::optional<std::int64_t> end;
    if (!stop.IsNull()) {
      end = static_cast<std::int64_t>(AsDouble(stop));
    }
    if (first.kind() == Value::Kind::kString) {
      return Value::String(Utf8Slice(first.text(), start, end));
    }
    if (first.kind() == Value::Kind::kBytes) {
      const auto length = static_cast<std::int64_t>(first.text().size());
      auto resolve = [length](std::int64_t at) {
        if (at < 0) {
          at += length;
        }
        return std::clamp<std::int64_t>(at, 0, length);
      };
      const std::int64_t from = resolve(start);
      const std::int64_t to = end.has_value() ? resolve(*end) : length;
      if (to <= from) {
        return Value::Bytes({});
      }
      return Value::Bytes(first.text().substr(static_cast<size_t>(from),
                                              static_cast<size_t>(to - from)));
    }
    if (first.kind() == Value::Kind::kList) {
      const auto length = static_cast<std::int64_t>(first.items().size());
      auto resolve = [length](std::int64_t at) {
        if (at < 0) {
          at += length;
        }
        return std::clamp<std::int64_t>(at, 0, length);
      };
      const std::int64_t from = resolve(start);
      const std::int64_t to = end.has_value() ? resolve(*end) : length;
      if (to <= from) {
        return Value::List({});
      }
      return Value::List(std::vector<Value>(first.items().begin() + from,
                                            first.items().begin() + to));
    }
    return first;
  }
  if (name == "to_chunk") {
    if (bridge == nullptr) {
      return Invalid(
          "to_chunk needs the host that knows how a value is written.");
    }
    ABSL_ASSIGN_OR_RETURN(
        data::Chunk chunk,
        bridge->ToChunk(first, AsText(Argument(arguments, 1))));
    return Value::Chunk(std::move(chunk));
  }
  if (name == "from_chunk") {
    // Anything already decoded is already what this asks for.
    if (first.kind() != Value::Kind::kChunk) {
      return first;
    }
    if (bridge == nullptr) {
      return Invalid(
          "from_chunk needs the host that knows how a value is read.");
    }
    return bridge->FromChunk(first.chunk());
  }
  return Invalid(absl::StrCat("Unknown function '", name, "'."));
}

namespace {

/// Expands a list for `...value`; other values contribute one item.
std::vector<Value> SpreadItems(const Value& value) {
  if (value.kind() == Value::Kind::kList) {
    return value.items();
  }
  if (value.IsNull()) {
    return {};
  }
  return {value};
}

/// The pairs `...value` contributes to an object literal.
///
/// A mapping gives its pairs, and a host object gives whatever it says its
/// fields are -- which is what lets a record that arrived as a registered type,
/// or as a shape, be spread into a new one. Anything else gives nothing: there
/// are no keys to take, and inventing one would be inventing data.
Value::Pairs SpreadPairs(const Value& value) {
  if (value.kind() == Value::Kind::kObject) {
    return value.pairs();
  }
  if (value.kind() == Value::Kind::kHost) {
    Value::Pairs pairs;
    // A host object has no way to list its fields, so this goes through its
    // text: a model renders as its JSON, which is exactly the mapping wanted.
    const Value decoded = AsJson(Value::String(AsText(value)));
    if (decoded.kind() == Value::Kind::kObject) {
      return decoded.pairs();
    }
    return pairs;
  }
  return {};
}

}  // namespace

// --- Coercion ----------------------------------------------------------------

namespace {

/// A field's value, or nothing where the value being coerced has none.
///
/// Reads out of a mapping and out of a host object alike: a value that arrived
/// as a registered type still has fields, and a shape built from one should not
/// have to be told which sort of thing it came from.
const Value* absl_nullable FieldOf(const Value& value, std::string_view name,
                                   Value& scratch) {
  if (value.kind() == Value::Kind::kObject) {
    return value.Get(name);
  }
  if (value.kind() == Value::Kind::kHost) {
    scratch = value.host().Field(name);
    return scratch.IsNull() ? nullptr : &scratch;
  }
  return nullptr;
}

/// How long a value is, for a range that bounds a length.
size_t Extent(const Value& value) {
  switch (value.kind()) {
    case Value::Kind::kString:
      return Utf8Length(value.text());
    case Value::Kind::kBytes:
      return value.text().size();
    case Value::Kind::kList:
      return value.items().size();
    case Value::Kind::kObject:
      return value.pairs().size();
    default:
      return 0;
  }
}

/// Whether a range bounds this type's *length* rather than its magnitude.
bool BoundsLength(std::string_view type) {
  return type == "string" || type == "text" || type == "bytes" ||
         type == "list" || type == "array" || type == "object" ||
         type == "json";
}

/// The number a bound is, as a double, which is enough for every bound there
/// is: a length is a count and a duration compares by its seconds.
double BoundNumber(const syntax::Constant& bound) {
  if (bound.kind == syntax::Constant::Kind::kDuration) {
    return DurationSeconds(bound.duration);
  }
  return bound.AsDouble();
}

/// What a value compares as against a range on a field of this type.
double Magnitude(const Value& value, std::string_view type) {
  if (BoundsLength(type)) {
    return static_cast<double>(Extent(value));
  }
  if (value.kind() == Value::Kind::kDuration) {
    return DurationSeconds(value.duration());
  }
  if (value.kind() == Value::Kind::kTime) {
    return absl::ToDoubleSeconds(value.time() - absl::UnixEpoch());
  }
  return AsDouble(value);
}

/// The value a constant is, for a default and for an allowed value.
Value OfConstant(const syntax::Constant& constant) {
  return Value::Of(constant);
}

absl::Status FieldError(std::string_view path, std::string_view what) {
  return absl::InvalidArgumentError(absl::StrCat(path, ": ", what));
}

/// One field of a shape, coerced and checked, with the path for a message.
absl::StatusOr<Value> CoerceField(const FieldPlan& field, const Value& given,
                                  const CoerceContext& context,
                                  std::string_view path);

/// `value` made a value of the type `field` gives, following a shape it names.
absl::StatusOr<Value> CoerceFieldType(const FieldPlan& field,
                                      const Value& given,
                                      const CoerceContext& context,
                                      std::string_view path) {
  if (field.type == "object" && field.syntax_type.has_value() &&
      !field.syntax_type->parameters.empty()) {
    auto converted = Coerce(given, *field.syntax_type, context);
    if (!converted.ok()) {
      return FieldError(path, std::string(converted.status().message()));
    }
    return converted;
  }
  // A shape the program declared: validated rather than handed off, and by name
  // rather than by tag, which is what makes it outrank one.
  if (!field.dto_name.empty() && context.shapes != nullptr) {
    const DtoPlan* nested = context.shapes->Dto(field.dto_name);
    if (nested != nullptr) {
      absl::StatusOr<Value> made = CoerceShape(*nested, given, context);
      if (!made.ok()) {
        return FieldError(path, std::string(made.status().message()));
      }
      return *std::move(made);
    }
  }
  if (field.type == "list" || field.type == "array") {
    std::vector<Value> items;
    if (given.kind() == Value::Kind::kList) {
      items = given.items();
    } else if (!given.IsNull()) {
      items.push_back(given);
    }
    if (!field.element.empty()) {
      const DtoPlan* element =
          field.element_dto_name.empty() || context.shapes == nullptr
              ? nullptr
              : context.shapes->Dto(field.element_dto_name);
      for (size_t index = 0; index < items.size(); ++index) {
        const std::string inner = absl::StrCat(path, "[", index, "]");
        if (element != nullptr) {
          absl::StatusOr<Value> made =
              CoerceShape(*element, items[index], context);
          if (!made.ok()) {
            return FieldError(inner, std::string(made.status().message()));
          }
          items[index] = *std::move(made);
          continue;
        }
        syntax::TypeExpression as;
        as.name = field.element;
        absl::StatusOr<Value> made = Coerce(items[index], as, context);
        if (!made.ok()) {
          return made.status();
        }
        items[index] = *std::move(made);
      }
    }
    return field.element.empty() ? Value::List(std::move(items))
                                 : Value::List(std::move(items), field.element);
  }
  syntax::TypeExpression as;
  as.name = field.type;
  return Coerce(given, as, context);
}

absl::StatusOr<Value> CoerceField(const FieldPlan& field, const Value& given,
                                  const CoerceContext& context,
                                  std::string_view path) {
  absl::StatusOr<Value> made = CoerceFieldType(field, given, context, path);
  if (!made.ok()) {
    return made;
  }
  const Value& held = *made;

  if (field.has_enumeration) {
    bool allowed = false;
    std::vector<std::string> spelled;
    for (const syntax::Constant& one : field.enumeration) {
      const Value candidate = OfConstant(one);
      spelled.push_back(AsText(candidate));
      if (candidate == held) {
        allowed = true;
      }
    }
    if (!allowed) {
      return FieldError(path,
                        absl::StrCat("'", AsText(held), "' is not one of ",
                                     absl::StrJoin(spelled, ", "), "."));
    }
  }
  if (field.has_pattern && held.IsTextlike()) {
    auto pattern = a11::internal::CompileRegex(field.pattern);
    if (!pattern.ok()) {
      return FieldError(path, pattern.status().message());
    }
    if (!pattern->PartialMatch(held.text())) {
      return FieldError(path,
                        absl::StrCat("'", held.text(), "' does not match '",
                                     field.pattern, "'."));
    }
  }
  if (!field.range.Empty()) {
    const bool length = BoundsLength(field.type);
    const double have = Magnitude(held, field.type);
    const std::string_view unit = length ? " long" : "";
    if (field.range.has_minimum &&
        have < BoundNumber(field.range.minimum) - 1e-9) {
      return FieldError(
          path, absl::StrCat(length ? "is " : "is ",
                             AsText(AsNumber(Value::Double(have))), unit,
                             ", and the least allowed is ",
                             AsText(OfConstant(field.range.minimum)), "."));
    }
    if (field.range.has_maximum &&
        have > BoundNumber(field.range.maximum) + 1e-9) {
      return FieldError(
          path, absl::StrCat("is ", AsText(AsNumber(Value::Double(have))), unit,
                             ", and the most allowed is ",
                             AsText(OfConstant(field.range.maximum)), "."));
    }
  }
  if (field.unique && held.kind() == Value::Kind::kList) {
    const std::vector<Value>& items = held.items();
    for (size_t index = 0; index < items.size(); ++index) {
      for (size_t other = index + 1; other < items.size(); ++other) {
        if (items[index] == items[other]) {
          return FieldError(path, absl::StrCat("holds '", AsText(items[index]),
                                               "' twice, and its items are "
                                               "unique."));
        }
      }
    }
  }
  return made;
}

}  // namespace

absl::StatusOr<Value> CoerceShape(const DtoPlan& shape, const Value& value,
                                  const CoerceContext& context) {
  if (value.kind() != Value::Kind::kObject &&
      value.kind() != Value::Kind::kHost) {
    // Shapes accept records; a bare value cannot identify its target field.
    return absl::InvalidArgumentError(absl::StrCat(
        shape.name, " is a record of ", absl::StrJoin(shape.FieldNames(), ", "),
        ", and this is ", value.IsNull() ? "nothing" : AsText(value), "."));
  }

  Value::Pairs pairs;
  pairs.reserve(shape.fields.size());
  for (const FieldPlan& field : shape.fields) {
    Value scratch;
    const Value* given = FieldOf(value, field.name, scratch);
    if (given == nullptr || given->IsNull()) {
      if (field.has_default) {
        // Validate defaults through the same field constraints as input values.
        ABSL_ASSIGN_OR_RETURN(
            Value made, CoerceField(field, OfConstant(field.default_value),
                                    context, field.name));
        pairs.emplace_back(field.name, std::move(made));
        continue;
      }
      if (field.required) {
        return absl::InvalidArgumentError(
            absl::StrCat(shape.name, " requires '", field.name,
                         "', and this does not give it."));
      }
      // Optional fields without defaults remain absent.
      continue;
    }
    ABSL_ASSIGN_OR_RETURN(Value made,
                          CoerceField(field, *given, context, field.name));
    pairs.emplace_back(field.name, std::move(made));
  }

  // The fields the shape declares, in the order it declared them, and nothing
  // else: see the note on [CoerceShape] about extra keys.
  Value made = Value::Object(std::move(pairs));
  if (context.bridge == nullptr || context.shapes == nullptr) {
    return made;
  }
  return context.bridge->Adopt(shape, *context.shapes, made);
}

absl::StatusOr<Value> Coerce(const Value& value,
                             const syntax::TypeExpression& type,
                             const CoerceContext& context) {
  std::string lowered = Canonical(type.name);
  if (absl::StartsWith(lowered, "std::") &&
      vocabulary::TypeNames().contains(std::string_view(lowered).substr(5))) {
    lowered.erase(0, 5);
  }
  if (lowered == "null") {
    return value.IsNull() ? absl::StatusOr<Value>(value)
                          : absl::StatusOr<Value>(Invalid("Expected null."));
  }
  if (lowered == "regex") {
    return value.kind() == Value::Kind::kRegex
               ? absl::StatusOr<Value>(value)
               : absl::StatusOr<Value>(Invalid("Expected a regex literal."));
  }
  if (lowered == "option") {
    if (value.kind() != Value::Kind::kObject) {
      return Invalid("An option requires a presence and payload record.");
    }
    for (const auto& [key, field] : value.pairs()) {
      if (key != "has_value" && key != "value") {
        return Invalid("An option contains an unknown field.");
      }
    }
    const auto* present = value.Get("has_value");
    if (present == nullptr || present->kind() != Value::Kind::kBool) {
      return Invalid("An option requires a boolean has_value field.");
    }
    if (!present->boolean()) {
      if (value.Get("value") != nullptr) {
        return Invalid("An absent option cannot carry a value.");
      }
      return Value::Option(std::nullopt);
    }
    const auto* held = value.Get("value");
    if (held == nullptr) {
      return Invalid("A present option requires a value.");
    }
    if (type.parameters.empty()) {
      return Value::Option(*held);
    }
    ABSL_ASSIGN_OR_RETURN(Value converted,
                          Coerce(*held, type.parameters.front(), context));
    return Value::Option(std::move(converted));
  }
  if (lowered == "status" || lowered == "a11.Status") {
    if (value.kind() != Value::Kind::kObject) {
      return Invalid("A status requires a code and message record.");
    }
    const Value* code = value.Get("code");
    if (code == nullptr) {
      code = value.Get("number");
    }
    if (code == nullptr || !StatusCodeOf(*code).has_value()) {
      return Invalid("A status requires a canonical code.");
    }
    const auto canonical = *StatusCodeOf(*code);
    if (const auto* number = value.Get("number");
        number != nullptr && StatusCodeOf(*number) != canonical) {
      return Invalid(
          "A status code and number must identify the same canonical code.");
    }
    if (const auto* ok = value.Get("ok");
        ok != nullptr &&
        (ok->kind() != Value::Kind::kBool ||
         ok->boolean() != (canonical == absl::StatusCode::kOk))) {
      return Invalid("A status ok flag must agree with its code.");
    }
    if (const auto* details = value.Get("details");
        details != nullptr && details->kind() != Value::Kind::kList) {
      return Invalid("Status details must be a list.");
    }
    return StatusRecord(StatusOfRecord(value));
  }
  if (lowered == "string" || lowered == "text") {
    if (value.kind() == Value::Kind::kBytes && !utf8::IsValid(value.text())) {
      return Invalid("Text conversion needs valid UTF-8 bytes.");
    }
    return Value::String(AsText(value));
  }
  if (lowered == "number") {
    return Value::LegacyNumber(AsNumber(value));
  }
  if (const auto integer = IntegerType(lowered); integer.has_value()) {
    return CheckedInteger(value, *integer);
  }
  if (lowered == "f32" || lowered == "f64") {
    double number;
    if (value.IsNumber()) {
      number = AsDouble(value);
    } else if (value.kind() == Value::Kind::kString) {
      const std::string& text = value.text();
      if (text.empty() ||
          absl::ascii_isspace(static_cast<unsigned char>(text.front())) ||
          absl::ascii_isspace(static_cast<unsigned char>(text.back()))) {
        return Invalid("A float requires numeric text.");
      }
      char* end = nullptr;
      errno = 0;
      number = std::strtod(text.c_str(), &end);
      if (end != text.c_str() + text.size()) {
        return Invalid("A float requires numeric text.");
      }
      if (errno == ERANGE && number == 0) {
        return absl::OutOfRangeError("A float is below the f64 range.");
      }
    } else {
      return Invalid("A float requires a number or numeric text.");
    }
    if (!std::isfinite(number)) {
      return absl::OutOfRangeError("A float must be finite.");
    }
    if (lowered == "f32") {
      const float narrowed = static_cast<float>(number);
      if (!std::isfinite(narrowed) || (number != 0 && narrowed == 0)) {
        return absl::OutOfRangeError("A value is outside the f32 range.");
      }
      if (const auto original = IntegerParts(value); original.has_value()) {
        const auto recovered =
            CheckedInteger(Value::Double(narrowed), {128, original->second});
        if (!recovered.ok() || IntegerParts(*recovered) != original) {
          return absl::OutOfRangeError(
              "An integer cannot be represented exactly as f32.");
        }
      }
      return Value::TypedFloat(narrowed, 32);
    }
    if (const auto original = IntegerParts(value); original.has_value()) {
      const auto recovered =
          CheckedInteger(Value::Double(number), {128, original->second});
      if (!recovered.ok() || IntegerParts(*recovered) != original) {
        return absl::OutOfRangeError(
            "An integer cannot be represented exactly as f64.");
      }
    }
    return Value::TypedFloat(number, 64);
  }
  if (lowered == "bool" || lowered == "boolean") {
    return Value::Bool(Truthy(value));
  }
  if (lowered == "duration") {
    if (value.IsTextlike()) {
      if (!context.allow_temporal_text) {
        return Invalid("Use std::parse_duration to read duration text.");
      }
      const auto parsed = ParseDuration(value.text());
      return parsed.has_value()
                 ? absl::StatusOr<Value>(Value::Duration(*parsed))
                 : absl::StatusOr<Value>(
                       Invalid("Cannot parse duration text."));
    }
    return Value::Duration(AsDuration(value));
  }
  if (lowered == "time") {
    if (value.IsTextlike()) {
      if (!context.allow_temporal_text) {
        return Invalid("Use std::parse_time to read time text.");
      }
      const auto parsed = ParseTime(value.text());
      return parsed.has_value()
                 ? absl::StatusOr<Value>(Value::Time(*parsed))
                 : absl::StatusOr<Value>(Invalid("Cannot parse time text."));
    }
    return Value::Time(AsTime(value));
  }
  if (lowered == "bytes") {
    if (value.kind() == Value::Kind::kBytes) {
      return value;
    }
    return Value::Bytes(AsText(value));
  }
  if (lowered == "list" || lowered == "array") {
    if (type.parameters.size() == 1 &&
        value.has_packed_element_type(type.parameters.front().name)) {
      return value;
    }
    std::vector<Value> items;
    if (value.kind() == Value::Kind::kList) {
      items = value.items();
    } else {
      items.push_back(value);
    }
    if (!type.parameters.empty()) {
      for (Value& item : items) {
        ABSL_ASSIGN_OR_RETURN(item,
                              Coerce(item, type.parameters.front(), context));
      }
    }
    return type.parameters.size() == 1
               ? Value::List(std::move(items), type.parameters.front().name)
               : Value::List(std::move(items));
  }
  if (lowered == "object") {
    if (value.kind() != Value::Kind::kObject || type.parameters.size() > 1) {
      return Invalid(
          "An object requires string keys and at most one value type.");
    }
    if (type.parameters.empty()) {
      return value;
    }
    Value::Pairs pairs;
    pairs.reserve(value.pairs().size());
    for (const auto& [key, held] : value.pairs()) {
      ABSL_ASSIGN_OR_RETURN(Value made,
                            Coerce(held, type.parameters.front(), context));
      pairs.emplace_back(key, std::move(made));
    }
    return Value::Object(std::move(pairs));
  }
  if (lowered == "json") {
    return value;
  }
  if (lowered == "any") {
    return value;
  }
  // A shape this program declared, before a registry is asked: a `struct`
  // outranks a tag of the same name, because what the file says about the name
  // is what the file means by it.
  if (context.shapes != nullptr) {
    if (const DtoPlan* shape = context.shapes->Dto(type.name);
        shape != nullptr) {
      return CoerceShape(*shape, value, context);
    }
  }
  if (context.bridge == nullptr) {
    return Invalid(absl::StrCat(
        "Nothing here knows the type '", type.name,
        "'. A tag names a type a serialization registry has been told about, so"
        " the module defining it has to be imported where the flow runs."));
  }
  return context.bridge->Coerce(type.name, value);
}

// --- Evaluation --------------------------------------------------------------

namespace {

absl::StatusOr<Value> ContextualNumber(const Value& value,
                                       const syntax::Node& expression,
                                       const Value& other) {
  if (expression.kind != syntax::NodeKind::kLiteral || !value.IsNumber()) {
    return value;
  }
  if (other.kind() == Value::Kind::kTypedInteger) {
    return CheckedInteger(value,
                          {other.numeric_bits(), other.numeric_signed()});
  }
  if (other.kind() == Value::Kind::kTypedFloat) {
    syntax::TypeExpression type;
    type.name = other.numeric_bits() == 32 ? "f32" : "f64";
    return Coerce(value, type, {});
  }
  if (other.kind() == Value::Kind::kDouble &&
      value.kind() == Value::Kind::kInteger) {
    return Value::Double(static_cast<double>(value.integer()));
  }
  if (other.is_legacy_number() && value.kind() == Value::Kind::kInteger) {
    return Value::LegacyNumber(value);
  }
  return value;
}

absl::StatusOr<Value> Arithmetic(std::string_view op, const Value& left,
                                 const Value& right) {
  if (left.IsTimelike() || right.IsTimelike()) {
    const auto finite_duration = [](absl::Duration value) {
      return value != absl::InfiniteDuration() &&
             value != -absl::InfiniteDuration();
    };
    const auto finite_time = [](absl::Time value) {
      return value != absl::InfiniteFuture() && value != absl::InfinitePast();
    };
    const bool left_time = left.kind() == Value::Kind::kTime;
    const bool right_time = right.kind() == Value::Kind::kTime;
    const bool left_duration = left.kind() == Value::Kind::kDuration;
    const bool right_duration = right.kind() == Value::Kind::kDuration;
    if (op == "*" && (left_duration != right_duration) &&
        (left_duration ? right.IsNumber() : left.IsNumber())) {
      const absl::Duration duration =
          left_duration ? left.duration() : right.duration();
      const Value& scalar = left_duration ? right : left;
      if (const auto integer = IntegerParts(scalar); integer.has_value()) {
        if (integer->first == 0) {
          if (!finite_duration(duration)) {
            return Invalid("An infinite duration times zero is undefined.");
          }
          return Value::Duration(absl::ZeroDuration());
        }
        absl::Duration scaled = absl::ZeroDuration();
        absl::Duration part = integer->second ? -duration : duration;
        if (finite_duration(duration) && !finite_duration(part)) {
          return absl::OutOfRangeError("Duration multiplication overflow.");
        }
        absl::uint128 remaining = integer->first;
        while (remaining != 0) {
          if ((remaining & 1) != 0) {
            const absl::Duration next = scaled + part;
            if (finite_duration(scaled) && finite_duration(part) &&
                !finite_duration(next)) {
              return absl::OutOfRangeError("Duration multiplication overflow.");
            }
            scaled = next;
          }
          remaining >>= 1;
          if (remaining != 0) {
            const absl::Duration next = part + part;
            if (finite_duration(part) && !finite_duration(next)) {
              return absl::OutOfRangeError("Duration multiplication overflow.");
            }
            part = next;
          }
        }
        return Value::Duration(scaled);
      }
      const double multiplier = scalar.number();
      if (!std::isfinite(multiplier)) {
        return Invalid("A duration multiplier must be finite.");
      }
      if (!finite_duration(duration) && multiplier == 0) {
        return Invalid("An infinite duration times zero is undefined.");
      }
      const absl::Duration scaled = duration * multiplier;
      if (finite_duration(duration) && !finite_duration(scaled)) {
        return absl::OutOfRangeError("Duration multiplication overflow.");
      }
      if (duration != absl::ZeroDuration() && multiplier != 0 &&
          scaled == absl::ZeroDuration()) {
        return absl::OutOfRangeError("Duration multiplication underflow.");
      }
      return Value::Duration(scaled);
    }
    if (op != "+" && op != "-") {
      return Invalid("Time and duration do not support this arithmetic.");
    }
    if (left_time && right_time) {
      if (op == "-") {
        if (left.time() == right.time() &&
            (left.time() == absl::InfiniteFuture() ||
             left.time() == absl::InfinitePast())) {
          return Invalid("Subtracting equal infinite instants is undefined.");
        }
        const absl::Duration result = left.time() - right.time();
        if (finite_time(left.time()) && finite_time(right.time()) &&
            !finite_duration(result)) {
          return absl::OutOfRangeError("Time subtraction overflow.");
        }
        return Value::Duration(result);
      }
      return Invalid("Two instants can be subtracted, but not added.");
    }
    if (left_time && right_duration) {
      if ((left.time() == absl::InfiniteFuture() &&
           right.duration() == (op == "+" ? -absl::InfiniteDuration()
                                          : absl::InfiniteDuration())) ||
          (left.time() == absl::InfinitePast() &&
           right.duration() == (op == "+" ? absl::InfiniteDuration()
                                          : -absl::InfiniteDuration()))) {
        return Invalid("Opposing infinite time and duration are undefined.");
      }
      const absl::Time result = op == "+" ? left.time() + right.duration()
                                          : left.time() - right.duration();
      if (finite_time(left.time()) && finite_duration(right.duration()) &&
          !finite_time(result)) {
        return absl::OutOfRangeError("Time arithmetic overflow.");
      }
      return Value::Time(result);
    }
    if (left_duration && right_time) {
      if (op == "+") {
        if ((right.time() == absl::InfiniteFuture() &&
             left.duration() == -absl::InfiniteDuration()) ||
            (right.time() == absl::InfinitePast() &&
             left.duration() == absl::InfiniteDuration())) {
          return Invalid("Opposing infinite time and duration are undefined.");
        }
        const absl::Time result = right.time() + left.duration();
        if (finite_time(right.time()) && finite_duration(left.duration()) &&
            !finite_time(result)) {
          return absl::OutOfRangeError("Time arithmetic overflow.");
        }
        return Value::Time(result);
      }
      return Invalid("An instant cannot be subtracted from a duration.");
    }
    if (left_duration && right_duration) {
      if ((left.duration() == absl::InfiniteDuration() &&
           right.duration() == (op == "+" ? -absl::InfiniteDuration()
                                          : absl::InfiniteDuration())) ||
          (left.duration() == -absl::InfiniteDuration() &&
           right.duration() == (op == "+" ? absl::InfiniteDuration()
                                          : -absl::InfiniteDuration()))) {
        return Invalid("Opposing infinite durations are undefined.");
      }
      const absl::Duration result = op == "+"
                                        ? left.duration() + right.duration()
                                        : left.duration() - right.duration();
      if (finite_duration(left.duration()) &&
          finite_duration(right.duration()) && !finite_duration(result)) {
        return absl::OutOfRangeError("Duration arithmetic overflow.");
      }
      return Value::Duration(result);
    }
    return Invalid("A duration cannot be mixed with a number.");
  }
  const auto first = IntegerParts(left);
  const auto second = IntegerParts(right);
  if (first.has_value() && second.has_value()) {
    if (left.is_legacy_number() != right.is_legacy_number()) {
      return Invalid("Arithmetic needs compatible numeric types.");
    }
    const bool first_signed =
        left.kind() == Value::Kind::kInteger || left.numeric_signed();
    const bool second_signed =
        right.kind() == Value::Kind::kInteger || right.numeric_signed();
    if (first_signed != second_signed) {
      return Invalid(
          "Arithmetic needs matching signedness; convert explicitly.");
    }
    const IntegerSpec type{
        std::max(
            left.kind() == Value::Kind::kInteger ? 64 : left.numeric_bits(),
            right.kind() == Value::Kind::kInteger ? 64 : right.numeric_bits()),
        first_signed};
    absl::uint128 magnitude = 0;
    bool negative = false;
    const bool subtract = op == "-";
    if (op == "+" || subtract) {
      const bool right_negative = second->second != subtract;
      if (first->second == right_negative) {
        negative = first->second;
        const absl::uint128 maximum = Maximum(type, negative);
        if (first->first > maximum || second->first > maximum - first->first) {
          return absl::OutOfRangeError("Integer arithmetic overflow.");
        }
        magnitude = first->first + second->first;
      } else if (first->first >= second->first) {
        magnitude = first->first - second->first;
        negative = first->second;
      } else {
        magnitude = second->first - first->first;
        negative = right_negative;
      }
    } else if (op == "*") {
      negative = first->second != second->second;
      const absl::uint128 maximum = Maximum(type, negative);
      if (second->first != 0 && first->first > maximum / second->first) {
        return absl::OutOfRangeError("Integer arithmetic overflow.");
      }
      magnitude = first->first * second->first;
    } else if (op == "/" || op == "%") {
      if (second->first == 0) {
        return Invalid("Division by zero.");
      }
      const absl::uint128 remainder = first->first % second->first;
      if (op == "/" && remainder != 0) {
        return Invalid("Integer division requires an exact quotient.");
      }
      magnitude = op == "/" ? first->first / second->first : remainder;
      negative = op == "/" ? first->second != second->second : first->second;
    } else {
      return Invalid("Unknown arithmetic operator.");
    }
    if (magnitude == 0) {
      negative = false;
    }
    if (negative && !type.is_signed) {
      return absl::OutOfRangeError("Unsigned arithmetic underflow.");
    }
    if (magnitude > Maximum(type, negative)) {
      return absl::OutOfRangeError("Integer arithmetic overflow.");
    }
    ABSL_ASSIGN_OR_RETURN(
        Value result,
        CheckedInteger(Value::String(IntegerText(magnitude, negative)), type));
    return left.is_legacy_number() ? Value::LegacyNumber(std::move(result))
                                   : result;
  }
  const bool left_float = left.kind() == Value::Kind::kDouble ||
                          left.kind() == Value::Kind::kTypedFloat;
  const bool right_float = right.kind() == Value::Kind::kDouble ||
                           right.kind() == Value::Kind::kTypedFloat;
  const bool legacy =
      (left.kind() == Value::Kind::kDouble || left.is_legacy_number()) &&
      (right.kind() == Value::Kind::kDouble || right.is_legacy_number());
  const bool strict_float = left.kind() == Value::Kind::kTypedFloat &&
                            right.kind() == Value::Kind::kTypedFloat;
  if ((!legacy && !strict_float) || (!left_float && !left.is_legacy_number()) ||
      (!right_float && !right.is_legacy_number())) {
    return Invalid("Arithmetic needs compatible numeric types.");
  }
  const double one = AsDouble(left);
  const double two = AsDouble(right);
  if ((op == "/" || op == "%") && two == 0) {
    return Invalid("Division by zero.");
  }
  if (op == "%") {
    return Invalid("Remainder requires integers.");
  }
  double result;
  if (op == "+") {
    result = one + two;
  } else if (op == "-") {
    result = one - two;
  } else if (op == "*") {
    result = one * two;
  } else if (op == "/") {
    result = one / two;
  } else {
    return Invalid("Unknown arithmetic operator.");
  }
  if (!std::isfinite(result)) {
    return absl::OutOfRangeError("Floating arithmetic overflow.");
  }
  if (strict_float && result == 0 && one != 0 && two != 0 &&
      (op == "*" || op == "/")) {
    return absl::OutOfRangeError("Floating arithmetic underflow.");
  }
  if (legacy) {
    return Value::Double(result);
  }
  const int bits = std::max(left.numeric_bits(), right.numeric_bits());
  if (bits == 32) {
    const float narrowed = static_cast<float>(result);
    if (!std::isfinite(narrowed) || (result != 0 && narrowed == 0)) {
      return absl::OutOfRangeError("Floating arithmetic exceeds f32 range.");
    }
    return Value::TypedFloat(narrowed, 32);
  }
  return Value::TypedFloat(result, 64);
}

/// Where the two sit relative to one another: -1, 0 or 1.
///
/// Two instants, or two durations, compare as themselves: turning them into
/// text would order `9s` after `10s`, and into numbers would lose the
/// difference between an instant and a length. Otherwise a number compares as a
/// number and everything else as text, so a flow never dies on `"3" < 5`.
int OrderImpl(const Value& left, const Value& right) {
  if (left.kind() == Value::Kind::kTime && right.kind() == Value::Kind::kTime) {
    return left.time() < right.time() ? -1 : left.time() > right.time() ? 1 : 0;
  }
  if (left.kind() == Value::Kind::kDuration &&
      right.kind() == Value::Kind::kDuration) {
    return left.duration() < right.duration()   ? -1
           : left.duration() > right.duration() ? 1
                                                : 0;
  }
  if (const auto one = IntegerParts(left), two = IntegerParts(right);
      one.has_value() && two.has_value()) {
    return CompareIntegerParts(*one, *two);
  }
  if (const auto one = IntegerParts(left);
      one.has_value() && (right.kind() == Value::Kind::kDouble ||
                          right.kind() == Value::Kind::kTypedFloat)) {
    return CompareIntegerFloat(*one, right.number());
  }
  if (const auto two = IntegerParts(right);
      two.has_value() && (left.kind() == Value::Kind::kDouble ||
                          left.kind() == Value::Kind::kTypedFloat)) {
    return -CompareIntegerFloat(*two, left.number());
  }
  if (left.IsTimelike() && right.IsTimelike()) {
    const double one = AsDouble(left);
    const double two = AsDouble(right);
    return one < two ? -1 : (one > two ? 1 : 0);
  }
  if (CountsAsNumber(left) || CountsAsNumber(right)) {
    const double one = AsDouble(left);
    const double two = AsDouble(right);
    return one < two ? -1 : (one > two ? 1 : 0);
  }
  const std::string one = AsText(left);
  const std::string two = AsText(right);
  return one < two ? -1 : (one > two ? 1 : 0);
}

const Value* absl_nullable Bound(const syntax::Node& node,
                                 const EvalContext& context) {
  if (context.bound == nullptr) {
    return nullptr;
  }
  const auto found = context.bound->find(&node);
  return found == context.bound->end() ? nullptr : &found->second;
}

}  // namespace

int Order(const Value& left, const Value& right) {
  return OrderImpl(left, right);
}

absl::StatusOr<Value> Add(const Value& left, const Value& right) {
  return Arithmetic("+", left, right);
}

// As in syntax.cc's VisitChildren: the `node.kind` each cast sits under is the
// node's type tag, so `dynamic_cast` would re-ask what the switch just decided.
// NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast)
absl::StatusOr<Value> Evaluate(const syntax::Node& node,
                               const EvalContext& context) {

  if (context.lookup) {
    ABSL_ASSIGN_OR_RETURN(std::optional<Value> found, context.lookup(node));
    if (found.has_value()) {
      return *std::move(found);
    }
  }
  // A name the resolver bound to a stream reads as that stream's first value,
  // whatever shape the expression around it has.
  if (const Value* found = Bound(node, context); found != nullptr) {
    return *found;
  }
  if (context.prepared != nullptr) {
    const auto found = context.prepared->folded.find(&node);
    if (found != context.prepared->folded.end()) {
      return found->second;
    }
  }
  switch (node.kind) {
    case syntax::NodeKind::kLiteral:
      return Value::Of(static_cast<const syntax::Literal&>(node).value);
    case syntax::NodeKind::kIt:
      return context.has_it ? context.it : Value::Null();
    case syntax::NodeKind::kListLiteral: {
      const auto& literal = static_cast<const syntax::ListLiteral&>(node);
      std::vector<Value> items;
      items.reserve(literal.items.size());
      for (const syntax::NodePtr& item : literal.items) {
        if (const auto* spread = syntax::As<syntax::Spread>(item.get());
            spread != nullptr) {
          ABSL_ASSIGN_OR_RETURN(Value held, Evaluate(*spread->value, context));
          for (Value& inner : SpreadItems(held)) {
            items.push_back(std::move(inner));
          }
          continue;
        }
        ABSL_ASSIGN_OR_RETURN(Value value, Evaluate(*item, context));
        items.push_back(std::move(value));
      }
      return Value::List(std::move(items));
    }
    case syntax::NodeKind::kObjectLiteral: {
      const auto& literal = static_cast<const syntax::ObjectLiteral&>(node);
      Value::Pairs pairs;
      pairs.reserve(literal.pairs.size());
      // A later key wins over one a spread brought in, which is what makes
      // `{...it, "tags": [..]}` an override and `{"tags": [..], ...it}` not.
      const auto put = [&pairs](std::string_view key, Value value) {
        for (auto& [existing, held] : pairs) {
          if (existing == key) {
            held = std::move(value);
            return;
          }
        }
        pairs.emplace_back(std::string(key), std::move(value));
      };
      for (const auto& [key, item] : literal.pairs) {
        if (const auto* spread = syntax::As<syntax::Spread>(item.get());
            spread != nullptr) {
          ABSL_ASSIGN_OR_RETURN(Value held, Evaluate(*spread->value, context));
          for (auto& [inner_key, inner] : SpreadPairs(held)) {
            put(inner_key, std::move(inner));
          }
          continue;
        }
        ABSL_ASSIGN_OR_RETURN(Value value, Evaluate(*item, context));
        if (!value.is_option() && context.is_option &&
            context.is_option(*item)) {
          syntax::TypeExpression type;
          type.name = "option";
          ABSL_ASSIGN_OR_RETURN(value, Coerce(value, type, context.Coercion()));
        }
        if (value.is_option()) {
          const Value* held = value.Get("value");
          if (held == nullptr) {
            continue;
          }
          Value unwrapped = *held;
          value = std::move(unwrapped);
        }
        put(key, std::move(value));
      }
      return Value::Object(std::move(pairs));
    }
    case syntax::NodeKind::kSpread:
      // Only ever an item of a literal, and each of those reads it itself. One
      // standing anywhere else is a mistake the resolver already reported; this
      // is what keeps it from being read as the thing it was spreading.
      return absl::InvalidArgumentError(
          "A spread belongs in a list or an object literal.");
    case syntax::NodeKind::kAttr: {
      const auto& attr = static_cast<const syntax::Attr&>(node);
      ABSL_ASSIGN_OR_RETURN(Value base, Evaluate(*attr.base, context));
      if (attr.optional) {
        if (!base.is_option() && context.is_option &&
            context.is_option(*attr.base)) {
          syntax::TypeExpression type;
          type.name = "option";
          ABSL_ASSIGN_OR_RETURN(base, Coerce(base, type, context.Coercion()));
        }
        return Value::Option(LookupOptional(base, Value::String(attr.name)));
      }
      return LookupChecked(base, Value::String(attr.name));
    }
    case syntax::NodeKind::kIndex: {
      const auto& index = static_cast<const syntax::Index&>(node);
      ABSL_ASSIGN_OR_RETURN(Value base, Evaluate(*index.base, context));
      if (index.optional && !base.is_option() && context.is_option &&
          context.is_option(*index.base)) {
        syntax::TypeExpression type;
        type.name = "option";
        ABSL_ASSIGN_OR_RETURN(base, Coerce(base, type, context.Coercion()));
      }
      if (index.optional && (base.IsNull() || (base.is_option() &&
                                               base.Get("value") == nullptr))) {
        return Value::Option(std::nullopt);
      }
      ABSL_ASSIGN_OR_RETURN(Value key, Evaluate(*index.index, context));
      if (index.optional) {
        return Value::Option(LookupOptional(base, key));
      }
      return LookupChecked(base, key);
    }
    case syntax::NodeKind::kBuiltin: {
      const auto& builtin = static_cast<const syntax::Builtin&>(node);
      if (builtin.name == "ref") {
        return context.reference ? context.reference(builtin)
                                 : absl::InvalidArgumentError(
                                       "'ref' requires a runtime node context");
      }
      std::vector<Value> arguments;
      arguments.reserve(builtin.args.size());
      for (const syntax::NodePtr& argument : builtin.args) {
        ABSL_ASSIGN_OR_RETURN(Value value, Evaluate(*argument, context));
        arguments.push_back(std::move(value));
      }
      return CallBuiltin(builtin.name, arguments, context.bridge,
                         context.prepared);
    }
    case syntax::NodeKind::kTypedValue: {
      const auto& typed = static_cast<const syntax::TypedValue&>(node);
      ABSL_ASSIGN_OR_RETURN(Value value, Evaluate(*typed.value, context));
      return Coerce(value, typed.type, context.Coercion());
    }
    case syntax::NodeKind::kUnary: {
      const auto& unary = static_cast<const syntax::Unary&>(node);
      ABSL_ASSIGN_OR_RETURN(Value value, Evaluate(*unary.operand, context));
      if (unary.op == "not") {
        return Value::Bool(!Truthy(value));
      }
      if (!value.IsNumber() && value.kind() != Value::Kind::kDuration) {
        return Invalid("Unary arithmetic requires a number or duration.");
      }
      if (unary.op == "+") {
        return value;
      }
      if (unary.op == "-") {
        if (value.kind() == Value::Kind::kDuration) {
          const absl::Duration result = -value.duration();
          if (value.duration() != absl::InfiniteDuration() &&
              value.duration() != -absl::InfiniteDuration() &&
              (result == absl::InfiniteDuration() ||
               result == -absl::InfiniteDuration())) {
            return absl::OutOfRangeError("Duration negation overflow.");
          }
          return Value::Duration(result);
        }
        if (value.kind() == Value::Kind::kTypedInteger) {
          return Arithmetic("-",
                            Value::TypedInteger(0, false, value.numeric_bits(),
                                                value.numeric_signed()),
                            value);
        }
        if (value.kind() == Value::Kind::kTypedFloat) {
          return Value::TypedFloat(-value.number(), value.numeric_bits());
        }
        return Arithmetic("-",
                          value.kind() == Value::Kind::kInteger
                              ? Value::Integer(0)
                              : Value::Double(0),
                          value);
      }
      return Invalid("Unknown unary operator.");
    }
    case syntax::NodeKind::kBinary: {
      const auto& binary = static_cast<const syntax::Binary&>(node);
      if (binary.op == "and" || binary.op == "or") {
        // The value, not a boolean: `a or b` is `a` when `a` holds, which is
        // what makes `name or "unknown"` read as a default.
        ABSL_ASSIGN_OR_RETURN(Value left, Evaluate(*binary.left, context));
        if (binary.op == "or" && !left.is_option() && context.is_option &&
            context.is_option(*binary.left)) {
          syntax::TypeExpression type;
          type.name = "option";
          ABSL_ASSIGN_OR_RETURN(left, Coerce(left, type, context.Coercion()));
        }
        if (binary.op == "or" && left.is_option()) {
          if (left.Get("has_value")->boolean()) {
            return *left.Get("value");
          }
          return Evaluate(*binary.right, context);
        }
        const bool holds = Truthy(left);
        if ((binary.op == "and") != holds) {
          return left;
        }
        return Evaluate(*binary.right, context);
      }
      ABSL_ASSIGN_OR_RETURN(Value left, Evaluate(*binary.left, context));
      ABSL_ASSIGN_OR_RETURN(Value right, Evaluate(*binary.right, context));
      if (binary.op == "==") {
        return Value::Bool(left == right);
      }
      if (binary.op == "!=") {
        return Value::Bool(!(left == right));
      }
      if (binary.op == "in") {
        return Value::Bool(Contains(right, left));
      }
      if (binary.op == "+" || binary.op == "-" || binary.op == "*" ||
          binary.op == "/" || binary.op == "%") {
        ABSL_ASSIGN_OR_RETURN(left,
                              ContextualNumber(left, *binary.left, right));
        ABSL_ASSIGN_OR_RETURN(right,
                              ContextualNumber(right, *binary.right, left));
        return Arithmetic(binary.op, left, right);
      }
      const int order = OrderImpl(left, right);
      if (binary.op == "<") {
        return Value::Bool(order < 0);
      }
      if (binary.op == "<=") {
        return Value::Bool(order <= 0);
      }
      if (binary.op == ">") {
        return Value::Bool(order > 0);
      }
      if (binary.op == ">=") {
        return Value::Bool(order >= 0);
      }
      return Invalid(absl::StrCat("Unknown operator '", binary.op, "'."));
    }
    case syntax::NodeKind::kName:
    case syntax::NodeKind::kOutcome:
    case syntax::NodeKind::kPipelineValue:
      // Every one of these is a stream, and a stream is read before the
      // expression runs. Reaching one here means nothing bound it, which for a
      // name the resolver could not place is the same nothing a missing key is.
      return Value::Null();
    default:
      return Invalid(absl::StrCat("Cannot evaluate a ",
                                  syntax::NodeKindName(node.kind), "."));
  }
}

// NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)

// --- Statuses as data --------------------------------------------------------

Value StatusRecord(const absl::Status& status) {
  const auto code = static_cast<size_t>(status.code());
  const absl::Span<const std::string_view> names = vocabulary::StatusCodes();
  std::string name = code < names.size() ? absl::AsciiStrToUpper(names[code])
                                         : absl::StrCat("CODE_", code);
  Value::Pairs pairs;
  pairs.emplace_back("ok", Value::Bool(status.ok()));
  pairs.emplace_back("code", Value::String(std::move(name)));
  pairs.emplace_back("number", Value::Integer(static_cast<std::int64_t>(code)));
  pairs.emplace_back("message", Value::String(std::string(status.message())));
  Value details = Value::List({});
  if (auto payload = status.GetPayload(a11::kStatusDetailsPayloadUrl);
      payload.has_value()) {
    details = AsJson(Value::String(std::string(payload->Flatten())));
  }
  pairs.emplace_back("details", std::move(details));
  return Value::Status(status, std::move(pairs));
}

Value FailureRecord(const absl::Status& status, Value item, std::int64_t seq) {
  Value::Pairs fields = StatusRecord(status).pairs();
  fields.emplace_back("it", std::move(item));
  fields.emplace_back("seq", Value::Integer(seq));
  return Value::Object(std::move(fields));
}

std::optional<absl::StatusCode> StatusCodeOf(const Value& value) {
  if (value.kind() == Value::Kind::kBool) {
    return std::nullopt;
  }
  if (const auto number = ExactInt64(value); number.has_value()) {
    if (*number < 0 || *number >= static_cast<std::int64_t>(
                                      vocabulary::StatusCodes().size())) {
      return std::nullopt;
    }
    return static_cast<absl::StatusCode>(*number);
  }
  if (value.kind() == Value::Kind::kString) {
    std::string wanted = Canonical(absl::StripAsciiWhitespace(value.text()));
    for (char& letter : wanted) {
      if (letter == '-') {
        letter = '_';
      }
    }
    const absl::Span<const std::string_view> names = vocabulary::StatusCodes();
    for (size_t at = 0; at < names.size(); ++at) {
      if (names[at] == wanted) {
        return static_cast<absl::StatusCode>(at);
      }
    }
  }
  return std::nullopt;
}

absl::Status StatusOfRecord(const Value& record) {
  if (record.native_status() != nullptr) {
    return *record.native_status();
  }
  const Value* code = record.Get("code");
  std::optional<absl::StatusCode> resolved =
      code == nullptr ? std::nullopt : StatusCodeOf(*code);
  if (!resolved.has_value()) {
    const Value* number = record.Get("number");
    if (number != nullptr) {
      resolved = StatusCodeOf(*number);
    }
  }
  const Value* message = record.Get("message");
  const auto* details = record.Get("details");
  nlohmann::json payload = nlohmann::json::array();
  if (details != nullptr) {
    auto parsed = a11::ParseJson(AsText(*details), "status details");
    if (parsed.ok()) {
      payload = std::move(*parsed);
    }
  }
  return a11::MakeStatus(resolved.value_or(absl::StatusCode::kUnknown),
                         message == nullptr ? "" : AsText(*message), payload);
}

}  // namespace a11::flow
