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

#ifndef A11_SQL_READ_H_
#define A11_SQL_READ_H_

#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>

#include "a11/sql/bind.h"
#include "a11/sql/value.h"

namespace a11::sql {

// Empty tag carrying destination type T so ADL finds `A11SqlRead(TypeTag<T>,
// ReadContext&)` in T's associated namespace.
template <typename T>
struct TypeTag {};

class ReadContext;

// Open trait extension point for decoding external / third-party types.
// Specialize `a11::sql::Reader<T>` with:
//   static absl::StatusOr<T> Read(a11::sql::ReadContext& ctx);
template <typename T, typename Enable = void>
struct Reader {
  static constexpr bool kIsPrimaryTemplate = true;
};

// Lifetime-limited borrowed column view. Valid ONLY until the owning RowView
// callback returns or the statement advances/resets/closes.
struct BorrowedText {
  std::string_view value{};
};

struct BorrowedBlob {
  std::span<const std::byte> bytes{};
  [[nodiscard]] std::string_view as_string_view() const noexcept {
    return std::string_view(reinterpret_cast<const char*>(bytes.data()),
                            bytes.size());
  }
};

namespace read_detail {

template <typename T>
struct IsIntrinsicReadable : std::false_type {};

template <>
struct IsIntrinsicReadable<bool> : std::true_type {};
template <>
struct IsIntrinsicReadable<signed char> : std::true_type {};
template <>
struct IsIntrinsicReadable<short> : std::true_type {};
template <>
struct IsIntrinsicReadable<int> : std::true_type {};
template <>
struct IsIntrinsicReadable<long> : std::true_type {};
template <>
struct IsIntrinsicReadable<long long> : std::true_type {};
template <>
struct IsIntrinsicReadable<unsigned char> : std::true_type {};
template <>
struct IsIntrinsicReadable<unsigned short> : std::true_type {};
template <>
struct IsIntrinsicReadable<unsigned int> : std::true_type {};
template <>
struct IsIntrinsicReadable<unsigned long> : std::true_type {};
template <>
struct IsIntrinsicReadable<unsigned long long> : std::true_type {};
template <>
struct IsIntrinsicReadable<float> : std::true_type {};
template <>
struct IsIntrinsicReadable<double> : std::true_type {};
template <>
struct IsIntrinsicReadable<std::string> : std::true_type {};
template <>
struct IsIntrinsicReadable<OwnedBlob> : std::true_type {};
template <>
struct IsIntrinsicReadable<BorrowedText> : std::true_type {};
template <>
struct IsIntrinsicReadable<BorrowedBlob> : std::true_type {};
template <>
struct IsIntrinsicReadable<UnixMicros> : std::true_type {};
template <>
struct IsIntrinsicReadable<Iso8601Utc> : std::true_type {};
template <>
struct IsIntrinsicReadable<SqlValue> : std::true_type {};

template <typename T>
struct IsOptional : std::false_type {};
template <typename U>
struct IsOptional<std::optional<U>> : std::true_type {};

namespace adl_hook {

template <typename T>
concept HasAdlRead = requires(ReadContext& ctx) {
  { A11SqlRead(TypeTag<T>{}, ctx) } -> std::same_as<absl::StatusOr<T>>;
};

template <typename T>
absl::StatusOr<T> InvokeAdlRead(ReadContext& ctx) {
  return A11SqlRead(TypeTag<T>{}, ctx);
}

}  // namespace adl_hook

template <typename T>
concept HasTraitReader =
    !requires { Reader<T>::kIsPrimaryTemplate; } &&
    requires(ReadContext& ctx) {
      { Reader<T>::Read(ctx) } -> std::same_as<absl::StatusOr<T>>;
    };

template <typename T>
struct IsReadableImpl {
  using Decayed = std::remove_cvref_t<T>;

  static constexpr bool Compute() noexcept {
    if constexpr (bind_detail::kIsSyntaxType<Decayed>) {
      return false;
    } else if constexpr (IsIntrinsicReadable<Decayed>::value) {
      return true;
    } else if constexpr (IsOptional<Decayed>::value) {
      return IsReadableImpl<typename Decayed::value_type>::value;
    } else {
      constexpr bool has_adl = adl_hook::HasAdlRead<Decayed>;
      constexpr bool has_trait = HasTraitReader<Decayed>;
      static_assert(
          !(has_adl && has_trait),
          "Ambiguous SQL reader: type defines both A11SqlRead ADL hook and "
          "a11::sql::Reader<T> specialization. Define only one.");
      return has_adl || has_trait;
    }
  }

  static constexpr bool value = Compute();
};

// Parses ISO-8601 / PostgreSQL timestamp text (e.g. "2026-12-30T15:43:40Z",
// "2026-12-30 15:43:40.123456+00", "2026-12-30 15:43:40+00:00") into
// absl::Time.
inline absl::StatusOr<absl::Time> ParseTimestampText(std::string_view input) {
  absl::Time out;
  std::string err;
  // Fast path: RFC 3339 with 'T' and timezone.
  if (absl::ParseTime(absl::RFC3339_full, input, &out, &err)) {
    return out;
  }
  // PostgreSQL text format uses space separator and optional short "+00".
  std::string normalized(input);
  if (normalized.size() >= 19 && normalized[10] == ' ') {
    normalized[10] = 'T';
  }
  // Expand trailing "+HH" or "-HH" to "+HH:00".
  if (normalized.size() >= 22) {
    const size_t n = normalized.size();
    const char sign = normalized[n - 3];
    if ((sign == '+' || sign == '-') && normalized[n - 2] >= '0' &&
        normalized[n - 2] <= '9' && normalized[n - 1] >= '0' &&
        normalized[n - 1] <= '9') {
      normalized.append(":00");
    }
  }
  if (absl::ParseTime(absl::RFC3339_full, normalized, &out, &err)) {
    return out;
  }
  // Bare UTC timestamp without offset suffix (common in SQLite).
  if (absl::ParseTime("%Y-%m-%dT%H:%M:%E*S", normalized, absl::UTCTimeZone(),
                      &out, &err)) {
    return out;
  }
  return absl::InvalidArgumentError("Malformed SQL timestamp encoding");
}

}  // namespace read_detail

template <typename T>
concept Readable = read_detail::IsReadableImpl<T>::value;

// Restricted column-decoding context passed to custom readers and Row::Get<T>.
// Reports column index & operation context in errors without disclosing values.
class ReadContext final {
 public:
  // Internal storage view of one column cell (borrowed or owned by caller).
  enum class CellKind : uint8_t {
    kNull = 0,
    kBool = 1,
    kInt64 = 2,
    kDouble = 3,
    kText = 4,
    kBlob = 5,
    kPgTextWire = 6,  // PostgreSQL text-format wire cell (decoded by type).
  };

  struct Cell {
    CellKind kind = CellKind::kNull;
    bool bool_val = false;
    union {
      int64_t int_val = 0;
      double double_val;
    };
    std::string_view bytes{};
  };

  ReadContext(size_t column_index, std::string_view column_name, Cell cell)
      : column_index_(column_index), column_name_(column_name), cell_(cell) {}

  ReadContext(const ReadContext&) = delete;
  ReadContext& operator=(const ReadContext&) = delete;

  [[nodiscard]] size_t column_index() const noexcept { return column_index_; }
  [[nodiscard]] std::string_view column_name() const noexcept {
    return column_name_;
  }
  [[nodiscard]] bool IsNull() const noexcept {
    return cell_.kind == CellKind::kNull;
  }

  template <typename T>
  requires Readable<T>
  absl::StatusOr<T> Read() {
    using Decayed = std::remove_cvref_t<T>;
    if constexpr (read_detail::IsOptional<Decayed>::value) {
      if (IsNull()) {
        return Decayed{std::nullopt};
      }
      auto inner = Read<typename Decayed::value_type>();
      if (!inner.ok()) {
        return inner.status();
      }
      return Decayed{std::move(*inner)};
    } else if constexpr (std::same_as<Decayed, SqlValue>) {
      return ReadSqlValue();
    } else {
      if (IsNull()) {
        return ColumnError(absl::StatusCode::kFailedPrecondition,
                           "unexpected SQL NULL for non-optional type");
      }
      if constexpr (std::same_as<Decayed, bool>) {
        return ReadBool();
      } else if constexpr (std::signed_integral<Decayed>) {
        return ReadSigned<Decayed>();
      } else if constexpr (std::unsigned_integral<Decayed>) {
        return ReadUnsigned<Decayed>();
      } else if constexpr (std::same_as<Decayed, float> ||
                           std::same_as<Decayed, double>) {
        return ReadFloat<Decayed>();
      } else if constexpr (std::same_as<Decayed, std::string>) {
        return ReadText();
      } else if constexpr (std::same_as<Decayed, OwnedBlob>) {
        return ReadOwnedBlob();
      } else if constexpr (std::same_as<Decayed, BorrowedText>) {
        return ReadBorrowedText();
      } else if constexpr (std::same_as<Decayed, BorrowedBlob>) {
        return ReadBorrowedBlob();
      } else if constexpr (std::same_as<Decayed, UnixMicros>) {
        auto v = ReadInt64();
        if (!v.ok()) {
          return v.status();
        }
        return UnixMicros(absl::FromUnixMicros(*v));
      } else if constexpr (std::same_as<Decayed, Iso8601Utc>) {
        auto txt = ReadBorrowedText();
        if (!txt.ok()) {
          return txt.status();
        }
        auto t = read_detail::ParseTimestampText(txt->value);
        if (!t.ok()) {
          return ColumnError(absl::StatusCode::kInvalidArgument,
                             t.status().message());
        }
        return Iso8601Utc(*t);
      } else if constexpr (read_detail::HasTraitReader<Decayed>) {
        auto res = Reader<Decayed>::Read(*this);
        if (!res.ok()) {
          return AnnotateError(res.status());
        }
        return res;
      } else if constexpr (read_detail::adl_hook::HasAdlRead<Decayed>) {
        auto res = read_detail::adl_hook::InvokeAdlRead<Decayed>(*this);
        if (!res.ok()) {
          return AnnotateError(res.status());
        }
        return res;
      }
    }
  }

  // Helper to construct a safe column-scoped error without leaking cell data.
  [[nodiscard]] absl::Status ColumnError(absl::StatusCode code,
                                         std::string_view detail) const {
    std::string msg =
        absl::StrCat("SQL column ", column_index_,
                     column_name_.empty() ? "" : absl::StrCat(" (", column_name_, ")"),
                     ": ", detail);
    absl::Status st(code, msg);
    AttachSqlErrorCategory(&st, SqlErrorCategory::kInvalidData);
    return st;
  }

 private:
  absl::Status AnnotateError(const absl::Status& st) const {
    if (st.message().find("SQL column ") != std::string_view::npos) {
      return st;
    }
    return ColumnError(st.code(), st.message());
  }

  absl::StatusOr<bool> ReadBool() const {
    switch (cell_.kind) {
      case CellKind::kBool:
        return cell_.bool_val;
      case CellKind::kInt64:
        if (cell_.int_val == 0) return false;
        if (cell_.int_val == 1) return true;
        return ColumnError(absl::StatusCode::kOutOfRange,
                           "integer out of boolean range (expected 0 or 1)");
      case CellKind::kText:
      case CellKind::kPgTextWire: {
        const std::string_view s = cell_.bytes;
        if (s == "t" || s == "true" || s == "TRUE" || s == "1") return true;
        if (s == "f" || s == "false" || s == "FALSE" || s == "0") return false;
        return ColumnError(absl::StatusCode::kInvalidArgument,
                           "invalid boolean representation");
      }
      default:
        return ColumnError(absl::StatusCode::kInvalidArgument,
                           "column type cannot decode as bool");
    }
  }

  absl::StatusOr<int64_t> ReadInt64() const {
    switch (cell_.kind) {
      case CellKind::kInt64:
        return cell_.int_val;
      case CellKind::kBool:
        return cell_.bool_val ? 1 : 0;
      case CellKind::kPgTextWire: {
        int64_t out = 0;
        if (!absl::SimpleAtoi(cell_.bytes, &out)) {
          return ColumnError(absl::StatusCode::kInvalidArgument,
                             "invalid 64-bit integer encoding");
        }
        return out;
      }
      default:
        return ColumnError(absl::StatusCode::kInvalidArgument,
                           "column type cannot decode as integer");
    }
  }

  template <std::signed_integral IntT>
  absl::StatusOr<IntT> ReadSigned() const {
    auto v = ReadInt64();
    if (!v.ok()) {
      return v.status();
    }
    if (*v < static_cast<int64_t>(std::numeric_limits<IntT>::min()) ||
        *v > static_cast<int64_t>(std::numeric_limits<IntT>::max())) {
      return ColumnError(absl::StatusCode::kOutOfRange,
                         "integer overflows destination signed type");
    }
    return static_cast<IntT>(*v);
  }

  template <std::unsigned_integral UIntT>
  absl::StatusOr<UIntT> ReadUnsigned() const {
    auto v = ReadInt64();
    if (!v.ok()) {
      return v.status();
    }
    if (*v < 0) {
      return ColumnError(absl::StatusCode::kOutOfRange,
                         "negative integer cannot decode as unsigned type");
    }
    const auto u = static_cast<uint64_t>(*v);
    if (u > static_cast<uint64_t>(std::numeric_limits<UIntT>::max())) {
      return ColumnError(absl::StatusCode::kOutOfRange,
                         "integer overflows destination unsigned type");
    }
    return static_cast<UIntT>(u);
  }

  template <typename FloatT>
  absl::StatusOr<FloatT> ReadFloat() const {
    double d = 0.0;
    switch (cell_.kind) {
      case CellKind::kDouble:
        d = cell_.double_val;
        break;
      case CellKind::kInt64:
        d = static_cast<double>(cell_.int_val);
        break;
      case CellKind::kPgTextWire:
        if (!absl::SimpleAtod(cell_.bytes, &d)) {
          return ColumnError(absl::StatusCode::kInvalidArgument,
                             "invalid floating-point encoding");
        }
        break;
      default:
        return ColumnError(absl::StatusCode::kInvalidArgument,
                           "column type cannot decode as floating-point");
    }
    if (std::isnan(d) || std::isinf(d)) {
      return ColumnError(absl::StatusCode::kInvalidArgument,
                         "non-finite floating-point value rejected");
    }
    return static_cast<FloatT>(d);
  }

  absl::StatusOr<std::string> ReadText() const {
    auto v = ReadBorrowedText();
    if (!v.ok()) {
      return v.status();
    }
    return std::string(v->value);
  }

  absl::StatusOr<BorrowedText> ReadBorrowedText() const {
    if (cell_.kind == CellKind::kText || cell_.kind == CellKind::kPgTextWire) {
      return BorrowedText{cell_.bytes};
    }
    return ColumnError(absl::StatusCode::kInvalidArgument,
                       "column type cannot decode as text");
  }

  static absl::StatusOr<std::string> DecodePgByteaHex(std::string_view wire) {
    if (wire.size() >= 2 && wire[0] == '\\' && (wire[1] == 'x' || wire[1] == 'X')) {
      const std::string_view hex = wire.substr(2);
      if ((hex.size() & 1U) != 0) {
        return absl::InvalidArgumentError("odd-length PostgreSQL bytea hex");
      }
      static constexpr auto kHexLut = []() consteval {
        std::array<int8_t, 256> t{};
        t.fill(-1);
        for (int c = '0'; c <= '9'; ++c) t[static_cast<size_t>(c)] = static_cast<int8_t>(c - '0');
        for (int c = 'a'; c <= 'f'; ++c) t[static_cast<size_t>(c)] = static_cast<int8_t>(10 + (c - 'a'));
        for (int c = 'A'; c <= 'F'; ++c) t[static_cast<size_t>(c)] = static_cast<int8_t>(10 + (c - 'A'));
        return t;
      }();
      const size_t out_len = hex.size() / 2;
      std::string out(out_len, '\0');
      const unsigned char* src = reinterpret_cast<const unsigned char*>(hex.data());
      char* dst = out.data();
      for (size_t i = 0; i < out_len; ++i) {
        const int hi = kHexLut[src[i * 2]];
        const int lo = kHexLut[src[i * 2 + 1]];
        if ((hi | lo) < 0) {
          return absl::InvalidArgumentError("invalid PostgreSQL bytea hex");
        }
        dst[i] = static_cast<char>((hi << 4) | lo);
      }
      return out;
    }
    return std::string(wire);
  }

  absl::StatusOr<OwnedBlob> ReadOwnedBlob() const {
    if (cell_.kind == CellKind::kBlob || cell_.kind == CellKind::kText) {
      return OwnedBlob::FromView(cell_.bytes);
    }
    if (cell_.kind == CellKind::kPgTextWire) {
      auto decoded = DecodePgByteaHex(cell_.bytes);
      if (!decoded.ok()) {
        return ColumnError(absl::StatusCode::kInvalidArgument,
                           decoded.status().message());
      }
      return OwnedBlob(std::move(*decoded));
    }
    return ColumnError(absl::StatusCode::kInvalidArgument,
                       "column type cannot decode as binary blob");
  }

  absl::StatusOr<BorrowedBlob> ReadBorrowedBlob() const {
    if (cell_.kind == CellKind::kBlob || cell_.kind == CellKind::kText) {
      return BorrowedBlob{std::span<const std::byte>(
          reinterpret_cast<const std::byte*>(cell_.bytes.data()),
          cell_.bytes.size())};
    }
    return ColumnError(
        absl::StatusCode::kInvalidArgument,
        "column type does not support zero-copy BorrowedBlob view");
  }

  absl::StatusOr<SqlValue> ReadSqlValue() const {
    switch (cell_.kind) {
      case CellKind::kNull:
        return SqlValue::Null();
      case CellKind::kBool:
        return SqlValue::Bool(cell_.bool_val);
      case CellKind::kInt64:
        return SqlValue::Int64(cell_.int_val);
      case CellKind::kDouble:
        return SqlValue::Double(cell_.double_val);
      case CellKind::kText:
      case CellKind::kPgTextWire:
        return SqlValue::Text(std::string(cell_.bytes));
      case CellKind::kBlob:
        return SqlValue::Blob(std::string(cell_.bytes));
    }
    return SqlValue::Null();
  }

  size_t column_index_ = 0;
  std::string_view column_name_{};
  Cell cell_{};
};

}  // namespace a11::sql

#endif  // A11_SQL_READ_H_
