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

"""Live SQLite + PostgreSQL parity, PG extensions, and C++<->Python tests."""

from __future__ import annotations

import dataclasses
import os
import pathlib
import subprocess
import uuid
from typing import Any

import pytest

from a11 import sql
from a11.sql import relational as rel
from a11.status import StatusCode, StatusException


class _CustomBadge:
    """Custom Python domain scalar encoded/decoded via AdapterRegistry."""

    def __init__(self, code: str) -> None:
        self.code = code

    def __eq__(self, other: object) -> bool:
        return isinstance(other, _CustomBadge) and self.code == other.code

    def __repr__(self) -> str:
        return f"_CustomBadge({self.code!r})"


@dataclasses.dataclass
class _AccountRow:
    id: int
    uid: sql.Uuid
    email: str
    score: float | None
    active: bool
    payload: bytes | None
    badge: _CustomBadge | None


@dataclasses.dataclass
class _CrossLangRow:
    id: int
    uid: sql.Uuid
    name: str
    payload: bytes
    meta: sql.JsonValue
    score: float
    active: bool


@dataclasses.dataclass
class _TagRow:
    id: int
    tags: Any


def _make_registry() -> sql.AdapterRegistry:
    reg = sql.AdapterRegistry()

    @reg.encoder(_CustomBadge)
    def _enc_badge(ctx: sql.BindContext, value: _CustomBadge) -> None:
        ctx.bind_text(f"badge:{value.code}")

    @reg.decoder(_CustomBadge)
    def _dec_badge(ctx: sql.ReadContext) -> _CustomBadge:
        raw = ctx.read_str()
        if not raw.startswith("badge:"):
            raise ValueError(f"Invalid badge encoding: {raw!r}")
        return _CustomBadge(raw[len("badge:") :])

    return reg


def _postgres_env_config() -> dict[str, Any] | None:
    host = os.environ.get("A11_TEST_POSTGRES_HOST")
    port = os.environ.get("A11_TEST_POSTGRES_PORT")
    if not host and not port:
        return None
    return {
        "host": host or "127.0.0.1",
        "port": int(port or "5432"),
        "user": os.environ.get("A11_TEST_POSTGRES_USER", "a11test"),
        "password": os.environ.get("A11_TEST_POSTGRES_PASSWORD", "a11testpass"),
        "database": os.environ.get("A11_TEST_POSTGRES_DB", "a11test"),
        "ssl_mode": "disable",
        "pool_size": 4,
        "connect_timeout_ms": 5000,
        "io_timeout_ms": 10000,
    }


def _require_postgres_config() -> dict[str, Any]:
    cfg = _postgres_env_config()
    if cfg is None:
        if os.environ.get("A11_TEST_POSTGRES_REQUIRED") == "1":
            pytest.fail(
                "A11_TEST_POSTGRES_REQUIRED=1 but A11_TEST_POSTGRES_HOST/PORT "
                "not set"
            )
        pytest.skip(
            "Set A11_TEST_POSTGRES_HOST/PORT to run live PostgreSQL tests"
        )
    assert sql.PgCopyFormat is not None
    assert sql.PgTextArray is not None
    return cfg


def _open_backend(backend: str, registry: sql.AdapterRegistry):
    if backend == "sqlite":
        return sql.SqliteConnection(":memory:", registry=registry)
    cfg = _require_postgres_config()
    opts = sql.PostgresOptions(**cfg)
    pool = sql.PostgresPool(opts, registry=registry)
    pool.ping()
    return pool


def _find_cross_lang_helper() -> pathlib.Path:
    repo_root = pathlib.Path(__file__).resolve().parents[3]
    candidates = [
        repo_root
        / "cmake-build-debug"
        / "cpp"
        / "tests"
        / "a11_sql_cross_lang_helper",
        repo_root
        / "cmake-build-release"
        / "cpp"
        / "tests"
        / "a11_sql_cross_lang_helper",
        repo_root / "cmake-build-debug" / "tests" / "a11_sql_cross_lang_helper",
        repo_root
        / "cmake-build-release"
        / "tests"
        / "a11_sql_cross_lang_helper",
    ]
    for cand in candidates:
        if cand.is_file():
            return cand
    pytest.fail(
        "Missing native C++ helper binary a11_sql_cross_lang_helper; "
        f"checked {[str(c) for c in candidates]}"
    )


# ============================================================================
# 1. Shared SQLite + PostgreSQL parity suite (ONE body, ZERO dialect branches)
# ============================================================================


@pytest.mark.asyncio
@pytest.mark.parametrize("backend", ["sqlite", "postgres"])
async def test_shared_python_sql_parity(backend: str):
    reg = _make_registry()
    suffix = uuid.uuid4().hex[:8]
    accounts_tbl = f"py_parity_accounts_{suffix}"
    items_tbl = f"py_parity_items_{suffix}"
    accounts_id = sql.identifier(accounts_tbl)
    items_id = sql.identifier(items_tbl)

    with _open_backend(backend, reg) as db:
        try:
            # 1. Portable schema provisioning via apply_migration.
            db.apply_migration(rel.DropTable(items_tbl, if_exists=True))
            db.apply_migration(rel.DropTable(accounts_tbl, if_exists=True))
            db.apply_migration(
                rel.TableSchema(
                    accounts_tbl,
                    [
                        rel.ColumnSchema(
                            "id", rel.LogicalType.INT64, primary_key=True
                        ),
                        rel.ColumnSchema("uid", rel.LogicalType.UUID),
                        rel.ColumnSchema(
                            "email", rel.LogicalType.TEXT, unique=True
                        ),
                        rel.ColumnSchema(
                            "score", rel.LogicalType.DOUBLE, nullable=True
                        ),
                        rel.ColumnSchema("active", rel.LogicalType.BOOL),
                        rel.ColumnSchema(
                            "payload", rel.LogicalType.BLOB, nullable=True
                        ),
                        rel.ColumnSchema(
                            "badge", rel.LogicalType.TEXT, nullable=True
                        ),
                    ],
                )
            )
            db.apply_migration(
                rel.TableSchema(
                    items_tbl,
                    [
                        rel.ColumnSchema(
                            "id", rel.LogicalType.INT64, primary_key=True
                        ),
                        rel.ColumnSchema("account_id", rel.LogicalType.INT64),
                        rel.ColumnSchema("kind", rel.LogicalType.TEXT),
                        rel.ColumnSchema("amount", rel.LogicalType.INT64),
                    ],
                    foreign_keys=[
                        rel.ForeignKey(
                            ["account_id"],
                            accounts_tbl,
                            ["id"],
                            on_delete=rel.ForeignKeyAction.RESTRICT,
                        )
                    ],
                )
            )

            # 2. CRUD with sql.format, custom Python adapter, native Uuid,
            #    bytes with embedded NULs, NULL vs empty string, and dataclass
            #    row_type decoding.
            u_alice = sql.Uuid.parse("550E8400-E29B-41D4-A716-446655440000")
            u_empty = sql.Uuid.parse("660e8400-e29b-41d4-a716-446655440001")
            nul_blob = b"\x00\x01\x7f\xff\x00hello\x00"

            assert (
                db.execute(
                    sql.format(
                        "INSERT INTO {:id}"
                        " (id, uid, email, score, active, payload, badge)"
                        " VALUES ({}, {}, {}, {}, {}, {}, {})",
                        accounts_id,
                        1,
                        u_alice,
                        "alice@example.com",
                        9.5,
                        True,
                        nul_blob,
                        _CustomBadge("gold"),
                        registry=reg,
                    )
                )
                == 1
            )
            assert (
                db.execute(
                    sql.format(
                        "INSERT INTO {:id}"
                        " (id, uid, email, score, active, payload, badge)"
                        " VALUES ({}, {}, {}, {}, {}, {}, {})",
                        accounts_id,
                        2,
                        u_empty,
                        "",
                        None,
                        False,
                        None,
                        None,
                    )
                )
                == 1
            )

            rows = db.query(
                sql.format(
                    "SELECT id, uid, email, score, active, payload, badge"
                    " FROM {:id} ORDER BY id ASC",
                    accounts_id,
                ),
                row_type=_AccountRow,
            )
            assert len(rows) == 2
            assert rows[0] == _AccountRow(
                id=1,
                uid=u_alice,
                email="alice@example.com",
                score=9.5,
                active=True,
                payload=nul_blob,
                badge=_CustomBadge("gold"),
            )
            assert rows[1] == _AccountRow(
                id=2,
                uid=u_empty,
                email="",
                score=None,
                active=False,
                payload=None,
                badge=None,
            )

            # Empty string vs NULL check at the raw cell level too.
            empty_raw = db.query_one(
                sql.format(
                    "SELECT email, score, payload FROM {:id} WHERE id = {}",
                    accounts_id,
                    2,
                )
            )
            assert not empty_raw.is_null("email")
            assert empty_raw.get("email", str) == ""
            assert empty_raw.is_null("score")
            assert empty_raw.is_null("payload")

            # 3. Normalized error categories: unique & foreign key violations.
            with pytest.raises(StatusException) as uniq_exc:
                db.execute(
                    sql.format(
                        "INSERT INTO {:id}"
                        " (id, uid, email, score, active)"
                        " VALUES ({}, {}, {}, {}, {})",
                        accounts_id,
                        99,
                        u_empty,
                        "alice@example.com",
                        1.0,
                        True,
                    )
                )
            assert (
                sql.get_sql_error_category(uniq_exc.value) == "unique_violation"
            )

            with pytest.raises(StatusException) as fk_exc:
                db.execute(
                    sql.format(
                        "INSERT INTO {:id}"
                        " (id, account_id, kind, amount)"
                        " VALUES ({}, {}, {}, {})",
                        items_id,
                        500,
                        99999,
                        "orphan",
                        10,
                    )
                )
            assert (
                sql.get_sql_error_category(fk_exc.value)
                == "foreign_key_violation"
            )

            # 4. Transactions + nested savepoints + rollback + RAII rollback.
            u_bob = sql.Uuid.parse("770e8400-e29b-41d4-a716-446655440002")
            u_tmp = sql.Uuid.parse("880e8400-e29b-41d4-a716-446655440003")
            with db.transaction() as tx:
                tx.execute(
                    sql.format(
                        "INSERT INTO {:id}"
                        " (id, uid, email, score, active)"
                        " VALUES ({}, {}, {}, {}, {})",
                        accounts_id,
                        3,
                        u_bob,
                        "bob@example.com",
                        7.0,
                        True,
                    )
                )
                with tx.savepoint("sp_outer"):
                    tx.execute(
                        sql.format(
                            "INSERT INTO {:id}"
                            " (id, uid, email, score, active)"
                            " VALUES ({}, {}, {}, {}, {})",
                            accounts_id,
                            4,
                            u_tmp,
                            "outer@example.com",
                            2.0,
                            False,
                        )
                    )
                    with pytest.raises(RuntimeError, match="inner-abort"):
                        with tx.savepoint("sp_inner"):
                            tx.execute(
                                sql.format(
                                    "INSERT INTO {:id}"
                                    " (id, uid, email, score, active)"
                                    " VALUES ({}, {}, {}, {}, {})",
                                    accounts_id,
                                    5,
                                    u_tmp,
                                    "inner@example.com",
                                    3.0,
                                    False,
                                )
                            )
                            raise RuntimeError("inner-abort")
                # Also verify explicit rollback inside RAII transaction context.
            with pytest.raises(RuntimeError, match="tx-abort"):
                with db.transaction() as tx2:
                    tx2.execute(
                        sql.format(
                            "INSERT INTO {:id}"
                            " (id, uid, email, score, active)"
                            " VALUES ({}, {}, {}, {}, {})",
                            accounts_id,
                            6,
                            u_tmp,
                            "aborted@example.com",
                            0.0,
                            False,
                        )
                    )
                    raise RuntimeError("tx-abort")

            ids_after_tx = [
                r.get("id", int)
                for r in db.query(
                    sql.format(
                        "SELECT id FROM {:id} ORDER BY id ASC", accounts_id
                    )
                )
            ]
            assert ids_after_tx == [1, 2, 3, 4]

            # 5. Streaming stream() / astream() with early break leaves
            #    connection clean & reusable.
            seen: list[int] = []
            async for r in db.stream(
                sql.format("SELECT id FROM {:id} ORDER BY id ASC", accounts_id)
            ):
                seen.append(r.get("id", int))
                if len(seen) == 2:
                    break
            assert seen == [1, 2]

            seen_sync: list[int] = []
            for r in db.stream_sync(
                sql.format("SELECT id FROM {:id} ORDER BY id ASC", accounts_id)
            ):
                seen_sync.append(r.get("id", int))
                if len(seen_sync) == 1:
                    break
            assert seen_sync == [1]

            # Connection remains completely healthy right after early breaks.
            assert (
                db.query_one(
                    sql.format("SELECT COUNT(*) AS c FROM {:id}", accounts_id)
                ).get("c", int)
                == 4
            )

            # 6. Portable relational Insert upsert RETURNING + Select
            #    (JOIN + GROUP BY + ORDER BY NULLS LAST + LIMIT).
            upserted = db.insert(
                rel.Insert(
                    accounts_tbl,
                    columns=["id", "uid", "email", "score", "active"],
                    rows=[[3, u_bob, "bob@example.com", 8.5, True]],
                    on_conflict=rel.ConflictAction.DO_UPDATE,
                    conflict_columns=["id"],
                    update_columns=["score"],
                    returning=["id", "score"],
                )
            )
            assert len(upserted) == 1
            assert upserted[0].get("id", int) == 3
            assert upserted[0].get("score", float) == pytest.approx(8.5)

            db.insert(
                rel.Insert(
                    items_tbl,
                    columns=["id", "account_id", "kind", "amount"],
                    rows=[
                        [10, 1, "book", 20],
                        [11, 1, "book", 30],
                        [12, 2, "pen", 15],
                    ],
                )
            )

            agg = db.select(
                rel.Select(
                    accounts_tbl,
                    alias="a",
                    projections=[
                        rel.col("id", "a").alias("account_id"),
                        rel.col("score", "a").alias("score"),
                        rel.Expr.sum(rel.col("amount", "i")).alias("total"),
                    ],
                    joins=[
                        rel.JoinClause(
                            rel.JoinKind.LEFT,
                            items_tbl,
                            alias="i",
                            on=rel.col("account_id", "i").eq(
                                rel.col("id", "a")
                            ),
                        )
                    ],
                    group_by=[rel.col("id", "a"), rel.col("score", "a")],
                    order_by=[
                        rel.col("score", "a").desc(nulls=rel.NullsOrder.LAST),
                        rel.col("id", "a").asc(),
                    ],
                    limit=3,
                )
            )
            assert len(agg) == 3
            # Ordered by score DESC NULLS LAST:
            # id=1 (9.5, total=50), id=3 (8.5, NULL), id=4 (2.0, NULL)
            assert agg[0].get("account_id", int) == 1
            assert agg[0].get("total", int) == 50
            assert agg[1].get("account_id", int) == 3
            assert agg[1].is_null("total")
            assert agg[2].get("account_id", int) == 4

            # 7. Async aquery / aexecute / atransaction.
            async with db.atransaction() as atx:
                affected = await atx.aexecute(
                    sql.format(
                        "UPDATE {:id} SET score = {} WHERE id = {}",
                        accounts_id,
                        10.0,
                        4,
                    )
                )
                assert affected == 1
                check_row = await atx.aquery_one(
                    sql.format(
                        "SELECT score FROM {:id} WHERE id = {}",
                        accounts_id,
                        4,
                    )
                )
                assert check_row.get("score", float) == pytest.approx(10.0)

            after_async = await db.aquery_one(
                sql.format(
                    "SELECT id, uid, email, score, active, payload, badge"
                    " FROM {:id} WHERE id = {}",
                    accounts_id,
                    1,
                ),
                row_type=_AccountRow,
            )
            assert after_async.email == "alice@example.com"
        finally:
            db.apply_migration(rel.DropTable(items_tbl, if_exists=True))
            db.apply_migration(rel.DropTable(accounts_tbl, if_exists=True))


# ============================================================================
# 2. PostgreSQL-only extension tests
# ============================================================================


def test_postgres_extensions_and_dialect_guards():
    cfg = _require_postgres_config()
    suffix = uuid.uuid4().hex[:8]
    ext_tbl = f"py_pg_ext_{suffix}"
    copy_tbl = f"py_pg_copy_{suffix}"
    ext_id = sql.identifier(ext_tbl)
    copy_id = sql.identifier(copy_tbl)

    with sql.PostgresPool(**cfg) as pool:
        pool.ping()
        pool.prewarm(2)
        try:
            pool.execute(sql.format("DROP TABLE IF EXISTS {:id}", ext_id))
            pool.execute(sql.format("DROP TABLE IF EXISTS {:id}", copy_id))
            pool.execute(
                sql.format(
                    "CREATE TABLE {:id} ("
                    "id BIGINT PRIMARY KEY, "
                    "tags TEXT[] NOT NULL, "
                    "doc JSONB NOT NULL, "
                    "label TEXT NOT NULL)",
                    ext_id,
                )
            )
            pool.execute(
                sql.format(
                    "CREATE TABLE {:id} (id BIGINT, name TEXT)",
                    copy_id,
                )
            )

            # 1. PgTextArray round-trip (special chars + to_sql_value).
            arr = sql.PgTextArray(
                ["alpha", "beta,gamma", 'quote"here', "back\\slash", ""]
            )
            assert len(arr) == 5
            assert arr.to_sql_value().is_null is False

            pool.execute(
                sql.format(
                    "INSERT INTO {:id} (id, tags, doc, label)"
                    " VALUES ({}, {}, {}, {})",
                    ext_id,
                    1,
                    arr,
                    sql.JsonValue({"role": "admin", "flags": ["a", "b"]}),
                    "hello-world",
                )
            )
            row = pool.query_one(
                sql.format(
                    "SELECT id, tags FROM {:id} WHERE id = {}", ext_id, 1
                )
            )
            decoded = row.get("tags", sql.PgTextArray)
            assert decoded == arr
            assert decoded.elements == arr.elements

            # 2. Expr.pg_jsonb_contains on live PostgreSQL.
            hits = pool.select(
                rel.Select(
                    ext_tbl,
                    projections=["id", "label"],
                    where=rel.Expr.pg_jsonb_contains("doc", '{"role":"admin"}'),
                )
            )
            assert len(hits) == 1
            assert hits[0].get("id", int) == 1
            assert hits[0].get("label", str) == "hello-world"

            # 3. Open Expr.extension(...) custom trusted fragment.
            custom_pred = rel.Expr.extension(
                "pg.starts_with",
                sql.format("starts_with(label, {})", "hello"),
                required_dialect=sql.Dialect.POSTGRES,
            )
            ext_hits = pool.select(
                rel.Select(
                    ext_tbl,
                    projections=["id"],
                    where=custom_pred,
                )
            )
            assert [r.get("id", int) for r in ext_hits] == [1]

            # 4. Reject SQLite-only Expr.sqlite_fts5_match upfront!
            with pytest.raises(StatusException) as fts_exc:
                pool.select(
                    rel.Select(
                        ext_tbl,
                        projections=["id"],
                        where=rel.Expr.sqlite_fts5_match(ext_tbl, "hello"),
                    )
                )
            assert fts_exc.value.status.code == StatusCode.UNIMPLEMENTED
            assert "requires dialect sqlite" in str(fts_exc.value)

            # 5. PostgresExtension: AdvisoryXactLock + CopyFromStdin CSV.
            with pool.transaction() as tx:
                ext = tx.extension
                assert ext.try_advisory_xact_lock(4242424242) is True
                ext.advisory_xact_lock(4242424243)
                copied = ext.copy_from_stdin(
                    copy_tbl,
                    ["id", "name"],
                    "10,alice\n20,bob\n30,carol\n",
                    format=sql.PgCopyFormat.CSV,
                )
                assert copied == 3
                cnt = tx.query_one(
                    sql.format("SELECT COUNT(*) AS c FROM {:id}", copy_id)
                ).get("c", int)
                assert cnt == 3

            # Session-level advisory lock / unlock through pool.extension.
            assert pool.extension.try_advisory_lock(5151515151) is True
            assert pool.extension.advisory_unlock(5151515151) is True
        finally:
            pool.execute(sql.format("DROP TABLE IF EXISTS {:id}", copy_id))
            pool.execute(sql.format("DROP TABLE IF EXISTS {:id}", ext_id))


# ============================================================================
# 3. Cross-language C++ <-> Python round-trip tests (SQLite AND PostgreSQL)
# ============================================================================


@pytest.mark.parametrize("backend", ["sqlite", "postgres"])
def test_cross_language_cpp_python_round_trip(
    backend: str, tmp_path: pathlib.Path
):
    helper = _find_cross_lang_helper()
    suffix = uuid.uuid4().hex[:8]
    table_name = f"cross_lang_{backend}_{suffix}"
    table_id = sql.identifier(table_name)

    if backend == "sqlite":
        db_file = tmp_path / f"{table_name}.sqlite"
        driver_args = ["--driver=sqlite", f"--path={db_file}"]
        open_py = lambda: sql.SqliteConnection(db_file)  # noqa: E731
    else:
        cfg = _require_postgres_config()
        driver_args = [
            "--driver=postgres",
            f"--host={cfg['host']}",
            f"--port={cfg['port']}",
            f"--user={cfg['user']}",
            f"--password={cfg['password']}",
            f"--db={cfg['database']}",
        ]
        open_py = lambda: sql.PostgresPool(**cfg)  # noqa: E731

    try:
        # Direction 1: C++ writes row 101 -> Python reads & validates bytes.
        res_write = subprocess.run(
            [
                str(helper),
                *driver_args,
                "--mode=write",
                f"--table={table_name}",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        assert res_write.returncode == 0, (
            "C++ write failed:\n"
            f"stdout={res_write.stdout}\nstderr={res_write.stderr}"
        )

        with open_py() as db:
            row_cpp = db.query_one(
                sql.format(
                    "SELECT id, uid, name, payload, meta, score, active"
                    " FROM {:id} WHERE id = {}",
                    table_id,
                    101,
                ),
                row_type=_CrossLangRow,
            )
            assert row_cpp == _CrossLangRow(
                id=101,
                uid=sql.Uuid.parse("11111111-2222-4333-8444-555555555555"),
                name="from-cpp-αβγ",
                payload=b"\x00\x01cpp\x00\xff\x7f\x00",
                meta=sql.JsonValue({"origin": "cpp", "count": 42, "ok": True}),
                score=3.25,
                active=True,
            )

            # Direction 2: Python writes row 202 -> C++ verifies, mutates 202,
            # and inserts 303.
            py_uid = sql.Uuid.parse("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee")
            py_blob = b"\x00py\x00\x02\xfe\x80\x00end"
            py_meta = sql.JsonValue(
                {
                    "origin": "python",
                    "items": [1, 2, 3],
                    "nested": {"k": "v"},
                }
            )
            assert (
                db.execute(
                    sql.format(
                        "INSERT INTO {:id}"
                        " (id, uid, name, payload, meta, score, active)"
                        " VALUES ({}, {}, {}, {}, {}, {}, {})",
                        table_id,
                        202,
                        py_uid,
                        "from-py-δϵζ",
                        py_blob,
                        py_meta,
                        7.5,
                        False,
                    )
                )
                == 1
            )

        res_verify = subprocess.run(
            [
                str(helper),
                *driver_args,
                "--mode=verify_and_mutate",
                f"--table={table_name}",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        assert res_verify.returncode == 0, (
            "C++ verify_and_mutate failed:\n"
            f"stdout={res_verify.stdout}\nstderr={res_verify.stderr}"
        )

        # Python reads back C++'s mutation of row 202 AND new C++ row 303!
        with open_py() as db:
            mutated = db.query_one(
                sql.format(
                    "SELECT id, uid, name, payload, meta, score, active"
                    " FROM {:id} WHERE id = {}",
                    table_id,
                    202,
                ),
                row_type=_CrossLangRow,
            )
            assert mutated.name == "mutated-by-cpp"
            assert mutated.payload == b"\x00mut\x00\xff"
            assert mutated.active is True
            assert mutated.uid == py_uid

            row_303 = db.query_one(
                sql.format(
                    "SELECT id, uid, name, payload, meta, score, active"
                    " FROM {:id} WHERE id = {}",
                    table_id,
                    303,
                ),
                row_type=_CrossLangRow,
            )
            assert row_303 == _CrossLangRow(
                id=303,
                uid=sql.Uuid.parse("33333333-4444-4555-8666-777777777777"),
                name="inserted-by-cpp",
                payload=b"\x00\xff\x00\xaa",
                meta=sql.JsonValue({"origin": "cpp-followup", "step": 2}),
                score=-12.5,
                active=False,
            )
    finally:
        if backend == "postgres":
            with open_py() as db:
                db.apply_migration(rel.DropTable(table_name, if_exists=True))
