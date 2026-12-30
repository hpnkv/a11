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

#include "a11/sql/relational.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/str_cat.h>

namespace a11::sql {
namespace {

using internal::QueryBuilderAccess;

class Compiler final {
 public:
  explicit Compiler(const BackendCapabilities& caps) : caps_(caps) {}

  absl::Status Require(BackendFeature feature, std::string_view op_name,
                       Query* absl_nonnull q) {
    if (!caps_.Supports(feature)) {
      return UnsupportedFeatureError(feature, caps_.dialect, op_name);
    }
    q->RequireFeature(feature);
    bool exists = false;
    for (BackendFeature f : required_features_) {
      if (f == feature) {
        exists = true;
        break;
      }
    }
    if (!exists) {
      required_features_.push_back(feature);
    }
    return absl::OkStatus();
  }

  absl::Status EmitId(Query* absl_nonnull q, std::string_view name) {
    ABSL_ASSIGN_OR_RETURN(auto id, Identifier::Create(name));
    QueryBuilderAccess::AppendIdentifier(q, std::move(id));
    return absl::OkStatus();
  }

  absl::Status EmitQualifiedId(Query* absl_nonnull q,
                               std::optional<std::string_view> qualifier,
                               std::string_view name) {
    if (qualifier.has_value()) {
      ABSL_ASSIGN_OR_RETURN(auto qid,
                            QualifiedIdentifier::FromNames({*qualifier, name}));
      QueryBuilderAccess::AppendQualifiedIdentifier(q, std::move(qid));
      return absl::OkStatus();
    }
    return EmitId(q, name);
  }

  template <size_t N>
  absl::Status EmitRaw(Query* absl_nonnull q, const char (&lit)[N]) {
    QueryBuilderAccess::AppendTrustedStaticView(
        q, std::string_view(lit, N - 1));
    return absl::OkStatus();
  }
  absl::Status EmitRaw(Query* absl_nonnull q, const char* absl_nonnull lit) {
    QueryBuilderAccess::AppendTrustedStaticView(q, std::string_view(lit));
    return absl::OkStatus();
  }
  absl::Status EmitRaw(Query* absl_nonnull q, std::string_view static_literal) {
    QueryBuilderAccess::AppendTrustedStaticView(q, static_literal);
    return absl::OkStatus();
  }
  absl::Status EmitRaw(Query* absl_nonnull, const std::string&) = delete;

  absl::Status EmitOwnedRaw(Query* absl_nonnull q, std::string text) {
    return QueryBuilderAccess::AppendRawSegment(q, std::move(text));
  }

  absl::Status EmitExpr(Query* absl_nonnull q,
                        const std::shared_ptr<const Expr>& expr) {
    if (expr == nullptr) {
      return absl::InvalidArgumentError("Relational expression must not be null");
    }
    if (std::holds_alternative<Expr::ColumnRef>(expr->node)) {
      const auto& col = std::get<Expr::ColumnRef>(expr->node);
      return EmitQualifiedId(
          q,
          col.table_alias.has_value()
              ? std::optional<std::string_view>(*col.table_alias)
              : std::nullopt,
          col.column);
    }
    if (std::holds_alternative<Expr::BoundLiteral>(expr->node)) {
      const auto& lit = std::get<Expr::BoundLiteral>(expr->node);
      QueryBuilderAccess::AppendParamValue(q, lit.value);
      return absl::OkStatus();
    }
    if (std::holds_alternative<Expr::CurrentTimestamp>(expr->node)) {
      if (caps_.dialect == Dialect::kPostgres) {
        return EmitRaw(q, "CURRENT_TIMESTAMP");
      }
      return EmitRaw(q, "strftime('%Y-%m-%dT%H:%M:%fZ', 'now')");
    }
    if (std::holds_alternative<Expr::Unary>(expr->node)) {
      const auto& u = std::get<Expr::Unary>(expr->node);
      switch (u.op) {
        case Expr::UnaryOp::kNot:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "(NOT "));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, u.operand));
          return EmitRaw(q, ")");
        case Expr::UnaryOp::kIsNull:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, u.operand));
          return EmitRaw(q, " IS NULL)");
        case Expr::UnaryOp::kIsNotNull:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, u.operand));
          return EmitRaw(q, " IS NOT NULL)");
        case Expr::UnaryOp::kLower:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "LOWER("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, u.operand));
          return EmitRaw(q, ")");
      }
    }
    if (std::holds_alternative<Expr::Binary>(expr->node)) {
      const auto& b = std::get<Expr::Binary>(expr->node);
      if (b.op == Expr::BinaryOp::kILike) {
        ABSL_RETURN_IF_ERROR(
            Require(BackendFeature::kCaseInsensitiveLike, "ilike", q));
        if (caps_.dialect == Dialect::kPostgres) {
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, b.lhs));
          ABSL_RETURN_IF_ERROR(EmitRaw(q, " ILIKE "));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, b.rhs));
          return EmitRaw(q, ")");
        }
        // SQLite equivalent: LOWER(lhs) LIKE LOWER(rhs).
        ABSL_RETURN_IF_ERROR(EmitRaw(q, "(LOWER("));
        ABSL_RETURN_IF_ERROR(EmitExpr(q, b.lhs));
        ABSL_RETURN_IF_ERROR(EmitRaw(q, ") LIKE LOWER("));
        ABSL_RETURN_IF_ERROR(EmitExpr(q, b.rhs));
        return EmitRaw(q, "))");
      }
      if (b.op == Expr::BinaryOp::kIsDistinctFrom ||
          b.op == Expr::BinaryOp::kIsNotDistinctFrom) {
        ABSL_RETURN_IF_ERROR(
            Require(BackendFeature::kIsDistinctFrom, "null_safe_compare", q));
        ABSL_RETURN_IF_ERROR(EmitRaw(q, "("));
        ABSL_RETURN_IF_ERROR(EmitExpr(q, b.lhs));
        if (caps_.dialect == Dialect::kPostgres) {
          ABSL_RETURN_IF_ERROR(EmitRaw(
              q, b.op == Expr::BinaryOp::kIsDistinctFrom
                     ? " IS DISTINCT FROM "
                     : " IS NOT DISTINCT FROM "));
        } else {
          ABSL_RETURN_IF_ERROR(EmitRaw(
              q, b.op == Expr::BinaryOp::kIsDistinctFrom ? " IS NOT "
                                                         : " IS "));
        }
        ABSL_RETURN_IF_ERROR(EmitExpr(q, b.rhs));
        return EmitRaw(q, ")");
      }
      std::string_view op_sql;
      switch (b.op) {
        case Expr::BinaryOp::kEq:
          op_sql = " = ";
          break;
        case Expr::BinaryOp::kNe:
          op_sql = " <> ";
          break;
        case Expr::BinaryOp::kLt:
          op_sql = " < ";
          break;
        case Expr::BinaryOp::kLe:
          op_sql = " <= ";
          break;
        case Expr::BinaryOp::kGt:
          op_sql = " > ";
          break;
        case Expr::BinaryOp::kGe:
          op_sql = " >= ";
          break;
        case Expr::BinaryOp::kLike:
          op_sql = " LIKE ";
          break;
        case Expr::BinaryOp::kAnd:
          op_sql = " AND ";
          break;
        case Expr::BinaryOp::kOr:
          op_sql = " OR ";
          break;
        case Expr::BinaryOp::kAdd:
          op_sql = " + ";
          break;
        case Expr::BinaryOp::kSub:
          op_sql = " - ";
          break;
        case Expr::BinaryOp::kConcat:
          op_sql = " || ";
          break;
        default:
          return absl::InvalidArgumentError("Unsupported binary operator");
      }
      ABSL_RETURN_IF_ERROR(EmitRaw(q, "("));
      ABSL_RETURN_IF_ERROR(EmitExpr(q, b.lhs));
      ABSL_RETURN_IF_ERROR(EmitRaw(q, op_sql));
      ABSL_RETURN_IF_ERROR(EmitExpr(q, b.rhs));
      return EmitRaw(q, ")");
    }
    if (std::holds_alternative<Expr::InList>(expr->node)) {
      const auto& in = std::get<Expr::InList>(expr->node);
      if (in.values.empty()) {
        // Explicit portable empty-list predicate (never silently drops filter).
        return EmitRaw(q, in.negated ? "(1 = 1)" : "(1 = 0)");
      }
      ABSL_RETURN_IF_ERROR(EmitRaw(q, "("));
      ABSL_RETURN_IF_ERROR(EmitExpr(q, in.lhs));
      ABSL_RETURN_IF_ERROR(EmitRaw(q, in.negated ? " NOT IN (" : " IN ("));
      ABSL_RETURN_IF_ERROR(QueryBuilderAccess::AppendListValues(q, in.values));
      return EmitRaw(q, "))");
    }
    if (std::holds_alternative<Expr::Aggregate>(expr->node)) {
      const auto& agg = std::get<Expr::Aggregate>(expr->node);
      switch (agg.op) {
        case Expr::AggOp::kCountAll:
          return EmitRaw(q, "COUNT(*)");
        case Expr::AggOp::kCount:
          ABSL_RETURN_IF_ERROR(
              EmitRaw(q, agg.distinct ? "COUNT(DISTINCT " : "COUNT("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, agg.operand));
          return EmitRaw(q, ")");
        case Expr::AggOp::kSum:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "SUM("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, agg.operand));
          return EmitRaw(q, ")");
        case Expr::AggOp::kMin:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "MIN("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, agg.operand));
          return EmitRaw(q, ")");
        case Expr::AggOp::kMax:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, "MAX("));
          ABSL_RETURN_IF_ERROR(EmitExpr(q, agg.operand));
          return EmitRaw(q, ")");
      }
    }
    if (std::holds_alternative<Expr::Coalesce>(expr->node)) {
      const auto& c = std::get<Expr::Coalesce>(expr->node);
      if (c.args.size() < 2) {
        return absl::InvalidArgumentError(
            "COALESCE requires at least two expressions");
      }
      ABSL_RETURN_IF_ERROR(EmitRaw(q, "COALESCE("));
      for (size_t i = 0; i < c.args.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(EmitRaw(q, ", "));
        }
        ABSL_RETURN_IF_ERROR(EmitExpr(q, c.args[i]));
      }
      return EmitRaw(q, ")");
    }
    if (std::holds_alternative<Expr::SubqueryIn>(expr->node)) {
      const auto& sq = std::get<Expr::SubqueryIn>(expr->node);
      if (sq.subquery == nullptr) {
        return absl::InvalidArgumentError("Subquery must not be null");
      }
      ABSL_RETURN_IF_ERROR(EmitRaw(q, "("));
      ABSL_RETURN_IF_ERROR(EmitExpr(q, sq.lhs));
      ABSL_RETURN_IF_ERROR(EmitRaw(q, sq.negated ? " NOT IN (" : " IN ("));
      ABSL_RETURN_IF_ERROR(EmitSelectBody(q, *sq.subquery));
      return EmitRaw(q, "))");
    }
    if (std::holds_alternative<Expr::ExistsSubquery>(expr->node)) {
      const auto& ex = std::get<Expr::ExistsSubquery>(expr->node);
      if (ex.subquery == nullptr) {
        return absl::InvalidArgumentError("EXISTS subquery must not be null");
      }
      ABSL_RETURN_IF_ERROR(
          EmitRaw(q, ex.negated ? "(NOT EXISTS (" : "(EXISTS ("));
      ABSL_RETURN_IF_ERROR(EmitSelectBody(q, *ex.subquery));
      return EmitRaw(q, "))");
    }
    if (std::holds_alternative<Expr::ExtensionExpr>(expr->node)) {
      const auto& ext = std::get<Expr::ExtensionExpr>(expr->node);
      const std::string_view op_name =
          ext.kind.empty() ? std::string_view("extension_expr")
                           : std::string_view(ext.kind);
      if (ext.required_dialect.has_value() &&
          *ext.required_dialect != caps_.dialect) {
        return absl::UnimplementedError(absl::StrCat(
            "SQL expression extension '", op_name, "' requires dialect ",
            DialectName(*ext.required_dialect), " (active dialect is ",
            DialectName(caps_.dialect), ")"));
      }
      for (const auto feature : ext.required_features) {
        ABSL_RETURN_IF_ERROR(Require(feature, op_name, q));
      }
      if (!ext.lower) {
        return absl::InvalidArgumentError(absl::StrCat(
            "SQL expression extension '", op_name, "' has no lowering function"));
      }
      ExprEmitContext ctx(
          caps_, q, &required_features_,
          [this, q](const std::shared_ptr<const Expr>& child) -> absl::Status {
            return EmitExpr(q, child);
          });
      return ext.lower(ctx);
    }
    return absl::InvalidArgumentError("Unknown relational expression node");
  }

  absl::Status EmitSelectBody(Query* absl_nonnull q, const SelectSpec& spec,
                              std::vector<std::string>* absl_nullable out_cols =
                                  nullptr) {
    if (spec.table.empty()) {
      return absl::InvalidArgumentError("SelectSpec requires a table name");
    }
    if (spec.projections.empty()) {
      return absl::InvalidArgumentError(
          "SelectSpec requires at least one projection");
    }
    ABSL_RETURN_IF_ERROR(
        EmitRaw(q, spec.distinct ? "SELECT DISTINCT " : "SELECT "));
    for (size_t i = 0; i < spec.projections.size(); ++i) {
      if (i > 0) {
        ABSL_RETURN_IF_ERROR(EmitRaw(q, ", "));
      }
      ABSL_RETURN_IF_ERROR(EmitExpr(q, spec.projections[i].expr));
      if (spec.projections[i].alias.has_value()) {
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " AS "));
        ABSL_RETURN_IF_ERROR(EmitId(q, *spec.projections[i].alias));
        if (out_cols != nullptr) {
          out_cols->push_back(*spec.projections[i].alias);
        }
      } else if (out_cols != nullptr) {
        if (spec.projections[i].expr != nullptr &&
            std::holds_alternative<Expr::ColumnRef>(
                spec.projections[i].expr->node)) {
          out_cols->push_back(
              std::get<Expr::ColumnRef>(spec.projections[i].expr->node).column);
        } else {
          out_cols->push_back(absl::StrCat("col_", i));
        }
      }
    }
    ABSL_RETURN_IF_ERROR(EmitRaw(q, " FROM "));
    ABSL_RETURN_IF_ERROR(EmitId(q, spec.table));
    if (spec.alias.has_value()) {
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " AS "));
      ABSL_RETURN_IF_ERROR(EmitId(q, *spec.alias));
    }
    for (const JoinClause& j : spec.joins) {
      switch (j.kind) {
        case JoinKind::kInner:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, " INNER JOIN "));
          break;
        case JoinKind::kLeft:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, " LEFT JOIN "));
          break;
        case JoinKind::kRight:
          ABSL_RETURN_IF_ERROR(EmitRaw(q, " RIGHT JOIN "));
          break;
      }
      ABSL_RETURN_IF_ERROR(EmitId(q, j.table));
      if (j.alias.has_value()) {
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " AS "));
        ABSL_RETURN_IF_ERROR(EmitId(q, *j.alias));
      }
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " ON "));
      ABSL_RETURN_IF_ERROR(EmitExpr(q, j.on));
    }
    if (spec.where != nullptr) {
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " WHERE "));
      ABSL_RETURN_IF_ERROR(EmitExpr(q, spec.where));
    }
    if (!spec.group_by.empty()) {
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " GROUP BY "));
      for (size_t i = 0; i < spec.group_by.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(EmitRaw(q, ", "));
        }
        ABSL_RETURN_IF_ERROR(EmitExpr(q, spec.group_by[i]));
      }
    }
    if (spec.having != nullptr) {
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " HAVING "));
      ABSL_RETURN_IF_ERROR(EmitExpr(q, spec.having));
    }
    if (!spec.order_by.empty()) {
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " ORDER BY "));
      for (size_t i = 0; i < spec.order_by.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(EmitRaw(q, ", "));
        }
        ABSL_RETURN_IF_ERROR(EmitExpr(q, spec.order_by[i].expr));
        ABSL_RETURN_IF_ERROR(
            EmitRaw(q, spec.order_by[i].desc ? " DESC" : " ASC"));
        if (spec.order_by[i].nulls != NullsOrder::kDefault) {
          ABSL_RETURN_IF_ERROR(
              Require(BackendFeature::kNullsOrdering, "order_by_nulls", q));
          ABSL_RETURN_IF_ERROR(EmitRaw(
              q, spec.order_by[i].nulls == NullsOrder::kFirst
                     ? " NULLS FIRST"
                     : " NULLS LAST"));
        }
      }
    }
    if (spec.limit.has_value()) {
      if (*spec.limit < 0) {
        return absl::InvalidArgumentError("SELECT LIMIT must be non-negative");
      }
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " LIMIT "));
      QueryBuilderAccess::AppendParamValue(q, SqlValue::Int64(*spec.limit));
    }
    if (spec.offset.has_value()) {
      if (*spec.offset < 0) {
        return absl::InvalidArgumentError("SELECT OFFSET must be non-negative");
      }
      if (!spec.limit.has_value() && caps_.dialect == Dialect::kSqlite) {
        // SQLite requires LIMIT before OFFSET.
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " LIMIT -1"));
      }
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " OFFSET "));
      QueryBuilderAccess::AppendParamValue(q, SqlValue::Int64(*spec.offset));
    }
    switch (spec.row_lock) {
      case RowLockMode::kNone:
        break;
      case RowLockMode::kForUpdate:
        ABSL_RETURN_IF_ERROR(
            Require(BackendFeature::kRowLockForUpdate, "for_update", q));
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " FOR UPDATE"));
        break;
      case RowLockMode::kForUpdateSkipLocked:
        ABSL_RETURN_IF_ERROR(Require(BackendFeature::kRowLockSkipLocked,
                                     "for_update_skip_locked", q));
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " FOR UPDATE SKIP LOCKED"));
        break;
      case RowLockMode::kForShare:
        ABSL_RETURN_IF_ERROR(
            Require(BackendFeature::kRowLockForUpdate, "for_share", q));
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " FOR SHARE"));
        break;
    }
    return absl::OkStatus();
  }

  std::string_view ColumnTypeSql(const ColumnSchema& col) const noexcept {
    if (col.auto_increment && col.primary_key &&
        col.type == LogicalType::kInt64) {
      return caps_.dialect == Dialect::kPostgres ? "BIGSERIAL" : "INTEGER";
    }
    switch (col.type) {
      case LogicalType::kNull:
      case LogicalType::kText:
        return "TEXT";
      case LogicalType::kBool:
        return caps_.dialect == Dialect::kPostgres ? "BOOLEAN" : "INTEGER";
      case LogicalType::kInt64:
        return caps_.dialect == Dialect::kPostgres ? "BIGINT" : "INTEGER";
      case LogicalType::kDouble:
        return caps_.dialect == Dialect::kPostgres ? "DOUBLE PRECISION"
                                                   : "REAL";
      case LogicalType::kBlob:
        return caps_.dialect == Dialect::kPostgres ? "BYTEA" : "BLOB";
      case LogicalType::kUuid:
        return caps_.dialect == Dialect::kPostgres ? "UUID" : "TEXT";
      case LogicalType::kTimestampMicros:
        return caps_.dialect == Dialect::kPostgres ? "BIGINT" : "INTEGER";
      case LogicalType::kJson:
        return caps_.dialect == Dialect::kPostgres ? "JSONB" : "TEXT";
    }
    return "TEXT";
  }

  absl::Status EmitColumnDef(Query* absl_nonnull q, const ColumnSchema& col,
                             bool allow_inline_pk) {
    ABSL_RETURN_IF_ERROR(EmitId(q, col.name));
    ABSL_RETURN_IF_ERROR(EmitRaw(q, " "));
    ABSL_RETURN_IF_ERROR(EmitRaw(q, ColumnTypeSql(col)));
    if (col.primary_key && allow_inline_pk) {
      if (col.auto_increment && caps_.dialect == Dialect::kSqlite &&
          col.type == LogicalType::kInt64) {
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " PRIMARY KEY AUTOINCREMENT"));
      } else {
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " PRIMARY KEY"));
      }
    }
    if (!col.nullable && !col.primary_key) {
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " NOT NULL"));
    }
    if (col.unique && !col.primary_key) {
      ABSL_RETURN_IF_ERROR(EmitRaw(q, " UNIQUE"));
    }
    if (col.default_now) {
      if (caps_.dialect == Dialect::kPostgres) {
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " DEFAULT CURRENT_TIMESTAMP"));
      } else {
        ABSL_RETURN_IF_ERROR(
            EmitRaw(q, " DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))"));
      }
    } else if (col.default_value.has_value()) {
      // DDL DEFAULT expressions disallow bound parameters in both engines;
      // render only closed, strictly validated constant literals.
      const SqlValue& dv = *col.default_value;
      if (dv.is_null()) {
        ABSL_RETURN_IF_ERROR(EmitRaw(q, " DEFAULT NULL"));
      } else if (std::holds_alternative<bool>(dv.data)) {
        const bool b = std::get<bool>(dv.data);
        if (caps_.dialect == Dialect::kPostgres) {
          ABSL_RETURN_IF_ERROR(EmitRaw(q, b ? " DEFAULT TRUE" : " DEFAULT FALSE"));
        } else {
          ABSL_RETURN_IF_ERROR(EmitRaw(q, b ? " DEFAULT 1" : " DEFAULT 0"));
        }
      } else if (std::holds_alternative<int64_t>(dv.data)) {
        ABSL_RETURN_IF_ERROR(EmitOwnedRaw(
            q, absl::StrCat(" DEFAULT ", std::get<int64_t>(dv.data))));
      } else if (std::holds_alternative<double>(dv.data)) {
        ABSL_RETURN_IF_ERROR(EmitOwnedRaw(
            q, absl::StrCat(" DEFAULT ", std::get<double>(dv.data))));
      } else if (std::holds_alternative<std::string>(dv.data)) {
        const auto& s = std::get<std::string>(dv.data);
        std::string escaped = " DEFAULT '";
        for (char c : s) {
          if (c == '\0') {
            return absl::InvalidArgumentError(
                "Schema default text must not contain NUL bytes");
          }
          if (c == '\'') {
            escaped.push_back('\'');
          }
          escaped.push_back(c);
        }
        escaped.push_back('\'');
        ABSL_RETURN_IF_ERROR(EmitOwnedRaw(q, std::move(escaped)));
      } else if (std::holds_alternative<JsonData>(dv.data)) {
        const auto& s = std::get<JsonData>(dv.data).text;
        std::string escaped = " DEFAULT '";
        for (char c : s) {
          if (c == '\0') {
            return absl::InvalidArgumentError(
                "Schema default JSON must not contain NUL bytes");
          }
          if (c == '\'') {
            escaped.push_back('\'');
          }
          escaped.push_back(c);
        }
        escaped.push_back('\'');
        if (caps_.dialect == Dialect::kPostgres) {
          escaped.append("::jsonb");
        }
        ABSL_RETURN_IF_ERROR(EmitOwnedRaw(q, std::move(escaped)));
      } else {
        return absl::InvalidArgumentError(
            "Unsupported default value type in portable schema DDL");
      }
    }
    return absl::OkStatus();
  }

  static std::string_view FkActionSql(ForeignKeyAction action) noexcept {
    switch (action) {
      case ForeignKeyAction::kNoAction:
        return "NO ACTION";
      case ForeignKeyAction::kRestrict:
        return "RESTRICT";
      case ForeignKeyAction::kCascade:
        return "CASCADE";
      case ForeignKeyAction::kSetNull:
        return "SET NULL";
    }
    return "RESTRICT";
  }

  const std::vector<BackendFeature>& required_features() const noexcept {
    return required_features_;
  }

 private:
  const BackendCapabilities& caps_;
  std::vector<BackendFeature> required_features_{};
  absl::Status AppendRawInternal(Query* absl_nonnull q,
                                 std::string_view raw) {
    return EmitOwnedRaw(q, std::string(raw));
  }
};

}  // namespace

ExprEmitContext::ExprEmitContext(
    const BackendCapabilities& caps, Query* absl_nonnull out,
    std::vector<BackendFeature>* absl_nonnull required_features,
    std::function<absl::Status(const std::shared_ptr<const Expr>&)> emit_expr)
    : caps_(caps),
      out_(out),
      required_features_(required_features),
      emit_expr_(std::move(emit_expr)) {}

absl::Status ExprEmitContext::Require(BackendFeature feature,
                                      std::string_view op_name) {
  if (!caps_.Supports(feature)) {
    return UnsupportedFeatureError(feature, caps_.dialect, op_name);
  }
  if (std::find(required_features_->begin(), required_features_->end(),
                feature) == required_features_->end()) {
    required_features_->push_back(feature);
  }
  out_->RequireFeature(feature);
  return absl::OkStatus();
}

absl::Status ExprEmitContext::EmitSql(TrustedSql sql) {
  return out_->Append(sql);
}

absl::Status ExprEmitContext::EmitIdentifier(std::string_view name) {
  auto id = Identifier::Create(name);
  if (!id.ok()) {
    return id.status();
  }
  return out_->Append(*id);
}

absl::Status ExprEmitContext::EmitValue(SqlValue value) {
  QueryBuilderAccess::AppendParamValue(out_, std::move(value));
  return absl::OkStatus();
}

absl::Status ExprEmitContext::EmitExpr(const std::shared_ptr<const Expr>& expr) {
  return emit_expr_(expr);
}

absl::Status ExprEmitContext::EmitQuery(const Query& fragment) {
  return out_->Append(fragment);
}

absl::StatusOr<CompiledPlan> CompileSelect(const SelectSpec& spec,
                                           const BackendCapabilities& caps) {
  Compiler compiler(caps);
  Query q = QueryBuilderAccess::MakeWithProvenance(
      Provenance::kRelationalCompiler);
  CompiledPlan plan;
  plan.dialect = caps.dialect;
  ABSL_RETURN_IF_ERROR(compiler.EmitSelectBody(&q, spec, &plan.result_columns));
  plan.required_features = compiler.required_features();
  plan.statements.push_back(std::move(q));
  return plan;
}

absl::StatusOr<CompiledPlan> CompileInsert(const InsertSpec& spec,
                                           const BackendCapabilities& caps) {
  if (spec.table.empty() || spec.columns.empty() || spec.rows.empty()) {
    return absl::InvalidArgumentError(
        "InsertSpec requires table, columns, and at least one row");
  }
  for (const auto& row : spec.rows) {
    if (row.size() != spec.columns.size()) {
      return absl::InvalidArgumentError(
          "InsertSpec row value count does not match column count");
    }
  }
  Compiler compiler(caps);
  Query q = QueryBuilderAccess::MakeWithProvenance(
      Provenance::kRelationalCompiler);
  ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "INSERT INTO "));
  ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.table));
  ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ("));
  for (size_t i = 0; i < spec.columns.size(); ++i) {
    if (i > 0) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.columns[i]));
  }
  ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ") VALUES "));
  for (size_t r = 0; r < spec.rows.size(); ++r) {
    if (r > 0) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "("));
    for (size_t c = 0; c < spec.rows[r].size(); ++c) {
      if (c > 0) {
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
      }
      QueryBuilderAccess::AppendParamValue(&q, spec.rows[r][c]);
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ")"));
  }
  if (spec.on_conflict != ConflictAction::kError) {
    ABSL_RETURN_IF_ERROR(
        compiler.Require(BackendFeature::kOnConflictUpsert, "on_conflict", &q));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ON CONFLICT"));
    if (!spec.conflict_columns.empty()) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ("));
      for (size_t i = 0; i < spec.conflict_columns.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
        }
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.conflict_columns[i]));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ")"));
    } else if (spec.on_conflict == ConflictAction::kDoUpdate) {
      return absl::InvalidArgumentError(
          "ON CONFLICT DO UPDATE requires explicit conflict_columns");
    }
    if (spec.on_conflict == ConflictAction::kDoNothing) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " DO NOTHING"));
    } else {
      std::vector<std::string> updates = spec.update_columns;
      if (updates.empty()) {
        for (const std::string& col : spec.columns) {
          bool is_key = false;
          for (const std::string& k : spec.conflict_columns) {
            if (k == col) {
              is_key = true;
              break;
            }
          }
          if (!is_key) {
            updates.push_back(col);
          }
        }
      }
      if (updates.empty()) {
        return absl::InvalidArgumentError(
            "ON CONFLICT DO UPDATE has no columns to update");
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " DO UPDATE SET "));
      for (size_t i = 0; i < updates.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
        }
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, updates[i]));
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " = EXCLUDED."));
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, updates[i]));
      }
    }
  }
  CompiledPlan plan;
  plan.dialect = caps.dialect;
  if (!spec.returning.empty()) {
    ABSL_RETURN_IF_ERROR(
        compiler.Require(BackendFeature::kReturning, "insert_returning", &q));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " RETURNING "));
    for (size_t i = 0; i < spec.returning.size(); ++i) {
      if (i > 0) {
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.returning[i]));
      plan.result_columns.push_back(spec.returning[i]);
    }
  }
  plan.required_features = compiler.required_features();
  plan.statements.push_back(std::move(q));
  return plan;
}

absl::StatusOr<CompiledPlan> CompileUpdate(const UpdateSpec& spec,
                                           const BackendCapabilities& caps) {
  if (spec.table.empty() || spec.assignments.empty()) {
    return absl::InvalidArgumentError(
        "UpdateSpec requires table and at least one assignment");
  }
  Compiler compiler(caps);
  Query q = QueryBuilderAccess::MakeWithProvenance(
      Provenance::kRelationalCompiler);
  ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "UPDATE "));
  ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.table));
  ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " SET "));
  for (size_t i = 0; i < spec.assignments.size(); ++i) {
    if (i > 0) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.assignments[i].column));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " = "));
    ABSL_RETURN_IF_ERROR(compiler.EmitExpr(&q, spec.assignments[i].value));
  }
  if (spec.where != nullptr) {
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " WHERE "));
    ABSL_RETURN_IF_ERROR(compiler.EmitExpr(&q, spec.where));
  }
  CompiledPlan plan;
  plan.dialect = caps.dialect;
  if (!spec.returning.empty()) {
    ABSL_RETURN_IF_ERROR(
        compiler.Require(BackendFeature::kReturning, "update_returning", &q));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " RETURNING "));
    for (size_t i = 0; i < spec.returning.size(); ++i) {
      if (i > 0) {
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.returning[i]));
      plan.result_columns.push_back(spec.returning[i]);
    }
  }
  plan.required_features = compiler.required_features();
  plan.statements.push_back(std::move(q));
  return plan;
}

absl::StatusOr<CompiledPlan> CompileDelete(const DeleteSpec& spec,
                                           const BackendCapabilities& caps) {
  if (spec.table.empty()) {
    return absl::InvalidArgumentError("DeleteSpec requires a table name");
  }
  Compiler compiler(caps);
  Query q = QueryBuilderAccess::MakeWithProvenance(
      Provenance::kRelationalCompiler);
  ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "DELETE FROM "));
  ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.table));
  if (spec.where != nullptr) {
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " WHERE "));
    ABSL_RETURN_IF_ERROR(compiler.EmitExpr(&q, spec.where));
  }
  CompiledPlan plan;
  plan.dialect = caps.dialect;
  if (!spec.returning.empty()) {
    ABSL_RETURN_IF_ERROR(
        compiler.Require(BackendFeature::kReturning, "delete_returning", &q));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " RETURNING "));
    for (size_t i = 0; i < spec.returning.size(); ++i) {
      if (i > 0) {
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, spec.returning[i]));
      plan.result_columns.push_back(spec.returning[i]);
    }
  }
  plan.required_features = compiler.required_features();
  plan.statements.push_back(std::move(q));
  return plan;
}

absl::StatusOr<CompiledPlan> CompileMigration(const MigrationOp& op,
                                              const BackendCapabilities& caps) {
  Compiler compiler(caps);
  Query q = QueryBuilderAccess::MakeWithProvenance(
      Provenance::kRelationalCompiler);
  CompiledPlan plan;
  plan.dialect = caps.dialect;

  if (std::holds_alternative<TableSchema>(op)) {
    const auto& tbl = std::get<TableSchema>(op);
    if (tbl.name.empty() || tbl.columns.empty()) {
      return absl::InvalidArgumentError(
          "TableSchema requires a name and at least one column");
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(
        &q, tbl.if_not_exists ? "CREATE TABLE IF NOT EXISTS " : "CREATE TABLE "));
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, tbl.name));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ("));
    const bool has_composite_pk = !tbl.composite_primary_key.empty();
    for (size_t i = 0; i < tbl.columns.size(); ++i) {
      if (i > 0) {
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
      }
      ABSL_RETURN_IF_ERROR(
          compiler.EmitColumnDef(&q, tbl.columns[i], !has_composite_pk));
    }
    if (has_composite_pk) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", PRIMARY KEY ("));
      for (size_t i = 0; i < tbl.composite_primary_key.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
        }
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, tbl.composite_primary_key[i]));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ")"));
    }
    for (const UniqueConstraintSpec& uq : tbl.unique_constraints) {
      if (uq.columns.empty()) {
        return absl::InvalidArgumentError(
            "UniqueConstraintSpec requires at least one column");
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
      if (uq.name.has_value()) {
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "CONSTRAINT "));
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, *uq.name));
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " "));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "UNIQUE ("));
      for (size_t i = 0; i < uq.columns.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
        }
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, uq.columns[i]));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ")"));
    }
    for (const ForeignKeySpec& fk : tbl.foreign_keys) {
      ABSL_RETURN_IF_ERROR(
          compiler.Require(BackendFeature::kForeignKeys, "foreign_key", &q));
      if (fk.columns.empty() || fk.ref_table.empty() ||
          fk.ref_columns.size() != fk.columns.size()) {
        return absl::InvalidArgumentError("Invalid ForeignKeySpec");
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", FOREIGN KEY ("));
      for (size_t i = 0; i < fk.columns.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
        }
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, fk.columns[i]));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ") REFERENCES "));
      ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, fk.ref_table));
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ("));
      for (size_t i = 0; i < fk.ref_columns.size(); ++i) {
        if (i > 0) {
          ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
        }
        ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, fk.ref_columns[i]));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ") ON DELETE "));
      ABSL_RETURN_IF_ERROR(
          compiler.EmitRaw(&q, Compiler::FkActionSql(fk.on_delete)));
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ON UPDATE "));
      ABSL_RETURN_IF_ERROR(
          compiler.EmitRaw(&q, Compiler::FkActionSql(fk.on_update)));
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ")"));
  } else if (std::holds_alternative<AddColumnOp>(op)) {
    const auto& add = std::get<AddColumnOp>(op);
    if (add.table.empty() || add.column.name.empty()) {
      return absl::InvalidArgumentError("AddColumnOp requires table and column");
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "ALTER TABLE "));
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, add.table));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ADD COLUMN "));
    ABSL_RETURN_IF_ERROR(compiler.EmitColumnDef(&q, add.column, false));
  } else if (std::holds_alternative<IndexSchema>(op)) {
    const auto& idx = std::get<IndexSchema>(op);
    if (idx.name.empty() || idx.table.empty() || idx.columns.empty()) {
      return absl::InvalidArgumentError(
          "IndexSchema requires name, table, and columns");
    }
    ABSL_RETURN_IF_ERROR(
        compiler.EmitRaw(&q, idx.unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX "));
    if (idx.if_not_exists) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, "IF NOT EXISTS "));
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, idx.name));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ON "));
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, idx.table));
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " ("));
    for (size_t i = 0; i < idx.columns.size(); ++i) {
      if (i > 0) {
        ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ", "));
      }
      ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, idx.columns[i]));
    }
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, ")"));
  } else if (std::holds_alternative<DropIndexOp>(op)) {
    const auto& drop = std::get<DropIndexOp>(op);
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(
        &q, drop.if_exists ? "DROP INDEX IF EXISTS " : "DROP INDEX "));
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, drop.name));
  } else if (std::holds_alternative<DropTableOp>(op)) {
    const auto& drop = std::get<DropTableOp>(op);
    ABSL_RETURN_IF_ERROR(compiler.EmitRaw(
        &q, drop.if_exists ? "DROP TABLE IF EXISTS " : "DROP TABLE "));
    ABSL_RETURN_IF_ERROR(compiler.EmitId(&q, drop.name));
    if (drop.cascade && caps.dialect == Dialect::kPostgres) {
      ABSL_RETURN_IF_ERROR(compiler.EmitRaw(&q, " CASCADE"));
    }
  }
  plan.required_features = compiler.required_features();
  plan.statements.push_back(std::move(q));
  return plan;
}

}  // namespace a11::sql
