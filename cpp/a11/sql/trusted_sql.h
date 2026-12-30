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

#ifndef A11_SQL_TRUSTED_SQL_H_
#define A11_SQL_TRUSTED_SQL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include <absl/base/nullability.h>

namespace a11::sql {

// Provenance tracks where SQL syntax originated. Composition, nesting,
// caching, and execution always preserve the weakest provenance.
enum class Provenance : uint8_t {
  // Compile-time immutable C++ literal/constexpr syntax (strongest).
  kCompileTime = 0,
  // Generated strictly by A11's relational dialect compiler.
  kRelationalCompiler = 1,
  // Verified against a host-controlled ApprovedCatalogue shape.
  kApprovedCatalogue = 2,
  // Python template / format string (t-string or LiteralString). Cannot be
  // promoted into a C++ TrustedSql or compile-time-only execution policy.
  kPythonTemplate = 3,
  // Explicit raw SQL escape hatch for intentional SQL consoles/scripts only.
  kExplicitRaw = 4,
};

[[nodiscard]] constexpr Provenance WeakestProvenance(Provenance a,
                                                     Provenance b) noexcept {
  return static_cast<uint8_t>(a) >= static_cast<uint8_t>(b) ? a : b;
}

[[nodiscard]] constexpr std::string_view ProvenanceName(
    Provenance provenance) noexcept {
  switch (provenance) {
    case Provenance::kCompileTime:
      return "compile_time";
    case Provenance::kRelationalCompiler:
      return "relational_compiler";
    case Provenance::kApprovedCatalogue:
      return "approved_catalogue";
    case Provenance::kPythonTemplate:
      return "python_template";
    case Provenance::kExplicitRaw:
      return "explicit_raw";
  }
  return "unknown";
}

// Structural fixed-length compile-time string usable as a C++20 non-type
// template parameter. Rejects unterminated arrays and embedded NUL bytes at
// constant evaluation time.
template <size_t N>
struct FixedString {
  static_assert(N >= 1, "FixedString requires at least a NUL terminator");

  char data[N]{};

  consteval FixedString(const char (&src)[N]) noexcept {
    // Reject unterminated arrays and embedded NUL characters during consteval.
    if (src[N - 1] != '\0') {
      InvalidLiteral();
    }
    for (size_t i = 0; i + 1 < N; ++i) {
      if (src[i] == '\0') {
        InvalidLiteral();
      }
      data[i] = src[i];
    }
    data[N - 1] = '\0';
  }

  // Non-consteval failure hook: calling a non-constexpr function inside a
  // consteval constructor causes a compile-time error.
  static void InvalidLiteral();

  static constexpr size_t kSize = N - 1;

  [[nodiscard]] constexpr size_t size() const noexcept { return N - 1; }
  [[nodiscard]] constexpr bool empty() const noexcept { return N == 1; }
  [[nodiscard]] constexpr const char* absl_nonnull c_str() const noexcept {
    return data;
  }
  [[nodiscard]] constexpr std::string_view view() const noexcept {
    return std::string_view(data, N - 1);
  }
  [[nodiscard]] constexpr char operator[](size_t i) const noexcept {
    return data[i];
  }
};

template <size_t N>
FixedString(const char (&)[N]) -> FixedString<N>;

// Concatenates two FixedStrings at compile time into a new FixedString.
template <size_t N1, size_t N2>
consteval auto ConcatFixed(const FixedString<N1>& a,
                           const FixedString<N2>& b) noexcept {
  char buf[N1 + N2 - 1]{};
  for (size_t i = 0; i + 1 < N1; ++i) {
    buf[i] = a.data[i];
  }
  for (size_t j = 0; j + 1 < N2; ++j) {
    buf[N1 - 1 + j] = b.data[j];
  }
  buf[N1 + N2 - 2] = '\0';
  return FixedString<N1 + N2 - 1>(buf);
}

namespace internal {

// Stores immutable static character data for each distinct compile-time
// FixedString NTTP so TrustedSql never points to temporary consteval storage
// or mutable static arrays.
template <FixedString Text>
struct StaticSqlStorage {
  static constexpr auto kText = Text;
  static constexpr std::string_view view() noexcept {
    return std::string_view(kText.data, kText.size());
  }
};

struct TrustedSqlAccess;

}  // namespace internal

// Immutable, non-aggregate carrier of compile-time SQL syntax.
//
// Invariants:
// - No public runtime string/string_view/char* constructor.
// - No mutable access to the underlying character buffer.
// - No implicit conversion to std::string or std::string_view.
// - Always points to static immutable storage materialized from a FixedString
//   NTTP, so it can never dangle or alias mutable static buffers.
class TrustedSql final {
 public:
  constexpr TrustedSql() noexcept : text_("") {}
  constexpr TrustedSql(const TrustedSql&) noexcept = default;
  constexpr TrustedSql& operator=(const TrustedSql&) noexcept = default;

  // Explicit deletions prevent accidental construction from runtime strings.
  TrustedSql(const char* absl_nullable) = delete;
  TrustedSql(std::string_view) = delete;

  template <FixedString Text>
  [[nodiscard]] static consteval TrustedSql From() noexcept {
    return TrustedSql(internal::StaticSqlStorage<Text>::view(), PrivateTag{});
  }

  template <FixedString Text>
  [[nodiscard]] static consteval TrustedSql From(
      std::integral_constant<bool, true>) noexcept {
    return From<Text>();
  }

  [[nodiscard]] constexpr std::string_view text() const noexcept {
    return text_;
  }
  [[nodiscard]] constexpr size_t size() const noexcept { return text_.size(); }
  [[nodiscard]] constexpr bool empty() const noexcept { return text_.empty(); }

  [[nodiscard]] constexpr bool operator==(
      const TrustedSql& other) const noexcept {
    return text_ == other.text_;
  }

 private:
  struct PrivateTag {};
  friend struct internal::TrustedSqlAccess;

  constexpr TrustedSql(std::string_view text, PrivateTag) noexcept
      : text_(text) {}

  std::string_view text_;
};

// Compile-time concatenation of two FixedStrings returning TrustedSql.
template <FixedString A, FixedString B>
[[nodiscard]] consteval TrustedSql ConcatTrusted() noexcept {
  return TrustedSql::From<ConcatFixed(A, B)>();
}

namespace literals {

// Opt-in compile-time trusted SQL literal: "SELECT 1"_sql.
template <FixedString Text>
[[nodiscard]] consteval TrustedSql operator""_sql() noexcept {
  return TrustedSql::From<Text>();
}

}  // namespace literals

}  // namespace a11::sql

#endif  // A11_SQL_TRUSTED_SQL_H_
