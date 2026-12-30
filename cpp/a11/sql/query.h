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

#ifndef A11_SQL_QUERY_H_
#define A11_SQL_QUERY_H_

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>

#include "a11/sql/bind.h"
#include "a11/sql/identifier.h"
#include "a11/sql/trusted_sql.h"
#include "a11/sql/value.h"

namespace a11::sql {

// Execution policy controlling which query provenances a connection accepts.
enum class ExecutionPolicy : uint8_t {
  // Only compile-time C++ TrustedSql and A11 relational compiler output.
  kCompileTimeOnly = 0,
  // Allows Python-authored templates (t-strings / LiteralString) in addition
  // to compile-time and relational compiler queries.
  kAllowPythonTemplates = 1,
  // Strict runtime enforcement: Python-authored templates must match a shape
  // registered in the host-controlled ApprovedCatalogue.
  kStrictCatalogue = 2,
};

// Narrow, visibly named escape hatch for intentional user-authored SQL (e.g.
// interactive SQL consoles, external migration scripts). Ordinary Query /
// TrustedSql APIs never implicitly accept this type or raw std::string.
class ExplicitRawSql final {
 public:
  static absl::StatusOr<ExplicitRawSql> UnsafeFromUserScript(
      std::string sql, std::vector<SqlValue> params = {}) {
    if (sql.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "Raw SQL must not contain embedded NUL bytes");
    }
    return ExplicitRawSql(std::move(sql), std::move(params));
  }

  [[nodiscard]] const std::string& sql() const noexcept { return sql_; }
  [[nodiscard]] const std::vector<SqlValue>& params() const noexcept {
    return params_;
  }

 private:
  ExplicitRawSql(std::string sql, std::vector<SqlValue> params)
      : sql_(std::move(sql)), params_(std::move(params)) {}
  std::string sql_;
  std::vector<SqlValue> params_;
};

// Holds one already-encoded bound scalar or its binding error. Consumed
// synchronously by Compose / Append / Format so temporaries never dangle.
class BoundArg final {
 public:
  explicit BoundArg(absl::StatusOr<SqlValue> result)
      : result_(std::move(result)) {}

  [[nodiscard]] bool ok() const noexcept { return result_.ok(); }
  [[nodiscard]] const absl::Status& status() const noexcept {
    return result_.status();
  }
  [[nodiscard]] const SqlValue& value() const { return *result_; }
  [[nodiscard]] SqlValue TakeValue() && { return std::move(*result_); }

 private:
  absl::StatusOr<SqlValue> result_;
};

// Holds an already-encoded non-empty list of bound scalar values for {:list}
// or BindList(...) expansion (distinct from scalar binding).
class BoundListArg final {
 public:
  explicit BoundListArg(absl::StatusOr<std::vector<SqlValue>> values)
      : values_(std::move(values)) {}

  [[nodiscard]] bool ok() const noexcept { return values_.ok(); }
  [[nodiscard]] const absl::Status& status() const noexcept {
    return values_.status();
  }
  [[nodiscard]] const std::vector<SqlValue>& values() const { return *values_; }
  [[nodiscard]] std::vector<SqlValue> TakeValues() && {
    return std::move(*values_);
  }

 private:
  absl::StatusOr<std::vector<SqlValue>> values_;
};

template <typename T>
requires Bindable<T>
[[nodiscard]] BoundArg Bind(const T& value) {
  return BoundArg(BindToValue(value));
}

template <size_t N>
[[nodiscard]] BoundArg Bind(const char (&literal)[N]) {
  return BoundArg(BindToValue(literal));
}

// Rejects strings and byte buffers from BindList so scalars cannot accidentally
// expand character-by-character into an IN (...) list.
template <typename R>
concept BindableListRange =
    std::ranges::input_range<R> &&
    !std::same_as<std::remove_cvref_t<R>, std::string> &&
    !std::same_as<std::remove_cvref_t<R>, std::string_view> &&
    !std::same_as<std::remove_cvref_t<R>, OwnedBlob> &&
    !std::same_as<std::remove_cvref_t<R>, BlobView> &&
    !std::same_as<std::remove_cvref_t<R>, std::span<const std::byte>> &&
    !bind_detail::IsCharArray<std::remove_cv_t<std::remove_reference_t<R>>>::
        value &&
    Bindable<std::ranges::range_value_t<R>>;

template <BindableListRange R>
[[nodiscard]] BoundListArg BindList(const R& range) {
  std::vector<SqlValue> out;
  if constexpr (std::ranges::sized_range<R>) {
    out.reserve(std::ranges::size(range));
  }
  for (const auto& elem : range) {
    auto v = BindToValue(elem);
    if (!v.ok()) {
      return BoundListArg(v.status());
    }
    out.push_back(std::move(*v));
  }
  if (out.empty()) {
    return BoundListArg(absl::InvalidArgumentError(
        "SQL bound list must not be empty (use a11::sql::FalsePredicate() for "
        "an explicit empty-set predicate)"));
  }
  return BoundListArg(std::move(out));
}

// Explicit portable false predicate for callers handling empty filter sets.
[[nodiscard]] constexpr TrustedSql FalsePredicate() noexcept {
  return TrustedSql::From<"1 = 0">();
}

// Rendered dialect-specific SQL text + ordered bound parameters + provenance.
struct RenderedQuery {
  Dialect dialect = Dialect::kSqlite;
  Provenance provenance = Provenance::kCompileTime;
  std::string sql{};
  std::vector<SqlValue> params{};
  std::vector<BackendFeature> required_features{};
  std::optional<Dialect> required_dialect{};
};

// Slot kind used by ApprovedCatalogue shape verification.
enum class TemplateSlotKind : uint8_t {
  kScalar = 0,
  kList = 1,
  kIdentifier = 2,
  kQualifiedIdentifier = 3,
  kFragment = 4,
};

// Structural template shape captured for strict runtime catalogue verification.
struct TemplateShape {
  std::vector<std::string> static_segments{};
  std::vector<TemplateSlotKind> slot_kinds{};

  [[nodiscard]] bool operator==(const TemplateShape& other) const noexcept {
    return static_segments == other.static_segments &&
           slot_kinds == other.slot_kinds;
  }
};

// Host-controlled catalogue of approved Python/runtime SQL template shapes.
// Rejects unknown shapes, altered segments, mismatched slot kinds, and runtime
// self-registration once sealed.
class ApprovedCatalogue final {
 public:
  ApprovedCatalogue() = default;

  absl::Status Register(std::string id, TemplateShape shape);
  void Seal() noexcept { sealed_ = true; }
  [[nodiscard]] bool sealed() const noexcept { return sealed_; }

  [[nodiscard]] bool IsApproved(const TemplateShape& shape) const;
  [[nodiscard]] bool MatchesId(std::string_view id,
                               const TemplateShape& shape) const;

 private:
  bool sealed_ = false;
  absl::flat_hash_map<std::string, TemplateShape> by_id_{};
};

namespace internal {
struct QueryBuilderAccess;
}  // namespace internal

// Owned, composable, provenance-carrying structured SQL query.
//
// Invariants:
// - Stores SQL syntax separately from bound parameters, identifiers, and lists.
// - Copies, moves, appends, and repeated fragment insertions preserve ordered
//   placeholders and parameters without textual scanning/substitution of values.
// - Multi-part Append is atomic: on any error the Query remains unchanged.
// - Always preserves the weakest provenance across composition & nesting.
class Query final {
 public:
  // Zero-copy view over compile-time static storage (`TrustedSql` / `FixedString`).
  struct TrustedStaticPart {
    std::string_view text{};
  };
  struct StaticPart {
    std::string text{};
  };
  struct ParamPart {
    SqlValue value{};
  };
  struct IdentifierPart {
    Identifier id;
  };
  struct QualifiedIdentifierPart {
    QualifiedIdentifier id;
  };
  struct ListPart {
    std::vector<SqlValue> values{};
  };
  using Part = std::variant<TrustedStaticPart, StaticPart, ParamPart,
                            IdentifierPart, QualifiedIdentifierPart, ListPart>;
  using PartList = absl::InlinedVector<Part, 8>;
  using FeatureList = absl::InlinedVector<BackendFeature, 4>;

  Query() = default;
  explicit Query(TrustedSql sql) {
    if (!sql.empty()) {
      parts_.emplace_back(TrustedStaticPart{sql.text()});
    }
  }

  Query(const Query&) = default;
  Query& operator=(const Query&) = default;
  Query(Query&&) noexcept = default;
  Query& operator=(Query&&) noexcept = default;

  [[nodiscard]] Provenance provenance() const noexcept { return provenance_; }
  [[nodiscard]] std::span<const Part> parts() const noexcept {
    return std::span<const Part>(parts_.data(), parts_.size());
  }
  [[nodiscard]] bool empty() const noexcept { return parts_.empty(); }
  [[nodiscard]] std::span<const BackendFeature> required_features()
      const noexcept {
    return std::span<const BackendFeature>(required_features_.data(),
                                           required_features_.size());
  }
  [[nodiscard]] std::optional<Dialect> required_dialect() const noexcept {
    return required_dialect_;
  }
  [[nodiscard]] const std::optional<std::string>& catalogue_id()
      const noexcept {
    return catalogue_id_;
  }

  // Declares an explicit engine feature requirement on this query.
  void RequireFeature(BackendFeature feature);
  // Declares an explicit dialect requirement on this query.
  void RequireDialect(Dialect dialect);

  // Atomically appends one or more trusted pieces (TrustedSql, Query,
  // BoundArg, BoundListArg, Identifier, QualifiedIdentifier, or StatusOr of
  // those). If any piece fails, `this` is completely unchanged.
  template <typename... Pieces>
  absl::Status Append(Pieces&&... pieces) {
    PartList staged;
    Provenance staged_prov = provenance_;
    FeatureList staged_features = required_features_;
    std::optional<Dialect> staged_dialect = required_dialect_;
    absl::Status st = StageAll(&staged, &staged_prov, &staged_features,
                               &staged_dialect, std::forward<Pieces>(pieces)...);
    if (!st.ok()) {
      return st;
    }
    parts_.reserve(parts_.size() + staged.size());
    for (auto& p : staged) {
      parts_.push_back(std::move(p));
    }
    provenance_ = staged_prov;
    required_features_ = std::move(staged_features);
    required_dialect_ = staged_dialect;
    lex_prevalidated_ = false;
    return absl::OkStatus();
  }

  // Renders this query for the target dialect, assigning final parameter
  // numbers (?1..?N for SQLite, $1..$N for PostgreSQL), validating parameter
  // limits, checking against manual marker collisions / literals / comments /
  // split tokens / trailing statements, and verifying dialect/capability match.
  absl::StatusOr<RenderedQuery> Render(
      Dialect dialect,
      const BackendCapabilities* absl_nullable capabilities = nullptr,
      bool allow_multi_statement = false) const;

  // Zero-param-copy rendering into caller-provided buffers for immediate
  // execution. Returned pointers borrow directly from `this->parts_`, so
  // `*this` must outlive the execution call.
  absl::Status RenderBorrowed(
      Dialect dialect, std::string* absl_nonnull sql_out,
      absl::InlinedVector<const SqlValue*, 16>* absl_nonnull param_ptrs_out,
      const BackendCapabilities* absl_nullable capabilities = nullptr,
      bool allow_multi_statement = false) const;

  // Extracts the structural TemplateShape for strict catalogue verification.
  [[nodiscard]] TemplateShape ExtractTemplateShape() const;

 private:
  friend struct internal::QueryBuilderAccess;

  static absl::Status StageAll(PartList* absl_nonnull /*staged*/,
                               Provenance* absl_nonnull /*prov*/,
                               FeatureList* absl_nonnull /*feats*/,
                               std::optional<Dialect>* absl_nonnull /*dialect*/) {
    return absl::OkStatus();
  }

  template <typename First, typename... Rest>
  static absl::Status StageAll(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull prov,
                               FeatureList* absl_nonnull feats,
                               std::optional<Dialect>* absl_nonnull dialect,
                               First&& first, Rest&&... rest) {
    ABSL_RETURN_IF_ERROR(StageOne(staged, prov, feats, dialect,
                                  std::forward<First>(first)));
    return StageAll(staged, prov, feats, dialect, std::forward<Rest>(rest)...);
  }

  static absl::Status StageOne(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull /*prov*/,
                               FeatureList* absl_nonnull /*feats*/,
                               std::optional<Dialect>* absl_nonnull /*dialect*/,
                               TrustedSql sql) {
    if (!sql.empty()) {
      staged->emplace_back(TrustedStaticPart{sql.text()});
    }
    return absl::OkStatus();
  }

  static absl::Status StageOne(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull prov,
                               FeatureList* absl_nonnull feats,
                               std::optional<Dialect>* absl_nonnull dialect,
                               const Query& sub) {
    if (sub.required_dialect_.has_value()) {
      if (dialect->has_value() && *dialect != sub.required_dialect_) {
        return absl::InvalidArgumentError(
            "Cannot compose SQL fragments with conflicting dialect "
            "requirements");
      }
      *dialect = sub.required_dialect_;
    }
    *prov = WeakestProvenance(*prov, sub.provenance_);
    for (BackendFeature f : sub.required_features_) {
      bool exists = false;
      for (BackendFeature cur : *feats) {
        if (cur == f) {
          exists = true;
          break;
        }
      }
      if (!exists) {
        feats->push_back(f);
      }
    }
    staged->reserve(staged->size() + sub.parts_.size());
    for (const Part& p : sub.parts_) {
      staged->push_back(p);
    }
    return absl::OkStatus();
  }

  static absl::Status StageOne(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull /*prov*/,
                               FeatureList* absl_nonnull /*feats*/,
                               std::optional<Dialect>* absl_nonnull /*dialect*/,
                               BoundArg arg) {
    if (!arg.ok()) {
      return arg.status();
    }
    staged->emplace_back(ParamPart{std::move(arg).TakeValue()});
    return absl::OkStatus();
  }

  static absl::Status StageOne(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull /*prov*/,
                               FeatureList* absl_nonnull /*feats*/,
                               std::optional<Dialect>* absl_nonnull /*dialect*/,
                               BoundListArg list) {
    if (!list.ok()) {
      return list.status();
    }
    auto vals = std::move(list).TakeValues();
    if (vals.empty()) {
      return absl::InvalidArgumentError("SQL bound list must not be empty");
    }
    staged->emplace_back(ListPart{std::move(vals)});
    return absl::OkStatus();
  }

  static absl::Status StageOne(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull /*prov*/,
                               FeatureList* absl_nonnull /*feats*/,
                               std::optional<Dialect>* absl_nonnull /*dialect*/,
                               Identifier id) {
    staged->emplace_back(IdentifierPart{std::move(id)});
    return absl::OkStatus();
  }

  static absl::Status StageOne(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull /*prov*/,
                               FeatureList* absl_nonnull /*feats*/,
                               std::optional<Dialect>* absl_nonnull /*dialect*/,
                               QualifiedIdentifier qid) {
    staged->emplace_back(QualifiedIdentifierPart{std::move(qid)});
    return absl::OkStatus();
  }

  template <typename T>
  static absl::Status StageOne(PartList* absl_nonnull staged,
                               Provenance* absl_nonnull prov,
                               FeatureList* absl_nonnull feats,
                               std::optional<Dialect>* absl_nonnull dialect,
                               absl::StatusOr<T> maybe) {
    if (!maybe.ok()) {
      return maybe.status();
    }
    return StageOne(staged, prov, feats, dialect, std::move(*maybe));
  }

  Provenance provenance_ = Provenance::kCompileTime;
  bool lex_prevalidated_ = false;
  PartList parts_{};
  FeatureList required_features_{};
  std::optional<Dialect> required_dialect_{};
  std::optional<std::string> catalogue_id_{};
};

// Internal bridge for the relational compiler and Python bindings to construct
// Queries with explicit non-compile-time provenance without ever exposing a
// runtime TrustedSql constructor.
namespace internal {
struct QueryBuilderAccess {
  static Query MakeWithProvenance(Provenance prov,
                                  std::optional<std::string> catalogue_id = {}) {
    Query q;
    q.provenance_ = prov;
    q.catalogue_id_ = std::move(catalogue_id);
    return q;
  }

  static void MarkLexPrevalidated(Query* absl_nonnull q, bool v) noexcept {
    q->lex_prevalidated_ = v;
  }

  static void ReserveParts(Query* absl_nonnull q, size_t n) {
    q->parts_.reserve(n);
  }

  // Zero-copy static literal segment (caller guarantees static storage lifetime
  // and no embedded NULs, e.g. from compile-time FixedString / CheckedFormatString).
  static void AppendTrustedStaticView(Query* absl_nonnull q,
                                      std::string_view text) {
    if (!text.empty()) {
      q->parts_.emplace_back(Query::TrustedStaticPart{text});
    }
  }

  static absl::Status AppendRawSegment(Query* absl_nonnull q,
                                       std::string segment) {
    if (segment.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "SQL static segment must not contain embedded NUL bytes");
    }
    if (!segment.empty()) {
      q->parts_.emplace_back(Query::StaticPart{std::move(segment)});
    }
    return absl::OkStatus();
  }

  static void AppendParamValue(Query* absl_nonnull q, SqlValue val) {
    q->parts_.emplace_back(Query::ParamPart{std::move(val)});
  }

  static absl::Status AppendListValues(Query* absl_nonnull q,
                                       std::vector<SqlValue> vals) {
    if (vals.empty()) {
      return absl::InvalidArgumentError("SQL bound list must not be empty");
    }
    q->parts_.emplace_back(Query::ListPart{std::move(vals)});
    return absl::OkStatus();
  }

  static void AppendIdentifier(Query* absl_nonnull q, Identifier id) {
    q->parts_.emplace_back(Query::IdentifierPart{std::move(id)});
  }

  static void AppendQualifiedIdentifier(Query* absl_nonnull q,
                                        QualifiedIdentifier qid) {
    q->parts_.emplace_back(Query::QualifiedIdentifierPart{std::move(qid)});
  }

  static absl::Status AppendSubquery(Query* absl_nonnull q, const Query& sub) {
    return Query::StageOne(&q->parts_, &q->provenance_, &q->required_features_,
                           &q->required_dialect_, sub);
  }
};
}  // namespace internal

// Composes trusted SQL pieces into a new owned Query.
template <typename... Pieces>
[[nodiscard]] absl::StatusOr<Query> Compose(Pieces&&... pieces) {
  Query q;
  ABSL_RETURN_IF_ERROR(q.Append(std::forward<Pieces>(pieces)...));
  return q;
}

// Joins trusted fragments (TrustedSql or Query) using a trusted separator.
[[nodiscard]] absl::StatusOr<Query> Join(TrustedSql separator,
                                         std::span<const Query> fragments);
[[nodiscard]] absl::StatusOr<Query> Join(TrustedSql separator,
                                         std::span<const TrustedSql> fragments);

// Validates ExecutionPolicy against a Query's provenance (and ApprovedCatalogue
// when policy == ExecutionPolicy::kStrictCatalogue).
[[nodiscard]] absl::Status CheckExecutionPolicy(
    const Query& query, ExecutionPolicy policy,
    const ApprovedCatalogue* absl_nullable catalogue = nullptr);

// ---- Compile-time checked Format API ----
//
// Supported format placeholders:
//   {}      -> scalar Bindable<T> or BoundArg
//   {:sql}  -> TrustedSql or Query (or StatusOr<Query>)
//   {:id}   -> Identifier or QualifiedIdentifier (or StatusOr of either)
//   {:list} -> BoundListArg or BindableListRange
//   {{ / }} -> literal '{' / '}' (e.g. for JSON operators/literals)
//
// Grammar, arity, and argument categories are checked at compile time!
// Passing a runtime format string fails to compile.
namespace format_detail {

enum class SpecKind : uint8_t {
  kScalar = 0,
  kSql = 1,
  kId = 2,
  kList = 3,
};

struct ParsedFormat {
  static constexpr size_t kMaxSlots = 64;
  size_t slot_count = 0;
  std::array<SpecKind, kMaxSlots> slots{};
  std::array<uint32_t, kMaxSlots + 1> seg_off{};
  std::array<uint32_t, kMaxSlots + 1> seg_len{};
  std::array<bool, kMaxSlots + 1> seg_has_escape{};
  bool valid = true;
  // True when consteval proved all static segments are normal-state SQL with
  // no quotes, comments, semicolons, manual markers, or glued placeholders,
  // and no {:sql} dynamic fragment slots exist — so Render can skip redundant
  // runtime lexical re-scanning without losing any validation guarantee.
  bool lex_prevalidated = false;
};

// Non-constexpr hook called inside consteval ParseFormat/CheckedFormatString
// to produce a compile-time error on invalid format strings.
void InvalidFormatString();

consteval bool IsConstevalIdentOrNum(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '$';
}

consteval bool IsConstevalSimpleCleanSegment(
    std::string_view seg, bool* absl_nonnull saw_token,
    bool* absl_nonnull last_ident_or_num) noexcept {
  for (size_t i = 0; i < seg.size(); ++i) {
    const char c = seg[i];
    if (c == '\0' || c == '\'' || c == '"' || c == ';' || c == '$' ||
        c == '?' || c == '@' || c == '-') {
      return false;
    }
    if (c == '/' && i + 1 < seg.size() && seg[i + 1] == '*') {
      return false;
    }
    if (c == ':') {
      if (i + 1 < seg.size() && seg[i + 1] == ':') {
        *saw_token = true;
        *last_ident_or_num = false;
        ++i;
        continue;
      }
      return false;
    }
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
        c == '\v') {
      *last_ident_or_num = false;
      continue;
    }
    *saw_token = true;
    *last_ident_or_num = IsConstevalIdentOrNum(c);
  }
  return true;
}

template <size_t N>
consteval ParsedFormat ParseFormat(const FixedString<N>& fmt) noexcept {
  ParsedFormat out{};
  size_t i = 0;
  const size_t len = fmt.size();
  size_t seg_start = 0;
  bool seg_escaped = false;
  while (i < len) {
    const char c = fmt.data[i];
    if (c == '{') {
      if (i + 1 < len && fmt.data[i + 1] == '{') {
        seg_escaped = true;
        i += 2;
        continue;
      }
      // Find matching '}'
      size_t j = i + 1;
      while (j < len && fmt.data[j] != '}') {
        if (fmt.data[j] == '{') {
          InvalidFormatString();
        }
        ++j;
      }
      if (j >= len) {
        InvalidFormatString();
      }
      if (out.slot_count >= ParsedFormat::kMaxSlots) {
        InvalidFormatString();
      }
      out.seg_off[out.slot_count] = static_cast<uint32_t>(seg_start);
      out.seg_len[out.slot_count] = static_cast<uint32_t>(i - seg_start);
      out.seg_has_escape[out.slot_count] = seg_escaped;
      const size_t spec_len = j - (i + 1);
      if (spec_len == 0) {
        out.slots[out.slot_count++] = SpecKind::kScalar;
      } else if (spec_len == 4 && fmt.data[i + 1] == ':' &&
                 fmt.data[i + 2] == 's' && fmt.data[i + 3] == 'q' &&
                 fmt.data[i + 4] == 'l') {
        out.slots[out.slot_count++] = SpecKind::kSql;
      } else if (spec_len == 3 && fmt.data[i + 1] == ':' &&
                 fmt.data[i + 2] == 'i' && fmt.data[i + 3] == 'd') {
        out.slots[out.slot_count++] = SpecKind::kId;
      } else if (spec_len == 5 && fmt.data[i + 1] == ':' &&
                 fmt.data[i + 2] == 'l' && fmt.data[i + 3] == 'i' &&
                 fmt.data[i + 4] == 's' && fmt.data[i + 5] == 't') {
        out.slots[out.slot_count++] = SpecKind::kList;
      } else {
        InvalidFormatString();
      }
      i = j + 1;
      seg_start = i;
      seg_escaped = false;
    } else if (c == '}') {
      if (i + 1 < len && fmt.data[i + 1] == '}') {
        seg_escaped = true;
        i += 2;
        continue;
      }
      InvalidFormatString();
    } else {
      ++i;
    }
  }
  out.seg_off[out.slot_count] = static_cast<uint32_t>(seg_start);
  out.seg_len[out.slot_count] = static_cast<uint32_t>(len - seg_start);
  out.seg_has_escape[out.slot_count] = seg_escaped;

  // Compute consteval lexical prevalidation proof.
  bool clean = true;
  bool saw_token = false;
  bool last_ident = false;
  const std::string_view raw_sv(fmt.data, len);
  for (size_t s = 0; s <= out.slot_count; ++s) {
    if (out.seg_has_escape[s]) {
      clean = false;
      break;
    }
    if (!IsConstevalSimpleCleanSegment(
            raw_sv.substr(out.seg_off[s], out.seg_len[s]), &saw_token,
            &last_ident)) {
      clean = false;
      break;
    }
    if (s < out.slot_count) {
      const SpecKind kind = out.slots[s];
      if (kind == SpecKind::kSql) {
        clean = false;
        break;
      }
      const bool is_placeholder =
          (kind == SpecKind::kScalar || kind == SpecKind::kList);
      if (is_placeholder && last_ident) {
        clean = false;
        break;
      }
      saw_token = true;
      last_ident = is_placeholder;
    }
  }
  out.lex_prevalidated = clean && saw_token;
  return out;
}

template <typename T>
struct UnwrapStatusOr {
  using type = std::remove_cvref_t<T>;
};
template <typename U>
struct UnwrapStatusOr<absl::StatusOr<U>> {
  using type = std::remove_cvref_t<U>;
};

template <SpecKind Kind, typename Arg>
consteval bool CheckArgCategory() noexcept {
  using Decayed = std::remove_cvref_t<Arg>;
  using Unwrapped = typename UnwrapStatusOr<Decayed>::type;
  if constexpr (Kind == SpecKind::kScalar) {
    return std::same_as<Decayed, BoundArg> || Bindable<Arg>;
  } else if constexpr (Kind == SpecKind::kSql) {
    return std::same_as<Unwrapped, TrustedSql> ||
           std::same_as<Unwrapped, Query>;
  } else if constexpr (Kind == SpecKind::kId) {
    return std::same_as<Unwrapped, Identifier> ||
           std::same_as<Unwrapped, QualifiedIdentifier>;
  } else if constexpr (Kind == SpecKind::kList) {
    return std::same_as<Decayed, BoundListArg> || BindableListRange<Arg>;
  }
  return false;
}

template <ParsedFormat Parsed, size_t Index>
consteval bool CheckAllArgs() noexcept {
  return Index == Parsed.slot_count;
}

template <ParsedFormat Parsed, size_t Index, typename First, typename... Rest>
consteval bool CheckAllArgs() noexcept {
  if constexpr (Index >= Parsed.slot_count) {
    return false;
  } else {
    return CheckArgCategory<Parsed.slots[Index], First>() &&
           CheckAllArgs<Parsed, Index + 1, Rest...>();
  }
}

inline absl::Status AppendFormatSegment(Query* absl_nonnull q,
                                        std::string_view raw, uint32_t off,
                                        uint32_t len, bool has_escape) {
  if (len == 0) {
    return absl::OkStatus();
  }
  const std::string_view slice = raw.substr(off, len);
  if (!has_escape) {
    // Zero-copy static literal view (guaranteed NUL-free by FixedString).
    internal::QueryBuilderAccess::AppendTrustedStaticView(q, slice);
    return absl::OkStatus();
  }
  std::string unescaped;
  unescaped.reserve(len);
  for (size_t i = 0; i < len; ++i) {
    const char c = slice[i];
    if ((c == '{' || c == '}') && i + 1 < len && slice[i + 1] == c) {
      unescaped.push_back(c);
      ++i;
    } else {
      unescaped.push_back(c);
    }
  }
  return internal::QueryBuilderAccess::AppendRawSegment(q, std::move(unescaped));
}

template <SpecKind Kind, typename Arg>
absl::Status AppendFormattedArgDirect(Query* absl_nonnull q, Arg&& arg) {
  using Decayed = std::remove_cvref_t<Arg>;
  if constexpr (Kind == SpecKind::kScalar) {
    if constexpr (std::same_as<Decayed, BoundArg>) {
      if (!arg.ok()) return arg.status();
      internal::QueryBuilderAccess::AppendParamValue(
          q, std::forward<Arg>(arg).TakeValue());
      return absl::OkStatus();
    } else {
      ABSL_ASSIGN_OR_RETURN(SqlValue val, BindToValue(arg));
      internal::QueryBuilderAccess::AppendParamValue(q, std::move(val));
      return absl::OkStatus();
    }
  } else if constexpr (Kind == SpecKind::kSql) {
    if constexpr (std::same_as<Decayed, TrustedSql>) {
      internal::QueryBuilderAccess::AppendTrustedStaticView(q, arg.text());
      return absl::OkStatus();
    } else if constexpr (std::same_as<Decayed, Query>) {
      return internal::QueryBuilderAccess::AppendSubquery(q, arg);
    } else {
      // StatusOr<TrustedSql> or StatusOr<Query>
      if (!arg.ok()) return arg.status();
      return AppendFormattedArgDirect<SpecKind::kSql>(q, *arg);
    }
  } else if constexpr (Kind == SpecKind::kId) {
    if constexpr (std::same_as<Decayed, Identifier>) {
      internal::QueryBuilderAccess::AppendIdentifier(q, std::forward<Arg>(arg));
      return absl::OkStatus();
    } else if constexpr (std::same_as<Decayed, QualifiedIdentifier>) {
      internal::QueryBuilderAccess::AppendQualifiedIdentifier(
          q, std::forward<Arg>(arg));
      return absl::OkStatus();
    } else {
      if (!arg.ok()) return arg.status();
      return AppendFormattedArgDirect<SpecKind::kId>(q, *arg);
    }
  } else if constexpr (Kind == SpecKind::kList) {
    if constexpr (std::same_as<Decayed, BoundListArg>) {
      if (!arg.ok()) return arg.status();
      return internal::QueryBuilderAccess::AppendListValues(
          q, std::forward<Arg>(arg).TakeValues());
    } else {
      BoundListArg list = BindList(arg);
      if (!list.ok()) return list.status();
      return internal::QueryBuilderAccess::AppendListValues(
          q, std::move(list).TakeValues());
    }
  }
}

template <FixedString Fmt, ParsedFormat Parsed, size_t SlotIdx,
          typename... Args>
absl::Status BuildFormatted(Query* absl_nonnull q, Args&&... args) {
  constexpr std::string_view kRaw(Fmt.data, Fmt.size());
  ABSL_RETURN_IF_ERROR(AppendFormatSegment(
      q, kRaw, Parsed.seg_off[SlotIdx], Parsed.seg_len[SlotIdx],
      Parsed.seg_has_escape[SlotIdx]));
  if constexpr (sizeof...(Args) == 0) {
    return absl::OkStatus();
  } else {
    return [&]<typename First, typename... Rest>(First&& first,
                                                 Rest&&... rest) -> absl::Status {
      ABSL_RETURN_IF_ERROR(AppendFormattedArgDirect<Parsed.slots[SlotIdx]>(
          q, std::forward<First>(first)));
      return BuildFormatted<Fmt, Parsed, SlotIdx + 1>(
          q, std::forward<Rest>(rest)...);
    }(std::forward<Args>(args)...);
  }
}

// Compile-time format string wrapper whose consteval constructor captures
// literal text and rejects runtime strings while validating grammar & args.
template <typename... Args>
struct CheckedFormatString {
  static constexpr size_t kMaxSlots = ParsedFormat::kMaxSlots;
  std::string_view raw{};
  ParsedFormat parsed{};

  template <size_t N>
  consteval CheckedFormatString(const char (&lit)[N]) noexcept {
    const FixedString<N> fs(lit);
    const ParsedFormat p = ParseFormat(fs);
    if (p.slot_count != sizeof...(Args)) {
      InvalidFormatString();
    }
    if (!CheckSpan<0, Args...>(p)) {
      InvalidFormatString();
    }
    raw = std::string_view(lit, N - 1);
    parsed = p;
  }

  template <size_t Index>
  static consteval bool CheckSpan(const ParsedFormat& p) noexcept {
    return Index == p.slot_count;
  }

  template <size_t Index, typename First, typename... Rest>
  static consteval bool CheckSpan(const ParsedFormat& p) noexcept {
    if (Index >= p.slot_count) {
      return false;
    }
    if (!CheckArgCategory<SpecKind::kScalar, First>() &&
        p.slots[Index] == SpecKind::kScalar) {
      return false;
    }
    if (!CheckArgCategory<SpecKind::kSql, First>() &&
        p.slots[Index] == SpecKind::kSql) {
      return false;
    }
    if (!CheckArgCategory<SpecKind::kId, First>() &&
        p.slots[Index] == SpecKind::kId) {
      return false;
    }
    if (!CheckArgCategory<SpecKind::kList, First>() &&
        p.slots[Index] == SpecKind::kList) {
      return false;
    }
    return CheckSpan<Index + 1, Rest...>(p);
  }
};

template <size_t SlotIdx, typename... Args>
absl::Status BuildCheckedDynamic(Query* absl_nonnull q, std::string_view fmt,
                                 const ParsedFormat& parsed, Args&&... args) {
  ABSL_RETURN_IF_ERROR(AppendFormatSegment(
      q, fmt, parsed.seg_off[SlotIdx], parsed.seg_len[SlotIdx],
      parsed.seg_has_escape[SlotIdx]));
  if constexpr (sizeof...(Args) == 0) {
    return absl::OkStatus();
  } else {
    return [&]<typename First, typename... Rest>(First&& first,
                                                 Rest&&... rest) -> absl::Status {
      switch (parsed.slots[SlotIdx]) {
        case SpecKind::kScalar:
          if constexpr (CheckArgCategory<SpecKind::kScalar, First>()) {
            ABSL_RETURN_IF_ERROR(AppendFormattedArgDirect<SpecKind::kScalar>(
                q, std::forward<First>(first)));
          }
          break;
        case SpecKind::kSql:
          if constexpr (CheckArgCategory<SpecKind::kSql, First>()) {
            ABSL_RETURN_IF_ERROR(AppendFormattedArgDirect<SpecKind::kSql>(
                q, std::forward<First>(first)));
          }
          break;
        case SpecKind::kId:
          if constexpr (CheckArgCategory<SpecKind::kId, First>()) {
            ABSL_RETURN_IF_ERROR(AppendFormattedArgDirect<SpecKind::kId>(
                q, std::forward<First>(first)));
          }
          break;
        case SpecKind::kList:
          if constexpr (CheckArgCategory<SpecKind::kList, First>()) {
            ABSL_RETURN_IF_ERROR(AppendFormattedArgDirect<SpecKind::kList>(
                q, std::forward<First>(first)));
          }
          break;
      }
      return BuildCheckedDynamic<SlotIdx + 1>(q, fmt, parsed,
                                              std::forward<Rest>(rest)...);
    }(std::forward<Args>(args)...);
  }
}

}  // namespace format_detail

// Explicit NTTP overload: sql::Format<"SELECT * FROM t WHERE id = {}">(id).
template <FixedString Fmt, typename... Args>
[[nodiscard]] absl::StatusOr<Query> Format(Args&&... args) {
  constexpr format_detail::ParsedFormat kParsed =
      format_detail::ParseFormat(Fmt);
  static_assert(kParsed.slot_count == sizeof...(Args),
                "SQL Format placeholder count does not match argument count");
  static_assert(format_detail::CheckAllArgs<kParsed, 0, Args...>(),
                "SQL Format argument does not match placeholder category "
                "({}, {:sql}, {:id}, or {:list})");
  Query q;
  internal::QueryBuilderAccess::ReserveParts(&q, 2 * sizeof...(Args) + 1);
  ABSL_RETURN_IF_ERROR((format_detail::BuildFormatted<Fmt, kParsed, 0>(
      &q, std::forward<Args>(args)...)));
  internal::QueryBuilderAccess::MarkLexPrevalidated(&q,
                                                    kParsed.lex_prevalidated);
  return q;
}

// Concise plain-literal overload: sql::Format("SELECT ... WHERE id = {}", id).
// Runtime strings fail to compile because CheckedFormatString's constructor is
// consteval and accepts only compile-time string literals.
template <typename... Args>
[[nodiscard]] absl::StatusOr<Query> Format(
    std::type_identity_t<format_detail::CheckedFormatString<Args...>> fmt,
    Args&&... args) {
  Query q;
  internal::QueryBuilderAccess::ReserveParts(&q, 2 * sizeof...(Args) + 1);
  ABSL_RETURN_IF_ERROR(format_detail::BuildCheckedDynamic<0>(
      &q, fmt.raw, fmt.parsed, std::forward<Args>(args)...));
  internal::QueryBuilderAccess::MarkLexPrevalidated(&q,
                                                    fmt.parsed.lex_prevalidated);
  return q;
}

}  // namespace a11::sql

#endif  // A11_SQL_QUERY_H_
