# A11 Trusted SQL (`a11::sql` & `a11.sql`)

A11 provides a single, dialect-neutral, injection-safe SQL substrate shared across **A11**, **a11x**, and **Whim** in both C++20 (`-fno-exceptions`) and Python (3.11–3.13 `LiteralString` + 3.14+/3.15 PEP 750 `t"..."` template strings).

## Architecture & Dependency Boundaries

```
                    ┌───────────────────────────────────┐
                    │         a11::sql  (core)          │
                    │  TrustedSql, Identifier, Bind/    │
                    │  Read, Query/Format/Compose,      │
                    │  Lex validator, ApprovedCatalogue,│
                    │  Relational IR + Compiler,        │
                    │  Database/Executor/Transaction    │
                    │  (Abseil ONLY; zero driver SDKs)  │
                    └───────────┬───────────────┬───────┘
                                │               │
          ┌─────────────────────┘               └──────────────────────┐
          ▼                                                            ▼
┌──────────────────────────────┐                         ┌──────────────────────────────┐
│      a11::sql_sqlite         │                         │      a11::sql_postgres       │
│  Vendored hidden SQLite 3.50 │                         │  Native PGWire v3 + OpenSSL  │
│  + FTS5, incremental BLOB,   │                         │  SCRAM-SHA-256/TLS + libuv   │
│  PRAGMAs, savepoints         │                         │  pool, CancelRequest, COPY   │
│  (zero Postgres/OpenSSL/uv)  │                         │  (zero SQLite/libpq/ORM)     │
└──────┬───────────────┬───────┘                         └──────────────┬───────────────┘
       │               │                                                │
       ▼               ▼                                                ▼
 a11::stores     whim_sqlite (custom VFS)                     a11x::db (thin adapter
 (ChunkStore)    + BuildStorage / Index /                     + C++20 ORM lowered to
                 Knowledge / Python LSP diag                  a11::sql Relational IR)
```

* **A11 builds, installs, and runs without `a11x` or `Whim`.**
* **`a11::sql_sqlite`** requires **zero** PostgreSQL, OpenSSL, Boost, or libuv dependencies.
* **`a11::sql_postgres`** requires **zero** SQLite, `libpq`, or ORM dependencies.
* **`a11.sql` (Python)** shares the exact same C++ core, validator, relational compiler, and native drivers via pybind11 (`a11._native.sql`), with zero exported `sqlite3_*` symbols.

---

## Trust Boundary, Provenance & Execution Policies

| Provenance | How it is created | Allowed under `kCompileTimeOnly` | Allowed under `kAllowPythonTemplates` | Allowed under `kStrictApprovedCatalogue` |
| --- | --- | :---: | :---: | :---: |
| `kCompileTime` | C++ `TrustedSql::From<"..." >()` / `"..."_sql` / `Format<"..." >(...)` / `Compose` / `Join` | Yes | Yes | Only if shape registered |
| `kRelationalCompiler` | `CompileSelect` / `CompileInsert` / `CompileUpdate` / `CompileDelete` / `CompileMigration` | Yes | Yes | Yes (controlled path) |
| `kPythonTemplate` | Python `sql.query(t"...")` / `sql.format(...)` | **Rejected** | Yes | **Rejected** unless catalogue-approved |
| `kApprovedCatalogue` | Registered in host-controlled `ApprovedCatalogue` | Yes | Yes | Yes |
| `ExplicitRawSql` | `QueryRaw` / `ExecuteRaw` (only if `allow_explicit_raw_sql = true`) | Opt-in only | Opt-in only | Opt-in only |

### Invariants
1. **No runtime `std::string` → `TrustedSql` constructor** (`= delete`d for `const char*`, `std::string_view`, `std::string`; embedded NUL rejected at `consteval`).
2. **Weakest provenance dominates** across `Compose`, `Join`, subqueries, preparation, and caching; a cache warm-up under a looser policy can never bypass a stricter policy.
3. **Dialect-aware lexical validation** rejects placeholders inside string literals/comments, tokens split across fragments, multi-statement trailing SQL in parameterized queries, manual marker aliasing/gaps, and parameter-limit overflows.
4. **Binder failure isolation**: a binder writing 0 times, >1 time, or returning an error aborts query construction/execution cleanly without stale parameters or partial appends.
5. **Owned lifetimes by default**: deferred `Query` / async calls materialize owned values before returning/queuing; source strings/views/temporaries can be destroyed immediately.
6. **Open relational IR (`Expr::Node`)**: core `Expr::Node` contains only the portable relational algebra plus one open **`Expr::ExtensionExpr`** node whose `ExprEmitContext` only accepts `TrustedSql`, validated `Identifier`s, bound `SqlValue`s, child `Expr`s, or trusted `Query` fragments. Engine-specific helpers (`PgFtsMatchExpr`, `PgJsonbContainsExpr` in `postgres.h`; `SqliteFts5MatchExpr` in `sqlite.h`) live in their respective drivers.

---

## C++20 Cookbook (Zero Edits to A11)

### 1. Bind & read a new domain type via ADL
```cpp
#include "a11/sql/sql.h"

namespace app {
struct TenantId { int64_t value = 0; };

absl::Status A11SqlBind(a11::sql::BindContext& ctx, const TenantId& id) {
  return ctx.BindInt64(id.value);
}

absl::StatusOr<TenantId> A11SqlRead(a11::sql::TypeTag<TenantId>,
                                    a11::sql::ReadContext& ctx) {
  ABSL_ASSIGN_OR_RETURN(int64_t v, ctx.Read<int64_t>());
  if (v <= 0) return absl::InvalidArgumentError("tenant id must be positive");
  return TenantId{v};
}
}  // namespace app
```

### 2. Adapt a third-party type via `Binder<T>` / `Reader<T>`
```cpp
template <>
struct a11::sql::Binder<vendor::Money> {
  static absl::Status Bind(BindContext& ctx, const vendor::Money& m) {
    return ctx.BindInt64(m.cents);
  }
};
template <>
struct a11::sql::Reader<vendor::Money> {
  static absl::StatusOr<vendor::Money> Read(ReadContext& ctx) {
    ABSL_ASSIGN_OR_RETURN(int64_t cents, ctx.Read<int64_t>());
    return vendor::Money{cents};
  }
};
```

### 3. Alternate encodings & validated non-default-constructible readers
- Built-in wrappers: `a11::sql::JsonValue`, `a11::sql::Uuid`, `a11::sql::UnixMicros(t)`, `a11::sql::Iso8601Utc(t)`, `a11::sql::EncodeFor<PostgresTag>(PgTextArray{...})`.
- Readers use `A11SqlRead(TypeTag<T>, ReadContext&)` / `Reader<T>::Read(ReadContext&)` returning `absl::StatusOr<T>`, so `T` does **not** need a default constructor and validates invariants before returning.

### 4. Dynamic composition & reusable prepared statements
```cpp
using namespace a11::sql::literals;
std::vector<a11::sql::Query> clauses;
clauses.push_back(*a11::sql::Format<"tenant_id = {}">(app::TenantId{7}));
if (email.has_value()) {
  clauses.push_back(*a11::sql::Format<"email = {}">(*email));
}
auto where = a11::sql::Join(" AND "_sql, clauses);
auto query = a11::sql::Compose("SELECT id, email FROM users WHERE "_sql,
                               where, " LIMIT "_sql, a11::sql::Bind(int64_t{50}));
auto rs = db.Query(query);

// Reusable prepared statement:
auto stmt = db.Prepare(*a11::sql::Format<"SELECT email FROM users WHERE id = {}">(int64_t{0}));
auto row1 = (*stmt)->Query(std::array{a11::sql::SqlValue::Int64(1)});
auto row2 = (*stmt)->Query(std::array{a11::sql::SqlValue::Int64(2)});
```

---

## Python Cookbook (`a11.sql`)

### Python 3.14+ / 3.15 native PEP 750 t-strings & Python 3.11–3.13 `sql.format`
```python
from dataclasses import dataclass
from a11 import sql

@dataclass
class UserRow:
    id: int
    email: str

# Python 3.14+ / 3.15 (PEP 750):
q = sql.query(t"SELECT id, email FROM users WHERE tenant_id = {tenant_id} LIMIT {limit}")

# Python 3.11–3.13 compatible LiteralString form:
q = sql.format(
    "SELECT id, email FROM users WHERE tenant_id = {tid} LIMIT {limit}",
    tid=tenant_id,
    limit=20,
)
users = db.query(q, as_type=UserRow)
```

### Custom domain hooks, scoped `AdapterRegistry`, & C++ codec bridge
- Define `a11_sql_bind(self, ctx)` / `a11_sql_value(self)` and `@classmethod def a11_sql_read(cls, ctx)` on domain classes.
- Register third-party types in a scoped `sql.AdapterRegistry` with `@reg.encoder(T)` / `@reg.decoder(T)` (invalidated by generation counter; never leaks across connections/plugins).
- Expose existing C++ `Bindable<T>` / `Readable<T>` types to Python without reimplementation using `a11::sql::python::ExposeNativeSqlType<T>(py_cls)` in `cpp/python/sql_type_bridge.h`.

### Python Static Provenance Checker & Strict Catalogue Mode
- Run static provenance verification in CI:
  ```sh
  python -m a11.sql.check path/to/your_package/
  ```
  (Whim also runs matching `python.sql-provenance` diagnostics live in its Python language extension, offering safe `f"..."` → `t"..."` quick fixes.)
- For strict runtime enforcement (`ExecutionPolicy.STRICT_APPROVED_CATALOGUE`), extract trusted template shapes at build time with `a11.sql.check.extract_catalogue_shapes(...)` into a host-controlled `ApprovedCatalogue` passed via `SqliteOptions.catalogue` / `PostgresOptions.catalogue`.

---

## Portability & Capabilities Matrix

| Feature | SQLite (`a11::sql_sqlite`) | PostgreSQL (`a11::sql_postgres`) | Notes |
| --- | --- | --- | --- |
| Parameterized CRUD (`?1` vs `$1`) | Native | Native | Automatic dialect numbering |
| Transactions & Savepoints | Native | Native | RAII rollback on scope exit |
| `INSERT ... ON CONFLICT ... RETURNING` | Native (3.35+) | Native | Compiled identically by `CompileInsert` |
| `ORDER BY ... NULLS FIRST / LAST` | Native (3.30+) | Native | Compiled identically by `CompileSelect` |
| `IS [NOT] DISTINCT FROM` | Equivalent (`IS` / `IS NOT`) | Native | Emitted transparently per dialect |
| `ILIKE` | Equivalent (`LOWER(a) LIKE LOWER(b)`) | Native | Emitted transparently per dialect |
| Foreign key enforcement | Native (`PRAGMA foreign_keys = ON`) | Native | Enabled by default on `SqliteConnection` |
| Normalized error categories | Native (`unique_violation`, `foreign_key_violation`, `not_null_violation`, ...) | Native (SQLSTATE mapping) | Identical via `GetSqlErrorCategory(status)` |
| Out-of-band query cancellation | Native (`sqlite3_interrupt`) | Native (PGWire `CancelRequest`) | Triggered via `QueryOptions::cancel_flag` |
| `FOR UPDATE` / `FOR UPDATE SKIP LOCKED` | **Unsupported** (`kUnimplemented`) | Native | Rejected upfront before execution |
| Advisory locks (`AdvisoryLock` / `Xact`) | **Unsupported** | Native (`PostgresExtension`) | Scoped to live pool/tx/conn |
| `COPY ... FROM STDIN` | **Unsupported** | Native (`PostgresExtension`) | Validated identifiers + CSV/TSV |
| `text[]` array (`PgTextArray`) | **Unsupported** | Native (`BackendEncoder<PostgresTag>`) | Escaped wire encoding + reader |
| Full-text search (`PgFtsMatchExpr`) | **Unsupported** (`kUnimplemented`) | Native (`Expr::Extension`) | Rejected upfront on SQLite |
| Incremental BLOB I/O (`SqliteBlob`) | Native (`SqliteExtension`) | **Unsupported** | Lifetime-pinned to connection |
| FTS5 (`CreateFts5Table` / `SqliteFts5MatchExpr`) | Native (`SQLITE_ENABLE_FTS5`) | **Unsupported** (`kUnimplemented`) | Rejected upfront on PostgreSQL |

---

## `a11x` → A11 API Migration Summary

| Legacy `a11x::db` API | Unified A11 API |
| --- | --- |
| `a11x::db::PgPool` custom PGWire/SCRAM/libuv engine (3,057 LOC) | `a11::sql::PostgresPool` (lifted into `a11::sql_postgres`; `a11x::db::PgPool` is now a thin trusted adapter) |
| `pool.Query(std::string sql, params)` (raw string) | `executor.Query(a11::sql::TrustedSql)` / `executor.Query(a11::sql::Format<"...">(...))` |
| `a11x::db::Query<T>` PG-only string builder | Lowered to `a11::sql::SelectSpec` / `InsertSpec` / `UpdateSpec` / `DeleteSpec` + `Compile*` (runs unchanged on SQLite & Postgres) |
| `a11x::db::PgTransaction` | `a11::sql::Transaction` / `a11::sql::PostgresTransaction` (with Savepoints) |
| Manual `$1`/`$2` placeholder renumbering | Eliminated; handled centrally by `Query::Render(Dialect)` |
| Manual SQLite / Postgres error string checks | `a11::sql::GetSqlErrorCategory(status)` + SQLSTATE / extended code payloads |

---

## Packaging & Build Options

- `A11_BUILD_SQLITE=ON|OFF` — builds `a11::sql_sqlite` (vendored hidden-symbol SQLite 3.50.4 + FTS5) and `SqliteChunkStore`.
- `A11_BUILD_POSTGRES=ON|OFF` — builds `a11::sql_postgres` (native PGWire v3 + OpenSSL + `a11::uv`).
- `find_package(a11 CONFIG REQUIRED COMPONENTS sql_sqlite)` requires **no** OpenSSL, Boost, libuv, or Postgres SDK.
- `find_package(a11 CONFIG REQUIRED COMPONENTS sql_postgres)` requires **no** SQLite or ORM.
