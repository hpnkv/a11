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

#ifndef A11_SQL_RELATIONAL_H_
#define A11_SQL_RELATIONAL_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/sql/identifier.h"
#include "a11/sql/query.h"
#include "a11/sql/value.h"

namespace a11::sql {

// ---- Portable backend-neutral relational expressions ----

struct SelectSpec;
struct Expr;

// Trusted emission context handed to open `Expr::ExtensionExpr` lowerers during
// relational compilation. Only accepts TrustedSql, validated Identifiers, bound
// SqlValues, child Exprs, or already-trusted Query fragments — preserving the
// SQL trust invariant across arbitrary driver/user-defined expression nodes.
class ExprEmitContext {
 public:
  ExprEmitContext(const BackendCapabilities& caps, Query* absl_nonnull out,
                  std::vector<BackendFeature>* absl_nonnull required_features,
                  std::function<absl::Status(const std::shared_ptr<const Expr>&)>
                      emit_expr);

  [[nodiscard]] const BackendCapabilities& capabilities() const noexcept {
    return caps_;
  }
  [[nodiscard]] Dialect dialect() const noexcept { return caps_.dialect; }

  absl::Status Require(BackendFeature feature, std::string_view op_name);
  absl::Status EmitSql(TrustedSql sql);
  absl::Status EmitIdentifier(std::string_view name);
  absl::Status EmitValue(SqlValue value);
  absl::Status EmitExpr(const std::shared_ptr<const Expr>& expr);
  absl::Status EmitQuery(const Query& fragment);

 private:
  const BackendCapabilities& caps_;
  Query* absl_nonnull out_;
  std::vector<BackendFeature>* absl_nonnull required_features_;
  std::function<absl::Status(const std::shared_ptr<const Expr>&)> emit_expr_;
};

struct Expr {
  enum class BinaryOp : uint8_t {
    kEq,
    kNe,
    kLt,
    kLe,
    kGt,
    kGe,
    kIsDistinctFrom,
    kIsNotDistinctFrom,
    kLike,
    kILike,
    kAnd,
    kOr,
    kAdd,
    kSub,
    kConcat,
  };

  enum class UnaryOp : uint8_t {
    kNot,
    kIsNull,
    kIsNotNull,
    kLower,
  };

  enum class AggOp : uint8_t {
    kCountAll,
    kCount,
    kSum,
    kMin,
    kMax,
  };

  struct ColumnRef {
    std::optional<std::string> table_alias{};
    std::string column{};
  };

  struct BoundLiteral {
    SqlValue value{};
  };

  struct Binary {
    BinaryOp op = BinaryOp::kEq;
    std::shared_ptr<const Expr> lhs;
    std::shared_ptr<const Expr> rhs;
  };

  struct Unary {
    UnaryOp op = UnaryOp::kIsNull;
    std::shared_ptr<const Expr> operand;
  };

  struct InList {
    std::shared_ptr<const Expr> lhs;
    std::vector<SqlValue> values{};
    bool negated = false;
  };

  struct Aggregate {
    AggOp op = AggOp::kCountAll;
    std::shared_ptr<const Expr> operand{};  // null for COUNT(*)
    bool distinct = false;
  };

  struct Coalesce {
    std::vector<std::shared_ptr<const Expr>> args{};
  };

  struct CurrentTimestamp {};

  struct SubqueryIn {
    std::shared_ptr<const Expr> lhs;
    std::shared_ptr<const SelectSpec> subquery;
    bool negated = false;
  };

  struct ExistsSubquery {
    std::shared_ptr<const SelectSpec> subquery;
    bool negated = false;
  };

  // Open, backend-neutral extension point for dialect-specific or user-defined
  // expressions (e.g. Postgres FTS / JSONB, SQLite FTS5, custom functions).
  // Keeps `Expr::Node` free of closed per-engine variants while still checking
  // declared capabilities/dialect upfront and preserving TrustedSql provenance.
  struct ExtensionExpr {
    std::string kind{};
    std::vector<BackendFeature> required_features{};
    std::optional<Dialect> required_dialect{};
    std::function<absl::Status(ExprEmitContext&)> lower{};
  };

  using Node =
      std::variant<ColumnRef, BoundLiteral, Binary, Unary, InList, Aggregate,
                   Coalesce, CurrentTimestamp, SubqueryIn, ExistsSubquery,
                   ExtensionExpr>;

  Node node;

  static std::shared_ptr<const Expr> Col(std::string column) {
    return std::make_shared<Expr>(Expr{ColumnRef{std::nullopt, std::move(column)}});
  }
  static std::shared_ptr<const Expr> QualifiedCol(std::string alias,
                                                  std::string column) {
    return std::make_shared<Expr>(
        Expr{ColumnRef{std::move(alias), std::move(column)}});
  }
  static std::shared_ptr<const Expr> Val(SqlValue v) {
    return std::make_shared<Expr>(Expr{BoundLiteral{std::move(v)}});
  }
  static std::shared_ptr<const Expr> Bin(BinaryOp op,
                                         std::shared_ptr<const Expr> lhs,
                                         std::shared_ptr<const Expr> rhs) {
    return std::make_shared<Expr>(
        Expr{Binary{op, std::move(lhs), std::move(rhs)}});
  }
  static std::shared_ptr<const Expr> Un(UnaryOp op,
                                        std::shared_ptr<const Expr> operand) {
    return std::make_shared<Expr>(Expr{Unary{op, std::move(operand)}});
  }
  static std::shared_ptr<const Expr> Eq(std::shared_ptr<const Expr> l,
                                        std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kEq, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Ne(std::shared_ptr<const Expr> l,
                                        std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kNe, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Lt(std::shared_ptr<const Expr> l,
                                        std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kLt, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Le(std::shared_ptr<const Expr> l,
                                        std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kLe, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Gt(std::shared_ptr<const Expr> l,
                                        std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kGt, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Ge(std::shared_ptr<const Expr> l,
                                        std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kGe, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> IsDistinctFrom(
      std::shared_ptr<const Expr> l, std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kIsDistinctFrom, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> IsNotDistinctFrom(
      std::shared_ptr<const Expr> l, std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kIsNotDistinctFrom, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Like(std::shared_ptr<const Expr> l,
                                          std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kLike, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> ILike(std::shared_ptr<const Expr> l,
                                           std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kILike, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> And(std::shared_ptr<const Expr> l,
                                         std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kAnd, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Or(std::shared_ptr<const Expr> l,
                                        std::shared_ptr<const Expr> r) {
    return Bin(BinaryOp::kOr, std::move(l), std::move(r));
  }
  static std::shared_ptr<const Expr> Not(std::shared_ptr<const Expr> e) {
    return Un(UnaryOp::kNot, std::move(e));
  }
  static std::shared_ptr<const Expr> IsNull(std::shared_ptr<const Expr> e) {
    return Un(UnaryOp::kIsNull, std::move(e));
  }
  static std::shared_ptr<const Expr> IsNotNull(std::shared_ptr<const Expr> e) {
    return Un(UnaryOp::kIsNotNull, std::move(e));
  }
  static std::shared_ptr<const Expr> In(std::shared_ptr<const Expr> lhs,
                                        std::vector<SqlValue> values,
                                        bool negated = false) {
    return std::make_shared<Expr>(
        Expr{InList{std::move(lhs), std::move(values), negated}});
  }
  static std::shared_ptr<const Expr> CountAll() {
    return std::make_shared<Expr>(Expr{Aggregate{AggOp::kCountAll, {}, false}});
  }
  static std::shared_ptr<const Expr> Count(std::shared_ptr<const Expr> e,
                                           bool distinct = false) {
    return std::make_shared<Expr>(
        Expr{Aggregate{AggOp::kCount, std::move(e), distinct}});
  }
  static std::shared_ptr<const Expr> Sum(std::shared_ptr<const Expr> e) {
    return std::make_shared<Expr>(
        Expr{Aggregate{AggOp::kSum, std::move(e), false}});
  }
  static std::shared_ptr<const Expr> Now() {
    return std::make_shared<Expr>(Expr{CurrentTimestamp{}});
  }
  static std::shared_ptr<const Expr> Extension(
      std::string kind, std::vector<BackendFeature> required_features,
      std::function<absl::Status(ExprEmitContext&)> lower,
      std::optional<Dialect> required_dialect = std::nullopt) {
    return std::make_shared<Expr>(Expr{ExtensionExpr{
        std::move(kind), std::move(required_features), required_dialect,
        std::move(lower)}});
  }
  static std::shared_ptr<const Expr> TrustedFragment(
      std::string kind, Query fragment,
      std::vector<BackendFeature> required_features = {},
      std::optional<Dialect> required_dialect = std::nullopt) {
    return Extension(
        std::move(kind), std::move(required_features),
        [q = std::move(fragment)](ExprEmitContext& ctx) -> absl::Status {
          return ctx.EmitQuery(q);
        },
        required_dialect);
  }
};

// ---- Relational query & mutation specs ----

struct Projection {
  std::shared_ptr<const Expr> expr;
  std::optional<std::string> alias{};
};

enum class JoinKind : uint8_t {
  kInner = 0,
  kLeft = 1,
  kRight = 2,
};

struct JoinClause {
  JoinKind kind = JoinKind::kInner;
  std::string table{};
  std::optional<std::string> alias{};
  std::shared_ptr<const Expr> on{};
};

enum class NullsOrder : uint8_t {
  kDefault = 0,
  kFirst = 1,
  kLast = 2,
};

struct OrderByItem {
  std::shared_ptr<const Expr> expr;
  bool desc = false;
  NullsOrder nulls = NullsOrder::kDefault;
};

enum class RowLockMode : uint8_t {
  kNone = 0,
  kForUpdate = 1,
  kForUpdateSkipLocked = 2,
  kForShare = 3,
};

struct SelectSpec {
  std::string table{};
  std::optional<std::string> alias{};
  bool distinct = false;
  std::vector<Projection> projections{};
  std::vector<JoinClause> joins{};
  std::shared_ptr<const Expr> where{};
  std::vector<std::shared_ptr<const Expr>> group_by{};
  std::shared_ptr<const Expr> having{};
  std::vector<OrderByItem> order_by{};
  std::optional<int64_t> limit{};
  std::optional<int64_t> offset{};
  RowLockMode row_lock = RowLockMode::kNone;
};

enum class ConflictAction : uint8_t {
  kError = 0,
  kDoNothing = 1,
  kDoUpdate = 2,
};

struct InsertSpec {
  std::string table{};
  std::vector<std::string> columns{};
  // One or more rows; each row must match columns.size().
  std::vector<std::vector<SqlValue>> rows{};
  ConflictAction on_conflict = ConflictAction::kError;
  std::vector<std::string> conflict_columns{};
  // Columns to update on conflict (when on_conflict == kDoUpdate). If empty,
  // updates all non-conflict columns to EXCLUDED.<col>.
  std::vector<std::string> update_columns{};
  std::vector<std::string> returning{};
};

struct Assignment {
  std::string column{};
  std::shared_ptr<const Expr> value;
};

struct UpdateSpec {
  std::string table{};
  std::vector<Assignment> assignments{};
  std::shared_ptr<const Expr> where{};
  std::vector<std::string> returning{};
};

struct DeleteSpec {
  std::string table{};
  std::shared_ptr<const Expr> where{};
  std::vector<std::string> returning{};
};

// ---- Portable Schema & Migration Specs ----

enum class ForeignKeyAction : uint8_t {
  kNoAction = 0,
  kRestrict = 1,
  kCascade = 2,
  kSetNull = 3,
};

struct ForeignKeySpec {
  std::vector<std::string> columns{};
  std::string ref_table{};
  std::vector<std::string> ref_columns{};
  ForeignKeyAction on_delete = ForeignKeyAction::kRestrict;
  ForeignKeyAction on_update = ForeignKeyAction::kNoAction;
};

struct ColumnSchema {
  std::string name{};
  LogicalType type = LogicalType::kText;
  bool nullable = false;
  bool primary_key = false;
  bool auto_increment = false;
  bool unique = false;
  std::optional<SqlValue> default_value{};
  bool default_now = false;
};

struct UniqueConstraintSpec {
  std::optional<std::string> name{};
  std::vector<std::string> columns{};
};

struct IndexSchema {
  std::string name{};
  std::string table{};
  std::vector<std::string> columns{};
  bool unique = false;
  bool if_not_exists = true;
};

struct TableSchema {
  std::string name{};
  bool if_not_exists = true;
  std::vector<ColumnSchema> columns{};
  // Optional composite primary key (when no single column has primary_key=true).
  std::vector<std::string> composite_primary_key{};
  std::vector<UniqueConstraintSpec> unique_constraints{};
  std::vector<ForeignKeySpec> foreign_keys{};
};

struct AddColumnOp {
  std::string table{};
  ColumnSchema column{};
};

struct DropIndexOp {
  std::string name{};
  bool if_exists = true;
};

struct DropTableOp {
  std::string name{};
  bool if_exists = true;
  bool cascade = false;
};

using MigrationOp =
    std::variant<TableSchema, AddColumnOp, IndexSchema, DropIndexOp, DropTableOp>;

// Compiled dialect plan ready for execution. Always carries
// Provenance::kRelationalCompiler and records every required BackendFeature.
struct CompiledPlan {
  Dialect dialect = Dialect::kSqlite;
  std::vector<Query> statements{};
  std::vector<std::string> result_columns{};
  std::vector<BackendFeature> required_features{};
};

// Compiles portable relational specs into dialect-specific trusted Queries,
// checking BackendCapabilities upfront and rejecting unsupported semantics
// before any side effects occur.
absl::StatusOr<CompiledPlan> CompileSelect(
    const SelectSpec& spec, const BackendCapabilities& caps);
absl::StatusOr<CompiledPlan> CompileInsert(
    const InsertSpec& spec, const BackendCapabilities& caps);
absl::StatusOr<CompiledPlan> CompileUpdate(
    const UpdateSpec& spec, const BackendCapabilities& caps);
absl::StatusOr<CompiledPlan> CompileDelete(
    const DeleteSpec& spec, const BackendCapabilities& caps);
absl::StatusOr<CompiledPlan> CompileMigration(
    const MigrationOp& op, const BackendCapabilities& caps);

}  // namespace a11::sql

#endif  // A11_SQL_RELATIONAL_H_
