# Copyright 2026 The A11 Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Tests for a11.sql authoring, provenance, adapters, relational IR, and AST."""

from __future__ import annotations

import dataclasses
import datetime
import enum
import math
import pathlib
import uuid

import pytest

from a11 import sql
from a11.sql import relational as rel
from a11.status import StatusCode, StatusException


class _Role(enum.IntEnum):
    MEMBER = 1
    ADMIN = 2


@dataclasses.dataclass
class _UserRow:
    id: int
    uid: sql.Uuid
    name: str
    active: bool
    role: _Role
    note: str | None = None


# ---- Query Authoring & Injection Resistance ----


def test_query_rejects_plain_strings_and_fstrings():
    name = "alice"
    with pytest.raises(TypeError, match="rejects plain strings"):
        sql.query("SELECT 1")
    with pytest.raises(TypeError, match="rejects plain strings"):
        sql.query(f"SELECT {name}")
    with pytest.raises(TypeError):
        sql.query(123)

    # Passing an existing SqlQuery through sql.query() succeeds.
    q = sql.format("SELECT {}", 42)
    assert sql.query(q).provenance == sql.Provenance.PYTHON_TEMPLATE


def test_format_grammar_and_validation():
    q = sql.format(
        "SELECT {col:id}, {{literal}} FROM {tbl:id} WHERE a = {a} AND b IN"
        " ({ids:list}) AND ({pred:sql})",
        col=sql.identifier("user_name"),
        tbl=sql.qualified_identifier("main", "users"),
        a="hello",
        ids=[1, 2, 3],
        pred=sql.format("score >= {}", 10),
    )
    rendered = q.render(sql.Dialect.SQLITE)
    assert (
        rendered.sql
        == 'SELECT "user_name", {literal} FROM "main"."users" WHERE a = ?1'
        " AND b"
        " IN (?2, ?3, ?4) AND (score >= ?5)"
    )
    assert [p.to_python() for p in rendered.params] == [
        "hello",
        1,
        2,
        3,
        10,
    ]
    assert rendered.provenance == sql.Provenance.PYTHON_TEMPLATE

    # Positional indexing + compose + join.
    p1 = sql.format("a = {0}", 7)
    p2 = sql.format("b = {0}", "x")
    joined = sql.join(" AND ", [p1, p2])
    composed = sql.compose(
        sql.format("SELECT * FROM "),
        sql.identifier('weird"tbl.name'),
        sql.format(" WHERE "),
        joined,
    )
    r_pg = composed.render(sql.Dialect.POSTGRES)
    assert r_pg.sql == 'SELECT * FROM "weird""tbl.name" WHERE a = $1 AND b = $2'
    assert [p.to_python() for p in r_pg.params] == [7, "x"]

    # :join_and format specifier
    q_join = sql.format("SELECT 1 WHERE {:join_and}", [p1, p2])
    assert (
        q_join.render(sql.Dialect.SQLITE).sql
        == "SELECT 1 WHERE a = ?1 AND b = ?2"
    )

    # Rejects traversal, conversions, missing/extra args, and raw str.
    with pytest.raises(ValueError, match="Attribute/item traversal"):
        sql.format("SELECT {x.y}", x=1)
    with pytest.raises(ValueError, match="Attribute/item traversal"):
        sql.format("SELECT {x[0]}", x=[1])
    with pytest.raises(ValueError, match="Conversions"):
        sql.format("SELECT {!r}", "x")
    with pytest.raises(ValueError, match="Conversions"):
        sql.format("SELECT {a!s}", a="x")
    with pytest.raises(IndexError):
        sql.format("SELECT {}, {}", 1)
    with pytest.raises(KeyError):
        sql.format("SELECT {missing}")
    with pytest.raises(ValueError, match="Unused positional"):
        sql.format("SELECT {}", 1, 2)
    with pytest.raises(ValueError, match="Unused keyword"):
        sql.format("SELECT {a}", a=1, extra=2)
    with pytest.raises(ValueError, match="Unsupported SQL template format"):
        sql.format("SELECT {:unknown}", 1)
    with pytest.raises(TypeError, match=":sql slot requires SqlQuery"):
        sql.format("SELECT {:sql}", "1 OR 1=1")
    with pytest.raises(TypeError, match=":id slot requires Identifier"):
        sql.format("SELECT {:id}", "users; DROP TABLE users")
    with pytest.raises(TypeError, match="list_param rejects"):
        sql.format("SELECT 1 WHERE x IN ({:list})", "abc")
    with pytest.raises(ValueError, match="must not be empty"):
        sql.format("SELECT 1 WHERE x IN ({:list})", [])
    with pytest.raises(TypeError, match="rejects raw str"):
        sql.compose("SELECT 1")
    with pytest.raises(ValueError, match="requires at least one"):
        sql.join(" AND ", [])


def test_injection_lexical_safety_and_false_predicate():
    # Manual parameter markers and quoted placeholders fail at render time.
    with pytest.raises(StatusException) as exc:
        sql.format("SELECT * FROM t WHERE a = ?").render(sql.Dialect.SQLITE)
    assert exc.value.status.code == StatusCode.INVALID_ARGUMENT

    with pytest.raises(StatusException):
        sql.format("SELECT '{}' ", "abc").render(sql.Dialect.SQLITE)

    with pytest.raises(StatusException):
        sql.format("SELECT 1; DROP TABLE users").render(sql.Dialect.SQLITE)

    # False predicate is genuine COMPILE_TIME provenance.
    fp = sql.false_predicate()
    assert fp.provenance == sql.Provenance.COMPILE_TIME
    assert fp.render(sql.Dialect.SQLITE).sql == "1 = 0"


# ---- Adapters, Scoped Contexts, Cycles, and Native C++ Uuid Codec ----


def test_bind_and_read_context_expiry_and_safety():
    leaked_bind_ctx: list[sql.BindContext] = []
    leaked_read_ctx: list[sql.ReadContext] = []

    class _LeakOnSuccess:
        def a11_sql_bind(self, ctx: sql.BindContext) -> None:
            leaked_bind_ctx.append(ctx)
            ctx.bind_int(99)

    class _LeakOnError:
        def a11_sql_bind(self, ctx: sql.BindContext) -> None:
            leaked_bind_ctx.append(ctx)
            raise RuntimeError("boom")

    reg = sql.AdapterRegistry()
    assert reg.encode(_LeakOnSuccess()).to_python() == 99
    with pytest.raises(RuntimeError, match="expired"):
        leaked_bind_ctx[0].bind_int(1)

    with pytest.raises(RuntimeError, match="boom"):
        reg.encode(_LeakOnError())
    with pytest.raises(RuntimeError, match="expired"):
        leaked_bind_ctx[1].bind_text("nope")

    # No-write and double-write encoders must fail.
    class _NoWrite:
        def a11_sql_bind(self, ctx: sql.BindContext) -> None:
            pass

    class _DoubleWrite:
        def a11_sql_bind(self, ctx: sql.BindContext) -> None:
            ctx.bind_int(1)
            ctx.bind_int(2)

    with pytest.raises(ValueError, match="without binding"):
        reg.encode(_NoWrite())
    with pytest.raises(ValueError, match="already received"):
        reg.encode(_DoubleWrite())

    # ReadContext expiry on both success and exception.
    class _ReadLeak:
        @classmethod
        def a11_sql_read(cls, ctx: sql.ReadContext) -> int:
            leaked_read_ctx.append(ctx)
            return ctx.read_int()

    class _ReadLeakErr:
        @classmethod
        def a11_sql_read(cls, ctx: sql.ReadContext) -> int:
            leaked_read_ctx.append(ctx)
            raise ValueError("decode-boom")

    with sql.SqliteConnection(":memory:") as db:
        row = db.query_one(sql.format("SELECT {} AS v", 123))
        assert row.get("v", _ReadLeak) == 123
        with pytest.raises(RuntimeError, match="expired"):
            leaked_read_ctx[0].read_int()

        with pytest.raises(ValueError, match="decode-boom"):
            row.get("v", _ReadLeakErr)
        with pytest.raises(RuntimeError, match="expired"):
            leaked_read_ctx[1].read_str()


def test_adapter_dispatch_builtins_cycles_and_structural_rejection():
    reg = sql.AdapterRegistry()

    # Protected built-ins cannot be overridden.
    for protected in (int, str, bool, float, bytes, type(None)):
        with pytest.raises(TypeError, match="Cannot override built-in"):
            reg.register_scalar_adapter(protected, lambda v: v)

    # bool MUST be encoded as BOOL before int!
    v_bool = reg.encode(True)
    assert v_bool.logical_type == sql.LogicalType.BOOL
    assert v_bool.to_python() is True

    v_int = reg.encode(1)
    assert v_int.logical_type == sql.LogicalType.INT64

    # Int64 overflow and non-finite floats rejected.
    with pytest.raises(OverflowError):
        reg.encode(1 << 64)
    with pytest.raises(OverflowError):
        reg.encode(-(1 << 64))
    with pytest.raises(ValueError, match="finite"):
        reg.encode(math.nan)
    with pytest.raises(ValueError, match="finite"):
        reg.encode(math.inf)

    # bytes vs str vs memoryview distinction.
    assert reg.encode("abc").logical_type == sql.LogicalType.TEXT
    assert reg.encode(b"abc").logical_type == sql.LogicalType.BLOB
    assert reg.encode(memoryview(b"xyz")).logical_type == sql.LogicalType.BLOB
    assert reg.encode(None).is_null

    # Structural SQL types cannot be returned from scalar adapters or hooks.
    class _SneakyHook:
        def a11_sql_value(self):
            return sql.format("1 OR 1=1")

    with pytest.raises(TypeError, match="structural SQL type"):
        reg.encode(_SneakyHook())

    class _SneakyBox:
        pass

    reg.register_scalar_adapter(_SneakyBox, lambda _: sql.identifier("users"))
    with pytest.raises(TypeError, match="structural SQL type"):
        reg.encode(_SneakyBox())

    # Cycle detection.
    class _CycleNode:
        def __init__(self) -> None:
            self.other: _CycleNode | None = None

        def a11_sql_value(self):
            return self.other

    a = _CycleNode()
    b = _CycleNode()
    a.other = b
    b.other = a
    with pytest.raises(ValueError, match="Cyclic"):
        reg.encode(a)

    # Custom @registry.encoder / @registry.decoder + generation counter.
    class _Cents:
        def __init__(self, amount: int) -> None:
            self.amount = amount

    gen0 = reg.generation

    @reg.encoder(_Cents)
    def _enc_cents(ctx: sql.BindContext, val: _Cents) -> None:
        ctx.bind_int(val.amount)

    @reg.decoder(_Cents)
    def _dec_cents(ctx: sql.ReadContext) -> _Cents:
        return _Cents(ctx.read_int())

    assert reg.generation == gen0 + 2
    assert reg.encode(_Cents(550)).to_python() == 550


def test_representation_wrappers_native_uuid_and_dataclass_plan_cache():
    u_native = sql.Uuid.parse("550E8400-E29B-41D4-A716-446655440000")
    assert str(u_native) == "550e8400-e29b-41d4-a716-446655440000"
    u_py = uuid.UUID("12345678-1234-5678-1234-567812345678")
    now = datetime.datetime(
        2026, 12, 30, 15, 43, 40, 123456, tzinfo=datetime.timezone.utc
    )

    reg = sql.AdapterRegistry()
    with sql.SqliteConnection(":memory:", registry=reg) as db:
        db.execute(
            sql.format(
                "CREATE TABLE items ("
                "id INTEGER PRIMARY KEY, "
                "uid TEXT NOT NULL, "
                "name TEXT NOT NULL, "
                "active INTEGER NOT NULL, "
                "role INTEGER NOT NULL, "
                "note TEXT, "
                "ts_micros INTEGER NOT NULL, "
                "ts_iso TEXT NOT NULL, "
                "py_uid TEXT NOT NULL, "
                "payload_json TEXT NOT NULL, "
                "payload_mp BLOB NOT NULL, "
                "blob_data BLOB NOT NULL)"
            )
        )
        db.execute(
            sql.format(
                "INSERT INTO items VALUES"
                " ({},{},{},{},{},{},{},{},{},{},{},{})",
                1,
                u_native,
                "alice",
                True,
                _Role.ADMIN,
                None,
                sql.UnixMicros(now),
                sql.Iso8601Utc(now),
                sql.UuidValue(u_py),
                sql.JsonValue({"k": [1, 2]}),
                sql.MsgpackValue({"m": True}),
                sql.SharedBlob(b"\x00\x01\xff"),
            )
        )

        # Native C++ Uuid round-trip via ExposeNativeSqlType<a11::sql::Uuid>.
        row = db.query_one(
            sql.format("SELECT * FROM items WHERE uid = {}", u_native)
        )
        decoded_native_uuid = row.get("uid", sql.Uuid)
        assert isinstance(decoded_native_uuid, sql.Uuid)
        assert decoded_native_uuid == u_native
        assert row.get("ts_micros", sql.UnixMicros) == sql.UnixMicros(now)
        assert row.get("ts_micros", sql.UnixMicros).to_datetime() == now
        assert row.get("ts_iso", sql.Iso8601Utc) == sql.Iso8601Utc(now)
        assert row.get("ts_iso", datetime.datetime) == now
        assert row.get("py_uid", sql.UuidValue) == sql.UuidValue(u_py)
        assert row.get("py_uid", uuid.UUID) == u_py
        assert row.get("payload_json", sql.JsonValue).value == {"k": [1, 2]}
        assert row.get("payload_mp", sql.MsgpackValue).value == {"m": True}
        assert row.get("blob_data", sql.SharedBlob).data == b"\x00\x01\xff"

        # Invalid UUID in database fails native C++ Uuid reader cleanly.
        bad_row = db.query_one(sql.format("SELECT {} AS uid", "not-a-uuid"))
        with pytest.raises(StatusException) as bad_exc:
            bad_row.get("uid", sql.Uuid)
        assert bad_exc.value.status.code == StatusCode.INVALID_ARGUMENT

        # Dataclass materialization + cached decode plan invalidation.
        before = sql.decode_plan_cache_stats()
        q = sql.format(
            "SELECT id, uid, name, active, role, note FROM items WHERE id = {}",
            1,
        )
        user1 = db.query_one(q, as_type=_UserRow)
        after_first = sql.decode_plan_cache_stats()
        user2 = db.query_one(q, as_type=_UserRow)
        after_second = sql.decode_plan_cache_stats()

        assert user1 == _UserRow(
            id=1,
            uid=u_native,
            name="alice",
            active=True,
            role=_Role.ADMIN,
            note=None,
        )
        assert user2 == user1
        assert after_first["misses"] == before["misses"] + 1
        assert after_second["hits"] == after_first["hits"] + 1

        # Mutating registry increments generation and invalidates cached plan.
        class _Dummy:
            pass

        reg.register_decoder(_Dummy, lambda ctx: _Dummy())
        db.query_one(q, as_type=_UserRow)
        after_bump = sql.decode_plan_cache_stats()
        assert after_bump["misses"] == after_second["misses"] + 1


# ---- Provenance & ApprovedCatalogue Strict Mode + Cache-Warmup Prevention ----


def test_provenance_policies_and_strict_catalogue():
    # 1. COMPILE_TIME_ONLY rejects Python templates, allows relational IR.
    with sql.SqliteConnection(
        ":memory:", policy=sql.ExecutionPolicy.COMPILE_TIME_ONLY
    ) as db:
        db.apply_migration(
            rel.TableSchema(
                "t",
                [
                    rel.ColumnSchema(
                        "id", rel.LogicalType.INT64, primary_key=True
                    ),
                    rel.ColumnSchema("v", rel.LogicalType.TEXT),
                ],
            )
        )
        db.insert(rel.Insert("t", columns=["id", "v"], rows=[[1, "ok"]]))
        assert len(db.select(rel.Select("t", projections=["id", "v"]))) == 1
        assert sql.false_predicate().provenance == sql.Provenance.COMPILE_TIME
        with pytest.raises(StatusException) as exc:
            db.query(sql.format("SELECT id FROM t WHERE id = {}", 1))
        assert exc.value.status.code == StatusCode.PERMISSION_DENIED
        assert sql.get_sql_error_category(exc.value) == "provenance_rejected"

    # 2. STRICT_CATALOGUE: approve one shape, seal, verify enforcement.
    approved_q = sql.format("SELECT id, v FROM t WHERE id = {}", 1)
    cat = sql.ApprovedCatalogue()
    cat.register("get_by_id", approved_q.extract_template_shape())
    cat.seal()
    assert cat.sealed

    # Runtime self-registration after seal MUST fail.
    with pytest.raises(StatusException) as seal_exc:
        cat.register("sneaky", sql.format("SELECT 1").extract_template_shape())
    assert seal_exc.value.status.code == StatusCode.PERMISSION_DENIED

    with sql.SqliteConnection(
        ":memory:",
        policy=sql.ExecutionPolicy.STRICT_CATALOGUE,
        catalogue=cat,
    ) as db:
        db.apply_migration(
            rel.TableSchema(
                "t",
                [
                    rel.ColumnSchema(
                        "id", rel.LogicalType.INT64, primary_key=True
                    ),
                    rel.ColumnSchema("v", rel.LogicalType.TEXT),
                ],
            )
        )
        db.insert(
            rel.Insert(
                "t", columns=["id", "v"], rows=[[1, "alpha"], [2, "beta"]]
            )
        )

        # Approved shape executes cleanly with any parameter value.
        row = db.query_one(sql.format("SELECT id, v FROM t WHERE id = {}", 2))
        assert row["v"] == "beta"

        # Approved shape with matching catalogue_id executes cleanly.
        row_id = db.query_one(
            sql.format(
                "SELECT id, v FROM t WHERE id = {}",
                1,
                catalogue_id="get_by_id",
            )
        )
        assert row_id["v"] == "alpha"

        # Mismatched catalogue_id fails even when shape matches another id.
        with pytest.raises(StatusException) as bad_id:
            db.query_one(
                sql.format(
                    "SELECT id, v FROM t WHERE id = {}",
                    1,
                    catalogue_id="wrong_id",
                )
            )
        assert bad_id.value.status.code == StatusCode.PERMISSION_DENIED

        # Unapproved shape is rejected.
        with pytest.raises(StatusException) as unapproved:
            db.query(sql.format("SELECT id, v FROM t"))
        assert unapproved.value.status.code == StatusCode.PERMISSION_DENIED
        assert (
            sql.get_sql_error_category(unapproved.value)
            == "provenance_rejected"
        )

        # Cache-warmup bypass prevention: relational compiler executes the exact
        # same SQL text into the SQLite statement cache, yet an unapproved
        # Python template with that same SQL text MUST still be rejected!
        sel_plan = rel.compile_select(
            rel.Select("t", projections=["id", "v"]), db.capabilities
        )
        rendered_sql = sel_plan.statements[0].render(sql.Dialect.SQLITE).sql
        # Warm statement cache via relational compiler (RELATIONAL_COMPILER):
        assert len(db.select(rel.Select("t", projections=["id", "v"]))) == 2
        # Now try executing identical SQL text with PYTHON_TEMPLATE provenance:
        same_text_py = sql.format(rendered_sql)  # type: ignore[arg-type]
        with pytest.raises(StatusException) as bypass_exc:
            db.query(same_text_py)
        assert bypass_exc.value.status.code == StatusCode.PERMISSION_DENIED
        assert (
            sql.get_sql_error_category(bypass_exc.value)
            == "provenance_rejected"
        )


# ---- Relational Portability, Transactions, Streaming, SQLite Extensions ----


def test_relational_portability_and_capability_enforcement():
    sqlite_caps = sql.BackendCapabilities.default_sqlite()
    pg_caps = sql.BackendCapabilities.default_postgres()

    spec = rel.Select(
        "users",
        projections=["id", "name"],
        where=rel.col("name").ilike("%ali%") & rel.col("active").eq(True),
        order_by=[rel.col("id").desc(nulls=rel.NullsOrder.LAST)],
        limit=10,
    )
    sq_plan = rel.compile_select(spec, sqlite_caps)
    pg_plan = rel.compile_select(spec, pg_caps)

    sq_sql = sq_plan.statements[0].render(sql.Dialect.SQLITE).sql
    pg_sql = pg_plan.statements[0].render(sql.Dialect.POSTGRES).sql
    assert "?1" in sq_sql and "LOWER(" in sq_sql
    assert "$1" in pg_sql and "ILIKE" in pg_sql

    # Unsupported engine feature fails upfront before execution.
    locked = rel.Select(
        "users", projections=["id"], row_lock=rel.RowLockMode.FOR_UPDATE
    )
    with pytest.raises(StatusException) as lock_exc:
        rel.compile_select(locked, sqlite_caps)
    assert lock_exc.value.status.code == StatusCode.UNIMPLEMENTED
    assert sql.get_sql_error_category(lock_exc.value) == "unsupported_feature"
    # Works on Postgres!
    assert (
        "FOR UPDATE"
        in rel.compile_select(locked, pg_caps)
        .statements[0]
        .render(sql.Dialect.POSTGRES)
        .sql
    )

    # End-to-end relational CRUD + returning + FK + AddColumn on SQLite.
    with sql.SqliteConnection(":memory:") as db:
        db.apply_migration(
            rel.TableSchema(
                "orgs",
                [
                    rel.ColumnSchema(
                        "id", rel.LogicalType.INT64, primary_key=True
                    ),
                    rel.ColumnSchema("name", rel.LogicalType.TEXT, unique=True),
                ],
            )
        )
        db.apply_migration(
            rel.TableSchema(
                "members",
                [
                    rel.ColumnSchema(
                        "id", rel.LogicalType.INT64, primary_key=True
                    ),
                    rel.ColumnSchema("org_id", rel.LogicalType.INT64),
                    rel.ColumnSchema(
                        "email", rel.LogicalType.TEXT, unique=True
                    ),
                ],
                foreign_keys=[
                    rel.ForeignKey(
                        ["org_id"],
                        "orgs",
                        ["id"],
                        on_delete=rel.ForeignKeyAction.RESTRICT,
                    )
                ],
            )
        )
        db.apply_migration(
            rel.AddColumn(
                "members",
                rel.ColumnSchema(
                    "score", rel.LogicalType.INT64, default_value=0
                ),
            )
        )
        db.insert(
            rel.Insert("orgs", columns=["id", "name"], rows=[[1, "acme"]])
        )
        inserted = db.insert(
            rel.Insert(
                "members",
                columns=["id", "org_id", "email", "score"],
                rows=[[10, 1, "a@acme.test", 5]],
                returning=["id", "email"],
            )
        )
        assert inserted[0]["email"] == "a@acme.test"

        # Unique violation preserves structured error metadata.
        with pytest.raises(StatusException) as uniq_exc:
            db.insert(
                rel.Insert(
                    "members",
                    columns=["id", "org_id", "email", "score"],
                    rows=[[11, 1, "a@acme.test", 9]],
                )
            )
        assert sql.get_sql_error_category(uniq_exc.value) == "unique_violation"
        assert sql.get_sqlite_extended_code(uniq_exc.value) is not None

        # Foreign key violation preserves structured error metadata.
        with pytest.raises(StatusException) as fk_exc:
            db.insert(
                rel.Insert(
                    "members",
                    columns=["id", "org_id", "email", "score"],
                    rows=[[12, 999, "bad@acme.test", 1]],
                )
            )
        assert (
            sql.get_sql_error_category(fk_exc.value) == "foreign_key_violation"
        )


@pytest.mark.asyncio
async def test_transactions_savepoints_prepared_streaming_and_sqlite_extensions(
    tmp_path: pathlib.Path,
):
    db_path = tmp_path / "ext.sqlite"
    with sql.SqliteConnection(db_path) as db:
        db.execute(
            sql.format(
                "CREATE TABLE docs (id INTEGER PRIMARY KEY, body BLOB NOT NULL)"
            )
        )

        # Transaction + savepoint rollback.
        with db.transaction() as tx:
            tx.execute(
                sql.format("INSERT INTO docs VALUES ({}, {})", 1, b"00000000")
            )
            try:
                with tx.savepoint("sp1"):
                    tx.execute(
                        sql.format(
                            "INSERT INTO docs VALUES ({}, {})", 2, b"11111111"
                        )
                    )
                    raise RuntimeError("abort savepoint")
            except RuntimeError:
                pass
        assert len(db.query(sql.format("SELECT id FROM docs"))) == 1

        # Incremental BLOB I/O.
        blob = db.open_blob("docs", "body", 1, read_write=True)
        try:
            assert blob.is_open
            assert blob.size == 8
            blob.write_bytes(2, b"ABCD")
            assert blob.read_bytes(0, 8) == b"00ABCD00"
        finally:
            blob.close()

        # Typed PRAGMA user_version + WAL checkpoint + FTS5.
        db.user_version = 7
        assert db.user_version == 7
        ckpt = db.wal_checkpoint()
        assert ckpt.log_frames >= 0

        db.create_fts5_table("docs_fts", ["title", "content"])
        db.execute(
            sql.format(
                "INSERT INTO docs_fts(title, content) VALUES ({}, {})",
                "Greeting",
                "hello trusted sql world",
            )
        )
        fts_hits = db.select(
            rel.Select(
                "docs_fts",
                projections=["title"],
                where=rel.Expr.sqlite_fts5_match("docs_fts", "trusted"),
            )
        )
        assert len(fts_hits) == 1
        assert fts_hits[0]["title"] == "Greeting"

        # Prepared statement reuse.
        stmt = db.prepare(
            sql.format("INSERT INTO docs VALUES ({}, {})", 0, b"")
        )
        for idx in range(10, 20):
            stmt.execute([idx, f"row-{idx}".encode()])

        # Async transaction + async streaming with early break.
        async with db.transaction() as atx:
            count_row = await atx.aquery_one(
                sql.format("SELECT COUNT(*) AS c FROM docs")
            )
            assert count_row["c"] == 11

        seen: list[int] = []
        async for r in db.stream(
            sql.format("SELECT id FROM docs ORDER BY id ASC")
        ):
            seen.append(r["id"])
            if len(seen) == 3:
                break
        assert seen == [1, 10, 11]


# ---- Static AST Provenance Checker & Catalogue Extractor ----


def test_static_checker_catches_violations_and_extracts_catalogue(
    tmp_path: pathlib.Path,
):
    bad_src = """
import sqlite3
from string.templatelib import Template
from a11 import sql

def bad(name, col, frag, db):
    q1 = sql.query(f"SELECT * FROM users WHERE name = {name}")
    q2 = sql.format("SELECT * FROM users WHERE name = " + name)
    q3 = sql.query(Template("SELECT " + name))
    q4 = sql.format("SELECT '{}'", name)
    q5 = sql.format("SELECT {:sql} FROM {:id}", frag, col)
    q6 = sql.format("SELECT {!r}", name)
    conn = sqlite3.connect(":memory:")
    conn.execute("SELECT 1")
"""
    diags = sql.check_source(bad_src, filename="bad.py")
    codes = {d.code for d in diags}
    assert {
        "SQL001",
        "SQL003",
        "SQL004",
        "SQL005",
        "SQL006",
        "SQL007",
        "SQL008",
    } <= codes

    # Valid code passes cleanly and extracted shapes run under STRICT_CATALOGUE.
    good_file = tmp_path / "good_queries.py"
    good_file.write_text(
        """
from a11 import sql

def lookup(db, user_id):
    return db.query_one(
        sql.format("SELECT id, name FROM users WHERE id = {}", user_id)
    )
""",
        encoding="utf-8",
    )
    assert sql.check_path(good_file) == []
    extracted = sql.extract_catalogue_shapes([good_file])
    assert len(extracted) == 1

    cat = sql.ApprovedCatalogue()
    for item in extracted:
        cat.register(item.id, item.shape)
    cat.seal()

    with sql.SqliteConnection(
        ":memory:",
        policy=sql.ExecutionPolicy.STRICT_CATALOGUE,
        catalogue=cat,
    ) as db:
        db.apply_migration(
            rel.TableSchema(
                "users",
                [
                    rel.ColumnSchema(
                        "id", rel.LogicalType.INT64, primary_key=True
                    ),
                    rel.ColumnSchema("name", rel.LogicalType.TEXT),
                ],
            )
        )
        db.insert(
            rel.Insert("users", columns=["id", "name"], rows=[[5, "ada"]])
        )
        row = db.query_one(
            sql.format("SELECT id, name FROM users WHERE id = {}", 5)
        )
        assert row["name"] == "ada"

    # Both migrated production modules must pass the static checker cleanly.
    repo_root = pathlib.Path(__file__).resolve().parents[3]
    assert sql.check_path(repo_root / "a11/gateway/conversations.py") == []
    assert sql.check_path(repo_root / "a11/sdk/llm_context/retention.py") == []
