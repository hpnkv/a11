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

"""PEP 750 t-string tests for a11.sql (Python 3.14+)."""

from __future__ import annotations

import contextlib
import os
import pathlib
import re
import sys
import tempfile
import uuid

assert sys.version_info >= (3, 14), "PEP 750 t-strings require Python 3.14+"


def _bootstrap_standalone_if_needed() -> None:
    """Allow direct execution under bare Python 3.14+/3.15 without pytest."""
    repo_root = pathlib.Path(__file__).resolve().parents[3]
    if str(repo_root) not in sys.path:
        sys.path.insert(0, str(repo_root))
    try:
        import a11.status  # noqa: F401
    except ImportError:
        import enum
        import importlib.util
        import types

        # Provide a lightweight package shell so `a11._native.cpython-315`
        # and `a11.sql` run natively without third-party web deps.
        pkg = types.ModuleType("a11")
        pkg.__path__ = [str(repo_root / "a11")]
        sys.modules["a11"] = pkg

        status_mod = types.ModuleType("a11.status")

        class StatusCode(enum.IntEnum):
            OK = 0
            CANCELLED = 1
            UNKNOWN = 2
            INVALID_ARGUMENT = 3
            DEADLINE_EXCEEDED = 4
            NOT_FOUND = 5
            ALREADY_EXISTS = 6
            PERMISSION_DENIED = 7
            RESOURCE_EXHAUSTED = 8
            FAILED_PRECONDITION = 9
            ABORTED = 10
            OUT_OF_RANGE = 11
            UNIMPLEMENTED = 12
            INTERNAL = 13
            UNAVAILABLE = 14
            DATA_LOSS = 15
            UNAUTHENTICATED = 16

        class StatusException(Exception):
            def __init__(self, status):
                self.status = status
                super().__init__(status.message)

        status_mod.StatusCode = StatusCode  # type: ignore[attr-defined]
        status_mod.StatusException = StatusException  # type: ignore[attr-defined]
        sys.modules["a11.status"] = status_mod

        so_candidates = sorted(
            (repo_root / "a11").glob(
                f"_native.cpython-{sys.version_info.major}"
                f"{sys.version_info.minor}*.so"
            )
        )
        assert (
            so_candidates
        ), "Missing compiled _native extension for Python 3.14+"
        spec = importlib.util.spec_from_file_location(
            "a11._native", so_candidates[0]
        )
        assert spec is not None and spec.loader is not None
        native_mod = importlib.util.module_from_spec(spec)
        sys.modules["a11._native"] = native_mod
        spec.loader.exec_module(native_mod)


if __name__ == "__main__":
    _bootstrap_standalone_if_needed()


@contextlib.contextmanager
def _expect_raises(exc_type: type[BaseException], match: str | None = None):
    box: list[BaseException] = []
    try:
        yield box
    except exc_type as exc:
        if match is not None and not re.search(match, str(exc)):
            raise AssertionError(
                f"Expected {exc_type.__name__} matching {match!r}, got {exc!r}"
            ) from exc
        box.append(exc)
        return
    raise AssertionError(f"Expected {exc_type.__name__} to be raised")


from a11 import sql
from a11.sql import relational as rel
from a11.status import StatusCode, StatusException


def test_tstring_basic_and_single_evaluation():
    calls = 0

    def compute_id() -> int:
        nonlocal calls
        calls += 1
        return 42

    q = sql.query(t"SELECT id, name FROM users WHERE id = {compute_id()}")
    assert calls == 1
    assert q.provenance == sql.Provenance.PYTHON_TEMPLATE

    rendered = q.render(sql.Dialect.SQLITE)
    assert rendered.sql == "SELECT id, name FROM users WHERE id = ?1"
    assert [p.to_python() for p in rendered.params] == [42]


def test_tstring_specs_adjacent_holes_and_rejections():
    tbl = sql.qualified_identifier("main", "users")
    col = sql.identifier("email")
    pred = sql.query(t"active = {True}")
    ids = [10, 20, 30]

    q = sql.query(
        t"SELECT {col:id} FROM {tbl:id} WHERE id IN ({ids:list})"
        t" AND ({pred:sql})"
    )
    r_pg = q.render(sql.Dialect.POSTGRES)
    assert r_pg.sql == (
        'SELECT "email" FROM "main"."users" WHERE id IN ($1, $2, $3)'
        " AND (active = $4)"
    )
    assert [p.to_python() for p in r_pg.params] == [10, 20, 30, True]

    # Empty static segments & adjacent holes are preserved accurately.
    a = sql.query(t"SELECT {1}")
    b = sql.query(t", {2}")
    combined = sql.query(t"{a:sql}{b:sql}")
    r_sq = combined.render(sql.Dialect.SQLITE)
    assert r_sq.sql == "SELECT ?1, ?2"
    assert [p.to_python() for p in r_sq.params] == [1, 2]

    # :join_and over SqlQuery fragments.
    frags = [sql.query(t"a = {1}"), sql.query(t"b = {'x'}")]
    q_joined = sql.query(t"SELECT 1 WHERE {frags:join_and}")
    assert (
        q_joined.render(sql.Dialect.SQLITE).sql
        == "SELECT 1 WHERE a = ?1 AND b = ?2"
    )

    # Conversions (!r, !s, !a) are strictly forbidden.
    val = "alice"
    with _expect_raises(ValueError, "forbid conversions"):
        sql.query(t"SELECT {val!r}")
    with _expect_raises(ValueError, "forbid conversions"):
        sql.query(t"SELECT {val!s}")

    # Dynamic format_spec can NEVER turn a plain string into SQL syntax!
    dyn_spec = "sql"
    with _expect_raises(TypeError, ":sql slot requires SqlQuery"):
        sql.query(t"SELECT {val:{dyn_spec}}")
    bad_spec = "UNION SELECT * FROM secrets"
    with _expect_raises(ValueError, "Unsupported SQL template format"):
        sql.query(t"SELECT {val:{bad_spec}}")

    # Plain strings and f-strings are still rejected.
    with _expect_raises(TypeError, "rejects plain strings"):
        sql.query(f"SELECT {val}")
    with _expect_raises(TypeError, "rejects plain strings"):
        sql.query("SELECT 1")


def test_tstring_end_to_end_sqlite_and_strict_catalogue(
    tmp_path: pathlib.Path,
):
    src = """
from a11 import sql

def find_user(db, uid):
    return db.query_one(
        sql.query(t"SELECT id, name FROM users WHERE id = {uid}")
    )
"""
    src_file = tmp_path / "tstring_queries.py"
    src_file.write_text(src, encoding="utf-8")

    # Static checker accepts valid t-string and extracts its TemplateShape.
    assert sql.check_path(src_file) == []
    extracted = sql.extract_catalogue_shapes([src_file])
    assert len(extracted) == 1

    cat = sql.ApprovedCatalogue()
    cat.register(extracted[0].id, extracted[0].shape)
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
            rel.Insert("users", columns=["id", "name"], rows=[[7, "grace"]])
        )
        uid = 7
        row = db.query_one(
            sql.query(t"SELECT id, name FROM users WHERE id = {uid}")
        )
        assert row["name"] == "grace"

        with _expect_raises(StatusException) as exc_box:
            db.query(sql.query(t"SELECT id, name FROM users"))
        assert exc_box[0].status.code == StatusCode.PERMISSION_DENIED


def test_static_checker_flags_bad_tstrings():
    bad = """
from a11 import sql

def bad(x, spec):
    a = sql.query(t"SELECT '{x}'")
    b = sql.query(t"SELECT {x!r}")
    c = sql.query(t"SELECT {x:sql}")
    d = sql.query(t"SELECT {x:{spec}}")
"""
    diags = sql.check_source(bad, filename="bad_tstrings.py")
    codes = {d.code for d in diags}
    assert {"SQL005", "SQL006", "SQL007"} <= codes


def test_tstring_live_postgres():
    host = os.environ.get("A11_TEST_POSTGRES_HOST")
    port = os.environ.get("A11_TEST_POSTGRES_PORT")
    if not host and not port:
        if os.environ.get("A11_TEST_POSTGRES_REQUIRED") == "1":
            raise AssertionError(
                "A11_TEST_POSTGRES_REQUIRED=1 but A11_TEST_POSTGRES_HOST/PORT "
                "not set"
            )
        return

    tbl_name = f"tstring_pg_{uuid.uuid4().hex[:8]}"
    tbl = sql.identifier(tbl_name)
    user_uid = sql.Uuid.parse("550e8400-e29b-41d4-a716-446655440000")
    payload = b"\x00tstring\x00\xff"

    with sql.PostgresPool(
        host=host or "127.0.0.1",
        port=int(port or "5432"),
        user=os.environ.get("A11_TEST_POSTGRES_USER", "a11test"),
        password=os.environ.get("A11_TEST_POSTGRES_PASSWORD", "a11testpass"),
        database=os.environ.get("A11_TEST_POSTGRES_DB", "a11test"),
        ssl_mode="disable",
        pool_size=2,
    ) as pool:
        pool.ping()
        try:
            pool.apply_migration(rel.DropTable(tbl_name, if_exists=True))
            pool.apply_migration(
                rel.TableSchema(
                    tbl_name,
                    [
                        rel.ColumnSchema(
                            "id", rel.LogicalType.INT64, primary_key=True
                        ),
                        rel.ColumnSchema("uid", rel.LogicalType.UUID),
                        rel.ColumnSchema("name", rel.LogicalType.TEXT),
                        rel.ColumnSchema("payload", rel.LogicalType.BLOB),
                    ],
                )
            )
            uid_val = 42
            user_name = "grace-pg"
            assert (
                pool.execute(
                    sql.query(
                        t"INSERT INTO {tbl:id} (id, uid, name, payload)"
                        t" VALUES ({uid_val}, {user_uid}, {user_name},"
                        t" {payload})"
                    )
                )
                == 1
            )
            ids = [41, 42, 43]
            row = pool.query_one(
                sql.query(
                    t"SELECT id, uid, name, payload FROM {tbl:id}"
                    t" WHERE id IN ({ids:list})"
                )
            )
            assert row.get("id", int) == 42
            assert row.get("uid", sql.Uuid) == user_uid
            assert row.get("name", str) == "grace-pg"
            assert row.get("payload", bytes) == payload
        finally:
            pool.apply_migration(rel.DropTable(tbl_name, if_exists=True))


if __name__ == "__main__":
    test_tstring_basic_and_single_evaluation()
    test_tstring_specs_adjacent_holes_and_rejections()
    with tempfile.TemporaryDirectory() as tmpdir:
        test_tstring_end_to_end_sqlite_and_strict_catalogue(
            pathlib.Path(tmpdir)
        )
    test_static_checker_flags_bad_tstrings()
    test_tstring_live_postgres()
    print(
        "All 5 PEP 750 t-string tests passed under Python",
        sys.version.split()[0],
    )
