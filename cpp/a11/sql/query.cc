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

#include "a11/sql/query.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>

namespace a11::sql {
namespace {

constexpr bool IsIdentStart(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

constexpr bool IsIdentChar(unsigned char c) noexcept {
  return IsIdentStart(c) || (c >= '0' && c <= '9') || c == '$';
}

constexpr bool IsAsciiSpace(unsigned char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
         c == '\v';
}

// 256-byte LUT classifying characters in State::kNormal:
//   0 = ordinary non-ident/non-special punctuation (e.g. ',', '(', ')', '=', '<', '>', '+', '*')
//   1 = ordinary ident/digit character (a-z, A-Z, 0-9, '_')
//   2 = ASCII whitespace
//   3 = special lexer trigger ('\0', '\'', '"', '-', '/', ';', '$', '?', ':', '@')
constexpr std::array<uint8_t, 256> BuildNormalLexLut() noexcept {
  std::array<uint8_t, 256> t{};
  for (int i = 0; i < 256; ++i) {
    const unsigned char c = static_cast<unsigned char>(i);
    if (c == '\0' || c == '\'' || c == '"' || c == '-' || c == '/' ||
        c == ';' || c == '$' || c == '?' || c == ':' || c == '@') {
      t[static_cast<size_t>(i)] = 3;
    } else if (IsAsciiSpace(c)) {
      t[static_cast<size_t>(i)] = 2;
    } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_') {
      t[static_cast<size_t>(i)] = 1;
    } else {
      t[static_cast<size_t>(i)] = 0;
    }
  }
  return t;
}

constexpr std::array<uint8_t, 256> kNormalLexLut = BuildNormalLexLut();

inline void AppendPlaceholder(std::string* absl_nonnull out, char prefix,
                              size_t one_based_index) {
  if (one_based_index < 10) {
    char buf[2] = {prefix, static_cast<char>('0' + one_based_index)};
    out->append(buf, 2);
    return;
  }
  if (one_based_index < 100) {
    char buf[3] = {prefix, static_cast<char>('0' + (one_based_index / 10)),
                   static_cast<char>('0' + (one_based_index % 10))};
    out->append(buf, 3);
    return;
  }
  out->push_back(prefix);
  char digits[absl::numbers_internal::kFastToBufferSize];
  char* end = absl::numbers_internal::FastIntToBuffer(
      static_cast<uint64_t>(one_based_index), digits);
  out->append(digits, static_cast<size_t>(end - digits));
}

// Tracks lexical state across static SQL segments so we detect:
// - placeholders / identifiers placed inside string literals, comments,
//   quoted identifiers, or PostgreSQL dollar-quoted blocks,
// - manual parameter markers (?, ?N, $N, :name, @name) colliding with
//   generated parameter numbering,
// - unclosed literals/comments or split tokens across fragment boundaries,
// - multiple statements separated by semicolons when single-statement mode is
//   enforced.
class SqlLexValidator final {
 public:
  explicit SqlLexValidator(Dialect dialect, bool allow_multi_statement)
      : dialect_(dialect), allow_multi_statement_(allow_multi_statement) {}

  absl::Status FeedStatic(std::string_view text, bool known_nul_free = false) {
    const char* const data = text.data();
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
      if (state_ == State::kNormal) {
        // Fast inner loop over ordinary SQL characters in normal state.
        while (i < n) {
          const unsigned char c = static_cast<unsigned char>(data[i]);
          const uint8_t cls = kNormalLexLut[c];
          if (cls == 3) {
            break;
          }
          if (cls == 2) {
            last_was_ident_or_num_ = false;
            ++i;
            continue;
          }
          if (saw_semicolon_ && !allow_multi_statement_) {
            return absl::InvalidArgumentError(
                "Multiple SQL statements are rejected in single-statement "
                "query");
          }
          saw_token_ = true;
          last_was_ident_or_num_ = (cls == 1);
          ++i;
        }
        if (i >= n) {
          break;
        }

        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c == '\0') {
          return absl::InvalidArgumentError(
              "SQL fragment must not contain embedded NUL bytes");
        }
        // Comments
        if (c == '-' && i + 1 < n && data[i + 1] == '-') {
          state_ = State::kLineComment;
          last_was_ident_or_num_ = false;
          i += 2;
          continue;
        }
        if (c == '/' && i + 1 < n && data[i + 1] == '*') {
          state_ = State::kBlockComment;
          block_comment_depth_ = 1;
          last_was_ident_or_num_ = false;
          i += 2;
          continue;
        }
        // Trailing statement check after a semicolon.
        if (saw_semicolon_ && !allow_multi_statement_) {
          return absl::InvalidArgumentError(
              "Multiple SQL statements are rejected in single-statement query");
        }
        if (c == ';') {
          saw_semicolon_ = true;
          last_was_ident_or_num_ = false;
          ++i;
          continue;
        }

        saw_token_ = true;

        if (c == '\'') {
          state_ = State::kSingleQuote;
          last_was_ident_or_num_ = false;
          ++i;
          continue;
        }
        if (c == '"') {
          state_ = State::kDoubleQuote;
          last_was_ident_or_num_ = false;
          ++i;
          continue;
        }
        if (c == '$') {
          if (i + 1 < n &&
              (static_cast<unsigned char>(data[i + 1]) >= '0' &&
               static_cast<unsigned char>(data[i + 1]) <= '9')) {
            return absl::InvalidArgumentError(
                "Manual positional parameter marker ($N) is forbidden in "
                "composed trusted SQL");
          }
          if (dialect_ == Dialect::kPostgres) {
            size_t j = i + 1;
            while (j < n && data[j] != '$' &&
                   IsIdentChar(static_cast<unsigned char>(data[j]))) {
              ++j;
            }
            if (j < n && data[j] == '$') {
              dollar_tag_.assign(data + i, j - i + 1);
              state_ = State::kDollarQuote;
              last_was_ident_or_num_ = false;
              i = j + 1;
              continue;
            }
          }
          if (dialect_ == Dialect::kSqlite && i + 1 < n &&
              IsIdentStart(static_cast<unsigned char>(data[i + 1]))) {
            return absl::InvalidArgumentError(
                "Manual named parameter marker ($name) is forbidden in "
                "composed trusted SQL");
          }
          last_was_ident_or_num_ = false;
          ++i;
          continue;
        }
        if (c == '?') {
          return absl::InvalidArgumentError(
              "Manual parameter marker (?) is forbidden in composed trusted "
              "SQL");
        }
        if (c == ':') {
          if (i + 1 < n && data[i + 1] == ':') {
            last_was_ident_or_num_ = false;
            i += 2;
            continue;
          }
          if (i + 1 < n &&
              IsIdentStart(static_cast<unsigned char>(data[i + 1]))) {
            return absl::InvalidArgumentError(
                "Manual named parameter marker (:name) is forbidden in "
                "composed trusted SQL");
          }
          last_was_ident_or_num_ = false;
          ++i;
          continue;
        }
        if (c == '@' && i + 1 < n &&
            IsIdentStart(static_cast<unsigned char>(data[i + 1]))) {
          return absl::InvalidArgumentError(
              "Manual named parameter marker (@name) is forbidden in composed "
              "trusted SQL");
        }
        // Plain '-' or '/' or '@' not starting a comment/marker.
        last_was_ident_or_num_ = false;
        ++i;
        continue;
      }

      // Non-normal states: check NUL if not already guaranteed NUL-free.
      const unsigned char c = static_cast<unsigned char>(data[i]);
      if (!known_nul_free && c == '\0') {
        return absl::InvalidArgumentError(
            "SQL fragment must not contain embedded NUL bytes");
      }
      if (state_ == State::kSingleQuote) {
        if (c == '\'') {
          if (i + 1 < n && data[i + 1] == '\'') {
            i += 2;
            continue;
          }
          state_ = State::kNormal;
        }
        ++i;
      } else if (state_ == State::kDoubleQuote) {
        if (c == '"') {
          if (i + 1 < n && data[i + 1] == '"') {
            i += 2;
            continue;
          }
          state_ = State::kNormal;
        }
        ++i;
      } else if (state_ == State::kLineComment) {
        if (c == '\n') {
          state_ = State::kNormal;
        }
        ++i;
      } else if (state_ == State::kBlockComment) {
        if (dialect_ == Dialect::kPostgres && c == '/' && i + 1 < n &&
            data[i + 1] == '*') {
          ++block_comment_depth_;
          i += 2;
          continue;
        }
        if (c == '*' && i + 1 < n && data[i + 1] == '/') {
          --block_comment_depth_;
          if (block_comment_depth_ == 0) {
            state_ = State::kNormal;
          }
          i += 2;
          continue;
        }
        ++i;
      } else if (state_ == State::kDollarQuote) {
        if (c == '$' && i + dollar_tag_.size() <= n &&
            text.substr(i, dollar_tag_.size()) == dollar_tag_) {
          i += dollar_tag_.size();
          dollar_tag_.clear();
          state_ = State::kNormal;
          continue;
        }
        ++i;
      }
    }
    return absl::OkStatus();
  }

  // Validates that a generated parameter placeholder or quoted identifier is
  // inserted in normal lexical context (never inside quotes/comments or glued
  // onto an adjacent identifier token).
  absl::Status ValidateHoleInsertion(bool is_placeholder) {
    if (state_ != State::kNormal) {
      return absl::InvalidArgumentError(
          "SQL placeholder or identifier cannot be inserted inside a string "
          "literal, quoted identifier, dollar-quote, or comment");
    }
    if (saw_semicolon_ && !allow_multi_statement_) {
      return absl::InvalidArgumentError(
          "Multiple SQL statements are rejected in single-statement query");
    }
    if (is_placeholder && last_was_ident_or_num_) {
      return absl::InvalidArgumentError(
          "SQL placeholder cannot be glued directly to a preceding identifier "
          "or numeric token");
    }
    saw_token_ = true;
    last_was_ident_or_num_ = is_placeholder;
    return absl::OkStatus();
  }

  absl::Status Finish() const {
    if (state_ == State::kSingleQuote) {
      return absl::InvalidArgumentError("Unterminated SQL string literal");
    }
    if (state_ == State::kDoubleQuote) {
      return absl::InvalidArgumentError("Unterminated SQL quoted identifier");
    }
    if (state_ == State::kBlockComment) {
      return absl::InvalidArgumentError("Unterminated SQL block comment");
    }
    if (state_ == State::kDollarQuote) {
      return absl::InvalidArgumentError("Unterminated PostgreSQL dollar-quote");
    }
    if (!saw_token_) {
      return absl::InvalidArgumentError("SQL query is empty");
    }
    return absl::OkStatus();
  }

 private:
  enum class State : uint8_t {
    kNormal = 0,
    kSingleQuote = 1,
    kDoubleQuote = 2,
    kLineComment = 3,
    kBlockComment = 4,
    kDollarQuote = 5,
  };

  Dialect dialect_;
  bool allow_multi_statement_ = false;
  State state_ = State::kNormal;
  int block_comment_depth_ = 0;
  std::string dollar_tag_{};
  bool saw_semicolon_ = false;
  bool saw_token_ = false;
  bool last_was_ident_or_num_ = false;
};

inline absl::Status ValidateBackendParamCompatibility(const SqlValue& val,
                                                      Dialect dialect) {
  if (const auto* be = val.AsBackendEncoded()) {
    if (be->target_dialect != dialect) {
      return absl::FailedPreconditionError(
          absl::StrCat("Backend-encoded SQL parameter targets '",
                       DialectName(be->target_dialect), "' but query runs on '",
                       DialectName(dialect), "'"));
    }
  }
  if (dialect == Dialect::kPostgres &&
      std::holds_alternative<std::string>(val.data)) {
    const auto& s = std::get<std::string>(val.data);
    if (s.find('\0') != std::string::npos) {
      return absl::InvalidArgumentError(
          "PostgreSQL text parameter must not contain embedded NUL bytes (use "
          "BlobView/OwnedBlob for binary payloads)");
    }
  }
  return absl::OkStatus();
}

void EstimateRenderCapacity(std::span<const Query::Part> parts,
                            size_t* absl_nonnull sql_bytes_out,
                            size_t* absl_nonnull param_count_out) noexcept {
  size_t sql_bytes = 0;
  size_t param_count = 0;
  for (const Query::Part& part : parts) {
    if (const auto* ts = std::get_if<Query::TrustedStaticPart>(&part)) {
      sql_bytes += ts->text.size();
    } else if (const auto* s = std::get_if<Query::StaticPart>(&part)) {
      sql_bytes += s->text.size();
    } else if (std::holds_alternative<Query::ParamPart>(part)) {
      sql_bytes += 4;
      ++param_count;
    } else if (const auto* lp = std::get_if<Query::ListPart>(&part)) {
      sql_bytes += lp->values.size() * 6;
      param_count += lp->values.size();
    } else if (const auto* id = std::get_if<Query::IdentifierPart>(&part)) {
      sql_bytes += id->id.name().size() + 4;
    } else if (const auto* qid =
                   std::get_if<Query::QualifiedIdentifierPart>(&part)) {
      sql_bytes += qid->id.parts().size() * 16;
    }
  }
  *sql_bytes_out = sql_bytes;
  *param_count_out = param_count;
}

}  // namespace

absl::Status ApprovedCatalogue::Register(std::string id, TemplateShape shape) {
  if (sealed_) {
    return absl::PermissionDeniedError(
        "ApprovedCatalogue is sealed; runtime template registration is "
        "forbidden");
  }
  if (id.empty()) {
    return absl::InvalidArgumentError(
        "ApprovedCatalogue template id must not be empty");
  }
  auto [it, inserted] = by_id_.emplace(std::move(id), std::move(shape));
  if (!inserted) {
    return absl::AlreadyExistsError("ApprovedCatalogue id already registered");
  }
  return absl::OkStatus();
}

bool ApprovedCatalogue::IsApproved(const TemplateShape& shape) const {
  for (const auto& [id, registered] : by_id_) {
    if (registered == shape) {
      return true;
    }
  }
  return false;
}

bool ApprovedCatalogue::MatchesId(std::string_view id,
                                  const TemplateShape& shape) const {
  auto it = by_id_.find(id);
  if (it == by_id_.end()) {
    return false;
  }
  return it->second == shape;
}

void Query::RequireFeature(BackendFeature feature) {
  for (BackendFeature existing : required_features_) {
    if (existing == feature) {
      return;
    }
  }
  required_features_.push_back(feature);
}

void Query::RequireDialect(Dialect dialect) { required_dialect_ = dialect; }

TemplateShape Query::ExtractTemplateShape() const {
  TemplateShape shape;
  std::string current_static;
  for (const Part& part : parts_) {
    if (const auto* ts = std::get_if<TrustedStaticPart>(&part)) {
      current_static.append(ts->text);
    } else if (const auto* s = std::get_if<StaticPart>(&part)) {
      current_static.append(s->text);
    } else if (std::holds_alternative<ParamPart>(part)) {
      shape.static_segments.push_back(std::move(current_static));
      current_static.clear();
      shape.slot_kinds.push_back(TemplateSlotKind::kScalar);
    } else if (std::holds_alternative<ListPart>(part)) {
      shape.static_segments.push_back(std::move(current_static));
      current_static.clear();
      shape.slot_kinds.push_back(TemplateSlotKind::kList);
    } else if (std::holds_alternative<IdentifierPart>(part)) {
      shape.static_segments.push_back(std::move(current_static));
      current_static.clear();
      shape.slot_kinds.push_back(TemplateSlotKind::kIdentifier);
    } else if (std::holds_alternative<QualifiedIdentifierPart>(part)) {
      shape.static_segments.push_back(std::move(current_static));
      current_static.clear();
      shape.slot_kinds.push_back(TemplateSlotKind::kQualifiedIdentifier);
    }
  }
  shape.static_segments.push_back(std::move(current_static));
  return shape;
}

absl::Status Query::RenderBorrowed(
    Dialect dialect, std::string* absl_nonnull sql_out,
    absl::InlinedVector<const SqlValue*, 16>* absl_nonnull param_ptrs_out,
    const BackendCapabilities* absl_nullable capabilities,
    bool allow_multi_statement) const {
  if (required_dialect_.has_value() && *required_dialect_ != dialect) {
    absl::Status st = absl::FailedPreconditionError(
        absl::StrCat("SQL query requires dialect '",
                     DialectName(*required_dialect_),
                     "' but execution target is '", DialectName(dialect), "'"));
    AttachSqlErrorCategory(&st, SqlErrorCategory::kUnsupportedFeature);
    return st;
  }
  if (capabilities != nullptr) {
    for (BackendFeature feat : required_features_) {
      if (!capabilities->Supports(feat)) {
        return UnsupportedFeatureError(feat, dialect);
      }
    }
  }

  const size_t max_params =
      capabilities != nullptr
          ? capabilities->max_parameters
          : (dialect == Dialect::kSqlite ? size_t{32766} : size_t{65535});

  size_t est_sql = 0;
  size_t est_params = 0;
  EstimateRenderCapacity(parts(), &est_sql, &est_params);
  if (est_params > max_params) {
    return absl::ResourceExhaustedError(absl::StrCat(
        "SQL query exceeds backend parameter limit (", max_params, ")"));
  }
  sql_out->clear();
  if (sql_out->capacity() < est_sql) {
    sql_out->reserve(est_sql);
  }
  param_ptrs_out->clear();
  if (est_params > param_ptrs_out->capacity()) {
    param_ptrs_out->reserve(est_params);
  }

  const char prefix = (dialect == Dialect::kSqlite) ? '?' : '$';
  if (lex_prevalidated_) {
    // Compile-time consteval proof guarantees every static segment is clean,
    // NUL-free, quote-free, comment-free, marker-free, semicolon-free, and
    // hole-boundary-safe; skip redundant runtime byte-by-byte lexing.
    for (const Part& part : parts_) {
      if (const auto* ts = std::get_if<TrustedStaticPart>(&part)) {
        sql_out->append(ts->text.data(), ts->text.size());
      } else if (const auto* s = std::get_if<StaticPart>(&part)) {
        sql_out->append(s->text.data(), s->text.size());
      } else if (const auto* pp = std::get_if<ParamPart>(&part)) {
        ABSL_RETURN_IF_ERROR(
            ValidateBackendParamCompatibility(pp->value, dialect));
        if (param_ptrs_out->size() >= max_params) {
          return absl::ResourceExhaustedError(absl::StrCat(
              "SQL query exceeds backend parameter limit (", max_params, ")"));
        }
        param_ptrs_out->push_back(&pp->value);
        AppendPlaceholder(sql_out, prefix, param_ptrs_out->size());
      } else if (const auto* lp = std::get_if<ListPart>(&part)) {
        const auto& vals = lp->values;
        if (vals.empty()) {
          return absl::InvalidArgumentError("SQL bound list must not be empty");
        }
        if (vals.size() > max_params ||
            param_ptrs_out->size() > max_params - vals.size()) {
          return absl::ResourceExhaustedError(absl::StrCat(
              "SQL query list exceeds backend parameter limit (", max_params,
              ")"));
        }
        for (size_t i = 0; i < vals.size(); ++i) {
          ABSL_RETURN_IF_ERROR(
              ValidateBackendParamCompatibility(vals[i], dialect));
          if (i > 0) {
            sql_out->append(", ", 2);
          }
          param_ptrs_out->push_back(&vals[i]);
          AppendPlaceholder(sql_out, prefix, param_ptrs_out->size());
        }
      } else if (const auto* id = std::get_if<IdentifierPart>(&part)) {
        sql_out->append(id->id.Quote());
      } else if (const auto* qid = std::get_if<QualifiedIdentifierPart>(&part)) {
        sql_out->append(qid->id.Quote());
      }
    }
    return absl::OkStatus();
  }

  SqlLexValidator validator(dialect, allow_multi_statement);

  for (const Part& part : parts_) {
    if (const auto* ts = std::get_if<TrustedStaticPart>(&part)) {
      ABSL_RETURN_IF_ERROR(validator.FeedStatic(ts->text, /*known_nul_free=*/true));
      sql_out->append(ts->text.data(), ts->text.size());
    } else if (const auto* s = std::get_if<StaticPart>(&part)) {
      ABSL_RETURN_IF_ERROR(validator.FeedStatic(s->text, /*known_nul_free=*/false));
      sql_out->append(s->text.data(), s->text.size());
    } else if (const auto* pp = std::get_if<ParamPart>(&part)) {
      ABSL_RETURN_IF_ERROR(validator.ValidateHoleInsertion(true));
      ABSL_RETURN_IF_ERROR(ValidateBackendParamCompatibility(pp->value, dialect));
      if (param_ptrs_out->size() >= max_params) {
        return absl::ResourceExhaustedError(absl::StrCat(
            "SQL query exceeds backend parameter limit (", max_params, ")"));
      }
      param_ptrs_out->push_back(&pp->value);
      AppendPlaceholder(sql_out, prefix, param_ptrs_out->size());
    } else if (const auto* lp = std::get_if<ListPart>(&part)) {
      ABSL_RETURN_IF_ERROR(validator.ValidateHoleInsertion(true));
      const auto& vals = lp->values;
      if (vals.empty()) {
        return absl::InvalidArgumentError("SQL bound list must not be empty");
      }
      if (vals.size() > max_params ||
          param_ptrs_out->size() > max_params - vals.size()) {
        return absl::ResourceExhaustedError(absl::StrCat(
            "SQL query list exceeds backend parameter limit (", max_params,
            ")"));
      }
      for (size_t i = 0; i < vals.size(); ++i) {
        ABSL_RETURN_IF_ERROR(
            ValidateBackendParamCompatibility(vals[i], dialect));
        if (i > 0) {
          sql_out->append(", ", 2);
        }
        param_ptrs_out->push_back(&vals[i]);
        AppendPlaceholder(sql_out, prefix, param_ptrs_out->size());
      }
    } else if (const auto* id = std::get_if<IdentifierPart>(&part)) {
      ABSL_RETURN_IF_ERROR(validator.ValidateHoleInsertion(false));
      sql_out->append(id->id.Quote());
    } else if (const auto* qid = std::get_if<QualifiedIdentifierPart>(&part)) {
      ABSL_RETURN_IF_ERROR(validator.ValidateHoleInsertion(false));
      sql_out->append(qid->id.Quote());
    }
  }

  ABSL_RETURN_IF_ERROR(validator.Finish());
  return absl::OkStatus();
}

absl::StatusOr<RenderedQuery> Query::Render(
    Dialect dialect, const BackendCapabilities* absl_nullable capabilities,
    bool allow_multi_statement) const {
  RenderedQuery rendered;
  rendered.dialect = dialect;
  rendered.provenance = provenance_;
  rendered.required_features.assign(required_features_.begin(),
                                    required_features_.end());
  rendered.required_dialect = required_dialect_;

  absl::InlinedVector<const SqlValue*, 16> param_ptrs;
  ABSL_RETURN_IF_ERROR(RenderBorrowed(dialect, &rendered.sql, &param_ptrs,
                                      capabilities, allow_multi_statement));
  rendered.params.reserve(param_ptrs.size());
  for (const SqlValue* p : param_ptrs) {
    rendered.params.push_back(*p);
  }
  return rendered;
}

absl::StatusOr<Query> Join(TrustedSql separator,
                           std::span<const Query> fragments) {
  if (fragments.empty()) {
    return absl::InvalidArgumentError(
        "SQL Join requires at least one fragment");
  }
  Query out;
  size_t total_parts = fragments.size() > 1 ? fragments.size() - 1 : 0;
  for (const auto& f : fragments) {
    total_parts += f.parts().size();
  }
  internal::QueryBuilderAccess::ReserveParts(&out, total_parts);
  for (size_t i = 0; i < fragments.size(); ++i) {
    if (i > 0) {
      internal::QueryBuilderAccess::AppendTrustedStaticView(&out,
                                                            separator.text());
    }
    ABSL_RETURN_IF_ERROR(
        internal::QueryBuilderAccess::AppendSubquery(&out, fragments[i]));
  }
  return out;
}

absl::StatusOr<Query> Join(TrustedSql separator,
                           std::span<const TrustedSql> fragments) {
  if (fragments.empty()) {
    return absl::InvalidArgumentError(
        "SQL Join requires at least one fragment");
  }
  Query out;
  internal::QueryBuilderAccess::ReserveParts(&out, fragments.size() * 2 - 1);
  for (size_t i = 0; i < fragments.size(); ++i) {
    if (i > 0) {
      internal::QueryBuilderAccess::AppendTrustedStaticView(&out,
                                                            separator.text());
    }
    internal::QueryBuilderAccess::AppendTrustedStaticView(&out,
                                                          fragments[i].text());
  }
  return out;
}

absl::Status CheckExecutionPolicy(
    const Query& query, ExecutionPolicy policy,
    const ApprovedCatalogue* absl_nullable catalogue) {
  const Provenance prov = query.provenance();
  if (prov == Provenance::kExplicitRaw) {
    absl::Status st = absl::PermissionDeniedError(
        "Raw SQL provenance cannot execute through the trusted SQL API");
    AttachSqlErrorCategory(&st, SqlErrorCategory::kProvenanceRejected);
    return st;
  }
  if (prov == Provenance::kCompileTime ||
      prov == Provenance::kRelationalCompiler) {
    return absl::OkStatus();
  }
  if (policy == ExecutionPolicy::kCompileTimeOnly) {
    absl::Status st = absl::PermissionDeniedError(absl::StrCat(
        "Execution policy 'compile_time_only' rejected query with provenance '",
        ProvenanceName(prov), "'"));
    AttachSqlErrorCategory(&st, SqlErrorCategory::kProvenanceRejected);
    return st;
  }
  if (policy == ExecutionPolicy::kAllowPythonTemplates) {
    return absl::OkStatus();
  }
  // ExecutionPolicy::kStrictCatalogue
  if (catalogue == nullptr) {
    absl::Status st = absl::PermissionDeniedError(
        "Strict catalogue policy requires a host-controlled ApprovedCatalogue");
    AttachSqlErrorCategory(&st, SqlErrorCategory::kProvenanceRejected);
    return st;
  }
  const TemplateShape shape = query.ExtractTemplateShape();
  const bool approved = query.catalogue_id().has_value()
                            ? catalogue->MatchesId(*query.catalogue_id(), shape)
                            : catalogue->IsApproved(shape);
  if (!approved) {
    absl::Status st = absl::PermissionDeniedError(
        "Strict catalogue policy rejected unapproved or altered SQL template "
        "shape");
    AttachSqlErrorCategory(&st, SqlErrorCategory::kProvenanceRejected);
    return st;
  }
  return absl::OkStatus();
}

}  // namespace a11::sql
