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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/sql/adapters/time.h"
#include "a11/sql/adapters/uuid.h"
#include "a11/sql/sql.h"
#ifdef A11_TEST_SQLITE
#include "a11/sql/sqlite.h"
#endif

// ---- External / consumer-defined domain types (no edits to A11!) ----
namespace external_app {

struct TenantId {
  int64_t raw = 0;

  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx,
                                 const TenantId& id) {
    return ctx.Bind(id.raw);
  }

  friend absl::StatusOr<TenantId> A11SqlRead(a11::sql::TypeTag<TenantId>,
                                             a11::sql::ReadContext& ctx) {
    auto v = ctx.Read<int64_t>();
    if (!v.ok()) return v.status();
    if (*v <= 0) {
      return absl::InvalidArgumentError("TenantId must be positive");
    }
    return TenantId{*v};
  }

  bool operator==(const TenantId&) const = default;
};

// Strong ID wrapping another custom ADL-bound type (tests recursive delegation).
struct ScopedTenantId {
  TenantId inner;
  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx,
                                 const ScopedTenantId& id) {
    return ctx.Bind(id.inner);
  }
};

// Non-default-constructible validated email domain object.
class Email {
 public:
  static absl::StatusOr<Email> Parse(std::string_view text) {
    if (text.empty() || text.find('@') == std::string_view::npos) {
      return absl::InvalidArgumentError("Email must contain '@'");
    }
    return Email(std::string(text));
  }

  [[nodiscard]] const std::string& str() const { return value_; }
  bool operator==(const Email&) const = default;

  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx, const Email& e) {
    return ctx.Bind(e.value_);
  }

  friend absl::StatusOr<Email> A11SqlRead(a11::sql::TypeTag<Email>,
                                          a11::sql::ReadContext& ctx) {
    auto s = ctx.Read<a11::sql::BorrowedText>();
    if (!s.ok()) return s.status();
    return Email::Parse(s->value);
  }

 private:
  explicit Email(std::string v) : value_(std::move(v)) {}
  std::string value_;
};

// Third-party vendor type adapted solely via a11::sql::Binder/Reader trait.
struct VendorToken {
  std::string raw_bytes;
  bool operator==(const VendorToken&) const = default;
};

// Pathological custom binders for failure-isolation tests.
struct ZeroWriteBinder {
  friend absl::Status A11SqlBind(a11::sql::BindContext&,
                                 const ZeroWriteBinder&) {
    return absl::OkStatus();
  }
};

struct DoubleWriteBinder {
  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx,
                                 const DoubleWriteBinder&) {
    auto s1 = ctx.Bind(int64_t{1});
    if (!s1.ok()) return s1;
    return ctx.Bind(int64_t{2});
  }
};

struct IgnoredErrorBinder {
  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx,
                                 const IgnoredErrorBinder&) {
    // Triggers NaN error and deliberately ignores it, returning OK!
    (void)ctx.Bind(std::numeric_limits<double>::quiet_NaN());
    return absl::OkStatus();
  }
};

struct FailAfterWriteBinder {
  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx,
                                 const FailAfterWriteBinder&) {
    auto s1 = ctx.Bind(int64_t{7});
    if (!s1.ok()) return s1;
    return absl::PermissionDeniedError("late binder failure");
  }
};

struct InfiniteRecurseBinder {
  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx,
                                 const InfiniteRecurseBinder& self) {
    return ctx.Bind(self);
  }
};

struct InjectableFailBinder {
  bool fail = false;
  std::string val;
  friend absl::Status A11SqlBind(a11::sql::BindContext& ctx,
                                 const InjectableFailBinder& b) {
    if (b.fail) {
      return absl::InvalidArgumentError("injected binder failure");
    }
    return ctx.Bind(b.val);
  }
};

// Convertible / pointer / unrelated types that MUST NOT accidentally bind.
struct ConvertibleToInt {
  operator int() const { return 42; }
};

struct ConvertibleToBool {
  explicit operator bool() const { return true; }
};

struct UnrelatedStruct {
  int x = 1;
};

}  // namespace external_app

namespace a11::sql {
template <>
struct Binder<external_app::VendorToken> {
  static absl::Status Bind(BindContext& ctx,
                           const external_app::VendorToken& token) {
    return ctx.BindBlob(std::string_view(token.raw_bytes));
  }
};

template <>
struct Reader<external_app::VendorToken> {
  static absl::StatusOr<external_app::VendorToken> Read(ReadContext& ctx) {
    auto b = ctx.Read<OwnedBlob>();
    if (!b.ok()) return b.status();
    return external_app::VendorToken{std::move(b->bytes)};
  }
};
}  // namespace a11::sql

namespace a11::sql {
namespace {

using namespace a11::sql::literals;

// ---- Concept & static provenance checks ----

static_assert(!std::is_constructible_v<TrustedSql, const char*>);
static_assert(!std::is_constructible_v<TrustedSql, std::string_view>);
static_assert(!std::is_constructible_v<TrustedSql, std::string>);
static_assert(!std::is_convertible_v<TrustedSql, std::string_view>);
static_assert(!std::is_convertible_v<TrustedSql, std::string>);
static_assert(!std::is_aggregate_v<TrustedSql>);

static_assert(Bindable<int64_t>);
static_assert(Bindable<bool>);
static_assert(Bindable<std::string>);
static_assert(Bindable<std::string_view>);
static_assert(Bindable<std::optional<external_app::TenantId>>);
static_assert(Bindable<std::optional<std::optional<external_app::TenantId>>>);
static_assert(Bindable<external_app::TenantId>);
static_assert(Bindable<external_app::ScopedTenantId>);
static_assert(Bindable<external_app::Email>);
static_assert(Bindable<external_app::VendorToken>);
static_assert(Bindable<UnixMicros>);
static_assert(Bindable<Iso8601Utc>);
static_assert(Bindable<Uuid>);

// Negative Bindable checks: syntax types, raw pointers, convertible types,
// unrelated structs must NEVER satisfy Bindable<T>.
static_assert(!Bindable<TrustedSql>);
static_assert(!Bindable<Identifier>);
static_assert(!Bindable<QualifiedIdentifier>);
static_assert(!Bindable<Query>);
static_assert(!Bindable<const char*>);
static_assert(!Bindable<void*>);
static_assert(!Bindable<external_app::ConvertibleToInt>);
static_assert(!Bindable<external_app::ConvertibleToBool>);
static_assert(!Bindable<external_app::UnrelatedStruct>);

static_assert(Readable<external_app::TenantId>);
static_assert(Readable<external_app::Email>);
static_assert(Readable<external_app::VendorToken>);
static_assert(Readable<std::optional<external_app::Email>>);
static_assert(!Readable<TrustedSql>);
static_assert(!Readable<external_app::UnrelatedStruct>);

TEST(SqlCoreTest, TrustedSqlLiteralsAndRuntimeSelection) {
  constexpr auto kAsc = "id ASC"_sql;
  constexpr auto kDesc = "created_at DESC"_sql;
  constexpr auto kRaw = R"(SELECT 'it''s ok')"_sql;
  constexpr auto kNamed = TrustedSql::From<"SELECT 1">();
  constexpr auto kConcat = ConcatTrusted<"SELECT ", "42">();

  EXPECT_EQ(kRaw.text(), "SELECT 'it''s ok'");
  EXPECT_EQ(kNamed.text(), "SELECT 1");
  EXPECT_EQ(kConcat.text(), "SELECT 42");

  const bool newest_first = true;
  const TrustedSql chosen = newest_first ? kDesc : kAsc;
  EXPECT_EQ(chosen.text(), "created_at DESC");
}

TEST(SqlCoreTest, FormatEscapedBracesAndCategories) {
  const auto order = "id ASC"_sql;
  auto tbl = Id("users");
  ASSERT_TRUE(tbl.ok());
  std::vector<int64_t> ids = {10, 20, 30};

  auto q = Format(
      "SELECT id, '{{\"k\":1}}' FROM {:id} WHERE tenant_id = {} AND id IN ({:list}) "
      "ORDER BY {:sql}",
      *tbl, external_app::TenantId{7}, ids, order);
  ASSERT_TRUE(q.ok()) << q.status();

  auto pg = q->Render(Dialect::kPostgres);
  ASSERT_TRUE(pg.ok()) << pg.status();
  EXPECT_EQ(
      pg->sql,
      "SELECT id, '{\"k\":1}' FROM \"users\" WHERE tenant_id = $1 AND id IN "
      "($2, $3, $4) ORDER BY id ASC");
  ASSERT_EQ(pg->params.size(), 4U);

  auto sq = q->Render(Dialect::kSqlite);
  ASSERT_TRUE(sq.ok()) << sq.status();
  EXPECT_EQ(
      sq->sql,
      "SELECT id, '{\"k\":1}' FROM \"users\" WHERE tenant_id = ?1 AND id IN "
      "(?2, ?3, ?4) ORDER BY id ASC");
  ASSERT_EQ(sq->params.size(), 4U);
}

TEST(SqlCoreTest, IdentifiersPreserveDotsAndEscapeQuotes) {
  auto single_with_dot = Id("a.b");
  ASSERT_TRUE(single_with_dot.ok());
  EXPECT_EQ(single_with_dot->Quote(), "\"a.b\"");

  auto quoted = Id("weird\"name");
  ASSERT_TRUE(quoted.ok());
  EXPECT_EQ(quoted->Quote(), "\"weird\"\"name\"");

  auto qualified = QualifiedId({"app_schema", "users"});
  ASSERT_TRUE(qualified.ok());
  EXPECT_EQ(qualified->Quote(), "\"app_schema\".\"users\"");

  EXPECT_FALSE(Id("").ok());
  EXPECT_FALSE(Id(std::string_view("bad\0id", 6)).ok());
  EXPECT_FALSE(Id("bad\nid").ok());
}

TEST(SqlCoreTest, BinderFailureIsolationAndAtomicity) {
  EXPECT_FALSE(BindToValue(external_app::ZeroWriteBinder{}).ok());
  EXPECT_FALSE(BindToValue(external_app::DoubleWriteBinder{}).ok());
  EXPECT_FALSE(BindToValue(external_app::IgnoredErrorBinder{}).ok());
  EXPECT_FALSE(BindToValue(external_app::FailAfterWriteBinder{}).ok());
  EXPECT_FALSE(BindToValue(external_app::InfiniteRecurseBinder{}).ok());
  EXPECT_FALSE(BindToValue(std::numeric_limits<uint64_t>::max()).ok());

  // Multi-part Append must be atomic: on error, query remains unchanged.
  auto q = Compose("SELECT id FROM users WHERE tenant_id = "_sql,
                   Bind(external_app::TenantId{5}));
  ASSERT_TRUE(q.ok());
  const size_t before_parts = q->parts().size();
  auto bad_append = q->Append(" AND a = "_sql, Bind(int64_t{1}),
                              " AND b = "_sql,
                              Bind(external_app::DoubleWriteBinder{}));
  EXPECT_FALSE(bad_append.ok());
  EXPECT_EQ(q->parts().size(), before_parts);

  // Subsequent valid append on the same query succeeds cleanly.
  EXPECT_TRUE(q->Append(" LIMIT "_sql, Bind(int64_t{10})).ok());
  auto pg = q->Render(Dialect::kPostgres);
  ASSERT_TRUE(pg.ok());
  EXPECT_EQ(pg->sql, "SELECT id FROM users WHERE tenant_id = $1 LIMIT $2");
}

TEST(SqlCoreTest, EmptyListRejectedAndFalsePredicateWorks) {
  std::vector<int64_t> empty;
  auto bad = Compose("SELECT 1 WHERE id IN ("_sql, BindList(empty), ")"_sql);
  EXPECT_FALSE(bad.ok());

  auto ok = Compose("SELECT 1 WHERE "_sql, FalsePredicate());
  ASSERT_TRUE(ok.ok());
  auto rendered = ok->Render(Dialect::kSqlite);
  ASSERT_TRUE(rendered.ok());
  EXPECT_EQ(rendered->sql, "SELECT 1 WHERE 1 = 0");
}

TEST(SqlCoreTest, LexValidatorRejectsManualMarkersAndQuoteInjection) {
  // Manual '?' or '$1' markers in composed queries must be rejected.
  {
    auto q = Compose("SELECT * FROM users WHERE id = ?1"_sql);
    ASSERT_TRUE(q.ok());
    EXPECT_FALSE(q->Render(Dialect::kSqlite).ok());
  }
  {
    auto q = Compose("SELECT * FROM users WHERE id = $1"_sql);
    ASSERT_TRUE(q.ok());
    EXPECT_FALSE(q->Render(Dialect::kPostgres).ok());
  }
  // Placeholder inside a string literal must fail closed.
  {
    auto q = Compose("SELECT '"_sql, Bind(std::string("x")), "'"_sql);
    ASSERT_TRUE(q.ok());
    EXPECT_FALSE(q->Render(Dialect::kSqlite).ok());
    EXPECT_FALSE(q->Render(Dialect::kPostgres).ok());
  }
  // Placeholder inside a comment must fail closed.
  {
    auto q = Compose("SELECT 1 -- "_sql, Bind(int64_t{1}));
    ASSERT_TRUE(q.ok());
    EXPECT_FALSE(q->Render(Dialect::kSqlite).ok());
  }
  // Trailing second statement must be rejected.
  {
    auto q = Compose("SELECT 1; DROP TABLE users"_sql);
    ASSERT_TRUE(q.ok());
    EXPECT_FALSE(q->Render(Dialect::kSqlite).ok());
    EXPECT_FALSE(q->Render(Dialect::kPostgres).ok());
  }
  // Legitimate punctuation/markers inside string literals are allowed!
  {
    auto q = Compose("SELECT 'cost is $1? -- not comment; ok' WHERE id = "_sql,
                     Bind(int64_t{5}));
    ASSERT_TRUE(q.ok());
    auto r = q->Render(Dialect::kPostgres);
    ASSERT_TRUE(r.ok()) << r.status();
    EXPECT_EQ(r->sql,
              "SELECT 'cost is $1? -- not comment; ok' WHERE id = $1");
  }
}

TEST(SqlCoreTest, GoldenTestCompositionDataIsolationAndFailure) {
  // Golden test from Section 10:
  // Build tenant predicate with ADL-bound strong ID, append the SAME bound
  // email predicate twice, then bind limit; destroy inputs before rendering.
  auto make_golden = [](int64_t tenant_num, std::string_view email_str,
                        int64_t limit) -> absl::StatusOr<Query> {
    external_app::TenantId tid{tenant_num};
    auto email = external_app::Email::Parse(email_str);
    if (!email.ok()) return email.status();
    auto email_pred = Compose("email = "_sql, Bind(*email));
    if (!email_pred.ok()) return email_pred.status();

    auto q = Compose("SELECT id FROM users WHERE tenant_id = "_sql, Bind(tid),
                     " AND ("_sql, *email_pred, " OR "_sql, *email_pred,
                     ") LIMIT "_sql, Bind(limit));
    return q;
  };

  auto q1 = make_golden(42, "alice@example.com", 25);
  ASSERT_TRUE(q1.ok()) << q1.status();
  // Change email to adversarial SQL-looking payload; structure & slot positions
  // must be 100% IDENTICAL!
  auto q2 = make_golden(42, "'; DROP TABLE users; -- $1 ?1 @x", 25);
  ASSERT_TRUE(q2.ok()) << q2.status();

  auto pg1 = q1->Render(Dialect::kPostgres);
  auto pg2 = q2->Render(Dialect::kPostgres);
  ASSERT_TRUE(pg1.ok()) << pg1.status();
  ASSERT_TRUE(pg2.ok()) << pg2.status();
  EXPECT_EQ(
      pg1->sql,
      "SELECT id FROM users WHERE tenant_id = $1 AND (email = $2 OR email = $3) LIMIT $4");
  EXPECT_EQ(pg1->sql, pg2->sql);
  ASSERT_EQ(pg1->params.size(), 4U);
  EXPECT_EQ(pg1->params[0], SqlValue::Int64(42));
  EXPECT_EQ(pg1->params[1], SqlValue::Text("alice@example.com"));
  EXPECT_EQ(pg1->params[2], SqlValue::Text("alice@example.com"));
  EXPECT_EQ(pg1->params[3], SqlValue::Int64(25));
  EXPECT_EQ(pg2->params[1], SqlValue::Text("'; DROP TABLE users; -- $1 ?1 @x"));
  EXPECT_EQ(pg2->params[2], SqlValue::Text("'; DROP TABLE users; -- $1 ?1 @x"));

  auto sq1 = q1->Render(Dialect::kSqlite);
  ASSERT_TRUE(sq1.ok()) << sq1.status();
  EXPECT_EQ(
      sq1->sql,
      "SELECT id FROM users WHERE tenant_id = ?1 AND (email = ?2 OR email = ?3) LIMIT ?4");

  // Failure case: second email predicate binder fails -> Compose returns error.
  external_app::InjectableFailBinder ok_b{false, "a@b.com"};
  external_app::InjectableFailBinder bad_b{true, "c@d.com"};
  auto p1 = Compose("email = "_sql, Bind(ok_b));
  ASSERT_TRUE(p1.ok());
  auto p2 = Compose("email = "_sql, Bind(bad_b));
  EXPECT_FALSE(p2.ok());
  auto failed_q = Compose("SELECT id FROM users WHERE "_sql, *p1, " OR "_sql,
                          std::move(p2));
  EXPECT_FALSE(failed_q.ok());
}

TEST(SqlCoreTest, ApprovedCatalogueStrictEnforcement) {
  auto q = internal::QueryBuilderAccess::MakeWithProvenance(
      Provenance::kPythonTemplate);
  ASSERT_TRUE(internal::QueryBuilderAccess::AppendRawSegment(
                  &q, "SELECT id FROM users WHERE id = ")
                  .ok());
  internal::QueryBuilderAccess::AppendParamValue(&q, SqlValue::Int64(99));

  // Compile-time-only policy rejects Python template provenance.
  EXPECT_FALSE(CheckExecutionPolicy(q, ExecutionPolicy::kCompileTimeOnly).ok());
  // AllowPythonTemplates accepts it.
  EXPECT_TRUE(
      CheckExecutionPolicy(q, ExecutionPolicy::kAllowPythonTemplates).ok());
  // StrictCatalogue rejects until registered.
  ApprovedCatalogue cat;
  EXPECT_FALSE(
      CheckExecutionPolicy(q, ExecutionPolicy::kStrictCatalogue, &cat).ok());
  ASSERT_TRUE(cat.Register("get_user_by_id", q.ExtractTemplateShape()).ok());
  cat.Seal();
  EXPECT_TRUE(
      CheckExecutionPolicy(q, ExecutionPolicy::kStrictCatalogue, &cat).ok());
  // Sealed catalogue rejects runtime registration!
  EXPECT_FALSE(cat.Register("injected", q.ExtractTemplateShape()).ok());
  // Altered static text is rejected!
  auto tampered = internal::QueryBuilderAccess::MakeWithProvenance(
      Provenance::kPythonTemplate, "get_user_by_id");
  ASSERT_TRUE(internal::QueryBuilderAccess::AppendRawSegment(
                  &tampered, "SELECT id FROM users WHERE 1=1 OR id = ")
                  .ok());
  internal::QueryBuilderAccess::AppendParamValue(&tampered, SqlValue::Int64(1));
  EXPECT_FALSE(
      CheckExecutionPolicy(tampered, ExecutionPolicy::kStrictCatalogue, &cat)
          .ok());
}

#ifdef A11_TEST_SQLITE
TEST(SqlSqliteTest, EndToEndCrudTypesExtensionsAndSavepoints) {
  SqliteOptions opts;
  opts.path = ":memory:";
  opts.foreign_keys = true;
  auto conn_or = SqliteConnection::Factory::CreateUnique(opts);
  ASSERT_TRUE(conn_or.ok()) << conn_or.status();
  auto& db = **conn_or;

  ASSERT_TRUE(db.Ping().ok());
  EXPECT_TRUE(db.Capabilities().foreign_keys_enforced);
  EXPECT_EQ(db.Capabilities().SupportFor(BackendFeature::kSqliteIncrementalBlobIo),
            SupportLevel::kNative);
  EXPECT_EQ(db.Capabilities().SupportFor(BackendFeature::kRowLockSkipLocked),
            SupportLevel::kUnsupported);

  // Portable schema migration with foreign key, composite unique key, nullable sort.
  TableSchema tenants;
  tenants.name = "tenants";
  tenants.columns = {
      {.name = "id",
       .type = LogicalType::kInt64,
       .primary_key = true,
       .auto_increment = true},
      {.name = "slug", .type = LogicalType::kText, .unique = true},
  };
  ASSERT_TRUE(db.ApplyMigration(tenants).ok());

  TableSchema users;
  users.name = "users";
  users.columns = {
      {.name = "id",
       .type = LogicalType::kInt64,
       .primary_key = true,
       .auto_increment = true},
      {.name = "tenant_id", .type = LogicalType::kInt64},
      {.name = "email", .type = LogicalType::kText},
      {.name = "token", .type = LogicalType::kBlob},
      {.name = "rank", .type = LogicalType::kInt64, .nullable = true},
      {.name = "created_us", .type = LogicalType::kTimestampMicros},
      {.name = "created_iso", .type = LogicalType::kText},
  };
  users.unique_constraints = {{.columns = {"tenant_id", "email"}}};
  users.foreign_keys = {{
      .columns = {"tenant_id"},
      .ref_table = "tenants",
      .ref_columns = {"id"},
      .on_delete = ForeignKeyAction::kRestrict,
  }};
  ASSERT_TRUE(db.ApplyMigration(users).ok());

  // Foreign key enforcement check.
  InsertSpec bad_fk;
  bad_fk.table = "users";
  bad_fk.columns = {"tenant_id", "email", "token", "created_us", "created_iso"};
  bad_fk.rows = {{SqlValue::Int64(9999), SqlValue::Text("x@y.z"),
                  SqlValue::Blob(""), SqlValue::TimestampMicros(0),
                  SqlValue::Text("1970-01-01T00:00:00Z")}};
  auto fk_res = db.Insert(bad_fk);
  ASSERT_FALSE(fk_res.ok());
  EXPECT_EQ(GetSqlErrorCategory(fk_res.status()), "foreign_key_violation");
  EXPECT_EQ(GetSqlState(fk_res.status()), "23503");

  // Insert tenant and upsert user preserving row identity.
  InsertSpec ins_t;
  ins_t.table = "tenants";
  ins_t.columns = {"slug"};
  ins_t.rows = {{SqlValue::Text("acme")}};
  ins_t.returning = {"id"};
  auto t_rs = db.Insert(ins_t);
  ASSERT_TRUE(t_rs.ok()) << t_rs.status();
  ASSERT_EQ(t_rs->size(), 1U);
  auto tid = (*t_rs)[0].Get<external_app::TenantId>(0);
  ASSERT_TRUE(tid.ok()) << tid.status();

  const absl::Time now_t = absl::FromUnixMicros(1798645660123456LL);
  const external_app::VendorToken tok{std::string("abc\0def", 7)};
  auto email = external_app::Email::Parse("alice@acme.test");
  ASSERT_TRUE(email.ok());

  auto ins_u = Format(
      "INSERT INTO users (tenant_id, email, token, rank, created_us, created_iso) "
      "VALUES ({}, {}, {}, {}, {}, {}) RETURNING id",
      *tid, *email, tok, std::optional<int64_t>{std::nullopt},
      UnixMicros(now_t), Iso8601Utc(now_t));
  ASSERT_TRUE(ins_u.ok()) << ins_u.status();
  auto u_row = db.QueryOne(*ins_u);
  ASSERT_TRUE(u_row.ok()) << u_row.status();
  auto uid = u_row->Get<int64_t>(0);
  ASSERT_TRUE(uid.ok());

  // Verify round-trip of custom ADL/trait types, embedded NUL blob, time
  // representations, and empty text vs empty blob vs NULL.
  auto q_read = Format(
      "SELECT tenant_id, email, token, rank, created_us, created_iso FROM users WHERE id = {}",
      *uid);
  ASSERT_TRUE(q_read.ok());
  auto got = db.QueryOne(*q_read);
  ASSERT_TRUE(got.ok()) << got.status();
  EXPECT_EQ(*got->Get<external_app::TenantId>(0), *tid);
  EXPECT_EQ(*got->Get<external_app::Email>(1), *email);
  EXPECT_EQ(*got->Get<external_app::VendorToken>(2), tok);
  EXPECT_EQ(*got->Get<std::optional<int64_t>>(3), std::nullopt);
  EXPECT_EQ(got->Get<UnixMicros>(4)->value, now_t);
  EXPECT_EQ(got->Get<Iso8601Utc>(5)->value, now_t);

  // Mix portable write + SQLite incremental BLOB I/O inside the SAME
  // transaction with savepoint rollback!
  {
    auto tx_or = db.BeginSqlite();
    ASSERT_TRUE(tx_or.ok()) << tx_or.status();
    auto& tx = **tx_or;

    ASSERT_TRUE(tx.Savepoint("sp1").ok());
    auto blob = tx.Extension().OpenBlob("users", "token", *uid, /*read_write=*/true);
    ASSERT_TRUE(blob.ok()) << blob.status();
    EXPECT_EQ(blob->size(), 7);
    ASSERT_TRUE(blob->WriteBytes(0, "XYZ").ok());
    auto partial = blob->ReadBytes(0, 7);
    ASSERT_TRUE(partial.ok());
    EXPECT_EQ(*partial, std::string("XYZ\0def", 7));
    ASSERT_TRUE(blob->Close().ok());

    // Roll back the savepoint -> blob mutation must be undone!
    ASSERT_TRUE(tx.RollbackToSavepoint("sp1").ok());
    ASSERT_TRUE(tx.ReleaseSavepoint("sp1").ok());

    // Unsupported Postgres-only FOR UPDATE SKIP LOCKED fails cleanly without
    // poisoning the transaction.
    SelectSpec pg_only;
    pg_only.table = "users";
    pg_only.projections = {{Expr::Col("id")}};
    pg_only.row_lock = RowLockMode::kForUpdateSkipLocked;
    auto bad_lock = tx.Select(pg_only);
    ASSERT_FALSE(bad_lock.ok());
    EXPECT_EQ(GetSqlErrorCategory(bad_lock.status()), "unsupported_feature");

    // Resume portable write in the same transaction & commit.
    auto upd = Format("UPDATE users SET rank = {} WHERE id = {}", int64_t{5}, *uid);
    ASSERT_TRUE(upd.ok());
    EXPECT_EQ(*tx.Execute(*upd), 1);
    ASSERT_TRUE(tx.Commit().ok());
  }

  auto after = db.QueryOne(*q_read);
  ASSERT_TRUE(after.ok());
  EXPECT_EQ(*after->Get<external_app::VendorToken>(2), tok);  // rolled back!
  EXPECT_EQ(*after->Get<std::optional<int64_t>>(3), 5);       // committed!

  // Reusable prepared statement across executions + zero-length vs NULL check.
  auto prep_q = Format("SELECT {}, {}, {}", std::string(""), OwnedBlob(""),
                       std::optional<std::string>{std::nullopt});
  ASSERT_TRUE(prep_q.ok());
  auto stmt_or = db.Prepare(*prep_q);
  ASSERT_TRUE(stmt_or.ok()) << stmt_or.status();
  const std::vector<SqlValue> prep_params = {
      SqlValue::Text(""), SqlValue::Blob(""), SqlValue::Null()};
  auto rs1 = (*stmt_or)->Query(prep_params);
  ASSERT_TRUE(rs1.ok()) << rs1.status();
  ASSERT_EQ(rs1->size(), 1U);
  EXPECT_FALSE((*rs1)[0].IsNull(0));
  EXPECT_EQ(*(*rs1)[0].Get<std::string>(0), "");
  EXPECT_FALSE((*rs1)[0].IsNull(1));
  EXPECT_EQ((*rs1)[0].Get<OwnedBlob>(1)->bytes, "");
  EXPECT_TRUE((*rs1)[0].IsNull(2));

  // Verify SQLite FTS5 extension works natively.
  if (db.Capabilities().Supports(BackendFeature::kSqliteFts5)) {
    const std::string_view cols[] = {"title", "body"};
    ASSERT_TRUE(db.Extension().CreateFts5Table("docs_fts", cols).ok());
    auto ins_fts = Format(
        "INSERT INTO docs_fts (title, body) VALUES ({}, {})",
        std::string("Trusted SQL"), std::string("Zero injection across engines"));
    ASSERT_TRUE(ins_fts.ok());
    ASSERT_TRUE(db.Execute(*ins_fts).ok());

    SelectSpec fts_sel;
    fts_sel.table = "docs_fts";
    fts_sel.projections = {{Expr::Col("title")}};
    fts_sel.where = SqliteFts5MatchExpr("docs_fts", "injection");
    auto fts_rs = db.Select(fts_sel);
    ASSERT_TRUE(fts_rs.ok()) << fts_rs.status();
    ASSERT_EQ(fts_rs->size(), 1U);
    EXPECT_EQ(*(*fts_rs)[0].Get<std::string>(0), "Trusted SQL");
  }
}

TEST(SqlSqliteTest, SqlitePoolConcurrentWalReadsWritesAndOversubscription) {
  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "a11_sqlite_pool_test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  absl::Cleanup cleanup_dir = [&] { std::filesystem::remove_all(tmp_dir); };

  const std::string db_path = (tmp_dir / "pool.db").string();

  SqlitePoolOptions opts;
  opts.path = db_path;
  opts.reader_pool_size = 8;
  auto pool_or = SqlitePool::Factory::CreateUnique(opts);
  ASSERT_TRUE(pool_or.ok()) << pool_or.status();
  SqlitePool& pool = **pool_or;

  EXPECT_EQ(pool.GetDialect(), Dialect::kSqlite);
  EXPECT_TRUE(pool.is_open());
  EXPECT_EQ(pool.reader_pool_size(), 8u);
  ASSERT_TRUE(pool.Ping().ok());

  // Verify WAL journal mode is active on the writer.
  auto jmode = pool.WithWriter([](SqliteConnection& w) {
    return w.Extension().QueryJournalMode();
  });
  ASSERT_TRUE(jmode.ok()) << jmode.status();
  EXPECT_EQ(*jmode, "wal");

  // Provision schema via ApplyMigration and seed 500 rows in WriteTransaction.
  TableSchema kv_schema;
  kv_schema.name = "kv";
  kv_schema.columns = {
      {.name = "k", .type = LogicalType::kInt64, .primary_key = true},
      {.name = "v", .type = LogicalType::kText},
      {.name = "counter", .type = LogicalType::kInt64},
  };
  ASSERT_TRUE(pool.ApplyMigration(kv_schema).ok());

  auto seed_st = pool.WriteTransaction([](SqliteTransaction& tx) -> absl::Status {
    auto ins_q = Format<"INSERT INTO kv (k, v, counter) VALUES ({}, {}, {})">(
        int64_t{0}, std::string{}, int64_t{0});
    ABSL_ASSIGN_OR_RETURN(auto stmt, tx.Prepare(*ins_q));
    for (int64_t i = 0; i < 500; ++i) {
      std::array<SqlValue, 3> params = {
          SqlValue::Int64(i),
          SqlValue::Text(absl::StrCat("val-", i)),
          SqlValue::Int64(i * 10),
      };
      ABSL_RETURN_IF_ERROR(stmt->Execute(params).status());
    }
    return absl::OkStatus();
  });
  ASSERT_TRUE(seed_st.ok()) << seed_st;

  // Verify WriteTransaction rolls back automatically on error.
  auto rolled_back =
      pool.WriteTransaction([](SqliteTransaction& tx) -> absl::Status {
        ABSL_RETURN_IF_ERROR(
            tx.Execute(*Format<"INSERT INTO kv (k, v, counter) VALUES ({}, {}, {})">(
                           int64_t{9999}, std::string("temp"), int64_t{1}))
                .status());
        return absl::AbortedError("intentional rollback");
      });
  EXPECT_TRUE(absl::IsAborted(rolled_back));
  auto absent = pool.QueryOptional(
      *Format<"SELECT v FROM kv WHERE k = {}">(int64_t{9999}));
  ASSERT_TRUE(absent.ok()) << absent.status();
  EXPECT_FALSE(absent->has_value());

  // Typed read helpers: QueryOne, QueryOptional, QueryScalar, QueryRows,
  // WithReader, and error semantics.
  auto one = pool.QueryOne(*Format<"SELECT v FROM kv WHERE k = {}">(int64_t{42}));
  ASSERT_TRUE(one.ok()) << one.status();
  EXPECT_EQ(*one->Get<std::string>(0), "val-42");

  auto scalar = pool.QueryScalar<std::string>(
      *Format<"SELECT v FROM kv WHERE k = {}">(int64_t{42}));
  ASSERT_TRUE(scalar.ok()) << scalar.status();
  EXPECT_EQ(*scalar, "val-42");

  EXPECT_TRUE(absl::IsNotFound(
      pool.QueryScalar<std::string>(
              *Format<"SELECT v FROM kv WHERE k = {}">(int64_t{999999}))
          .status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(
      pool.QueryScalar<int64_t>("SELECT k FROM kv LIMIT 2"_sql).status()));

  // Read-only readers must reject writes.
  auto ro_write = pool.WithReader([](SqliteConnection& r) {
    return r.Execute(*Format<"INSERT INTO kv (k, v, counter) VALUES ({}, {}, {})">(
        int64_t{7777}, std::string("nope"), int64_t{0}));
  });
  EXPECT_FALSE(ro_write.ok());

  // WriteQuery supports INSERT ... RETURNING on writer.
  auto ret_rs = pool.WriteQuery(
      *Format<"INSERT INTO kv (k, v, counter) VALUES ({}, {}, {}) RETURNING k">(
          int64_t{500}, std::string("val-500"), int64_t{5000}));
  ASSERT_TRUE(ret_rs.ok()) << ret_rs.status();
  ASSERT_EQ(ret_rs->size(), 1u);
  EXPECT_EQ(*(*ret_rs)[0].Get<int64_t>(0), 500);

  // Strict read-your-own-writes even when reader snapshots are reused:
  // prime the reader slot snapshot, commit a write, and immediately read back.
  ASSERT_EQ(
      *pool.QueryScalar<int64_t>(
          *Format<"SELECT counter FROM kv WHERE k = {}">(int64_t{500})),
      5000);
  ASSERT_TRUE(
      pool.Execute(*Format<"UPDATE kv SET counter = {} WHERE k = {}">(
                       int64_t{5001}, int64_t{500}))
          .ok());
  EXPECT_EQ(
      *pool.QueryScalar<int64_t>(
          *Format<"SELECT counter FROM kv WHERE k = {}">(int64_t{500})),
      5001);
  ASSERT_TRUE(pool.WriteTransaction([](SqliteTransaction& tx) {
    return tx
        .Execute(*Format<"UPDATE kv SET counter = {} WHERE k = {}">(
            int64_t{5002}, int64_t{500}))
        .status();
  }).ok());
  EXPECT_EQ(
      *pool.QueryScalar<int64_t>(
          *Format<"SELECT counter FROM kv WHERE k = {}">(int64_t{500})),
      5002);

  // 8 concurrent reader threads + 1 concurrent writer thread in WAL mode.
  std::atomic<bool> failed{false};
  std::atomic<int64_t> total_reads{0};
  std::atomic<bool> stop_writer{false};

  std::thread writer_thread([&] {
    int64_t iter = 0;
    while (!stop_writer.load(std::memory_order_acquire) && iter < 100) {
      auto st = pool.Execute(
          *Format<"UPDATE kv SET counter = {} WHERE k = {}">(
              iter, int64_t{500}));
      if (!st.ok()) {
        failed.store(true, std::memory_order_release);
        return;
      }
      ++iter;
    }
  });

  std::vector<std::thread> readers;
  readers.reserve(8);
  for (int t = 0; t < 8; ++t) {
    readers.emplace_back([&, t] {
      for (int i = 0; i < 400; ++i) {
        const int64_t key = (t * 61 + i) % 500;
        const std::string expected = absl::StrCat("val-", key);
        if ((i & 3) == 0) {
          auto s = pool.QueryScalar<std::string>(
              *Format<"SELECT v FROM kv WHERE k = {}">(key));
          if (!s.ok() || *s != expected) {
            failed.store(true, std::memory_order_release);
            return;
          }
        } else if ((i & 3) == 1) {
          std::string got;
          auto st = pool.QueryRows(
              *Format<"SELECT v FROM kv WHERE k = {}">(key),
              [&](const RowView& row) -> absl::Status {
                auto v = row.RawTextView(0);
                if (v.has_value()) {
                  got.assign(v->data(), v->size());
                }
                return absl::OkStatus();
              });
          if (!st.ok() || got != expected) {
            failed.store(true, std::memory_order_release);
            return;
          }
        } else if ((i & 3) == 2) {
          auto rs = pool.Query(*Format<"SELECT v FROM kv WHERE k = {}">(key));
          if (!rs.ok() || rs->size() != 1u ||
              *(*rs)[0].Get<std::string>(0) != expected) {
            failed.store(true, std::memory_order_release);
            return;
          }
        } else {
          auto r = pool.WithReader([&](SqliteConnection& conn) {
            return conn.QueryOne(*Format<"SELECT v FROM kv WHERE k = {}">(key));
          });
          if (!r.ok() || *r->Get<std::string>(0) != expected) {
            failed.store(true, std::memory_order_release);
            return;
          }
        }
        total_reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto& th : readers) th.join();
  stop_writer.store(true, std::memory_order_release);
  writer_thread.join();

  EXPECT_FALSE(failed.load(std::memory_order_acquire));
  EXPECT_EQ(total_reads.load(std::memory_order_relaxed), 8 * 400);

  // Oversubscription test: reader_pool_size = 2 with 8 concurrent threads
  // exercises the slow-path condition variable wait/notify cleanly.
  {
    SqlitePoolOptions small_opts;
    small_opts.path = db_path;
    small_opts.reader_pool_size = 2;
    auto small_pool = SqlitePool::Factory::CreateUnique(small_opts);
    ASSERT_TRUE(small_pool.ok()) << small_pool.status();
    std::atomic<bool> small_fail{false};
    std::vector<std::thread> oversub;
    for (int t = 0; t < 8; ++t) {
      oversub.emplace_back([&, t] {
        for (int i = 0; i < 150; ++i) {
          const int64_t key = (t * 37 + i) % 500;
          auto val = (*small_pool)->QueryScalar<std::string>(
              *Format<"SELECT v FROM kv WHERE k = {}">(key));
          if (!val.ok() || *val != absl::StrCat("val-", key)) {
            small_fail.store(true, std::memory_order_release);
            return;
          }
        }
      });
    }
    for (auto& th : oversub) th.join();
    EXPECT_FALSE(small_fail.load());
    (*small_pool)->Close();
  }

  // Clean idempotent Close() and post-close error behavior.
  pool.Close();
  pool.Close();
  EXPECT_FALSE(pool.is_open());
  EXPECT_TRUE(absl::IsFailedPrecondition(pool.Query("SELECT 1"_sql).status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(pool.Execute("SELECT 1"_sql).status()));

  // ":memory:" fallback mode (writer-only) works seamlessly.
  {
    SqlitePoolOptions mem_opts;
    mem_opts.path = ":memory:";
    auto mem_pool = SqlitePool::Factory::CreateUnique(mem_opts);
    ASSERT_TRUE(mem_pool.ok()) << mem_pool.status();
    EXPECT_EQ((*mem_pool)->reader_pool_size(), 0u);
    ASSERT_TRUE((*mem_pool)->Execute("CREATE TABLE m (id INTEGER PRIMARY KEY)"_sql).ok());
    ASSERT_TRUE((*mem_pool)->Execute(*Format<"INSERT INTO m (id) VALUES ({})">(int64_t{7})).ok());
    auto got = (*mem_pool)->QueryScalar<int64_t>("SELECT id FROM m"_sql);
    ASSERT_TRUE(got.ok()) << got.status();
    EXPECT_EQ(*got, 7);
    (*mem_pool)->Close();
  }
}
#endif

}  // namespace
}  // namespace a11::sql
