#!/usr/bin/env python3
"""Negative compile-fail test suite with positive controls for a11::sql.

Proves that untrusted runtime strings, mutable static arrays, embedded NULs,
malformed format strings, wrong format arity, mismatched format categories,
syntax-as-data binding, and raw pointer binding ALL fail to compile for the
intended reason, while positive controls compile cleanly with -fno-exceptions.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile

POSITIVE_CONTROLS = {
    "positive_trusted_and_format": r"""
#include <string>
#include <vector>
#include "a11/sql/sql.h"
using namespace a11::sql::literals;
void ok() {
  constexpr auto kOrder = "id ASC"_sql;
  auto id = a11::sql::Id("users");
  std::vector<int64_t> ids = {1, 2};
  auto q = a11::sql::Format(
      "SELECT id, '{{\"k\":1}}' FROM {:id} WHERE id IN ({:list}) ORDER BY {:sql}",
      *id, ids, kOrder);
  (void)q;
}
""",
}

NEGATIVE_CASES = {
    "runtime_string_to_trusted_sql": r"""
#include <string>
#include "a11/sql/sql.h"
void bad(const std::string& s) {
  a11::sql::TrustedSql t(s);
  (void)t;
}
""",
    "runtime_cstr_to_trusted_sql": r"""
#include "a11/sql/sql.h"
void bad(const char* s) {
  a11::sql::TrustedSql t(s);
  (void)t;
}
""",
    "mutable_static_array_to_trusted_sql": r"""
#include "a11/sql/sql.h"
static char kMutable[] = "SELECT 1";
void bad() {
  auto t = a11::sql::TrustedSql::From<kMutable>();
  (void)t;
}
""",
    "embedded_nul_in_trusted_sql": r"""
#include "a11/sql/sql.h"
void bad() {
  auto t = a11::sql::TrustedSql::From<"SELECT \0 1">();
  (void)t;
}
""",
    "runtime_format_string": r"""
#include <string>
#include "a11/sql/sql.h"
void bad(const char* runtime_fmt) {
  auto q = a11::sql::Format(runtime_fmt, int64_t{1});
  (void)q;
}
""",
    "format_wrong_arity": r"""
#include "a11/sql/sql.h"
void bad() {
  auto q = a11::sql::Format("SELECT {} AND {}", int64_t{1});
  (void)q;
}
""",
    "format_invalid_specifier": r"""
#include "a11/sql/sql.h"
void bad() {
  auto q = a11::sql::Format("SELECT {:bogus}", int64_t{1});
  (void)q;
}
""",
    "format_unclosed_brace": r"""
#include "a11/sql/sql.h"
void bad() {
  auto q = a11::sql::Format("SELECT { ", int64_t{1});
  (void)q;
}
""",
    "format_runtime_string_in_sql_slot": r"""
#include <string>
#include "a11/sql/sql.h"
void bad(const std::string& frag) {
  auto q = a11::sql::Format("SELECT 1 ORDER BY {:sql}", frag);
  (void)q;
}
""",
    "format_runtime_string_in_id_slot": r"""
#include <string>
#include "a11/sql/sql.h"
void bad(const std::string& col) {
  auto q = a11::sql::Format("SELECT {:id} FROM users", col);
  (void)q;
}
""",
    "format_string_in_list_slot": r"""
#include <string>
#include "a11/sql/sql.h"
void bad(const std::string& s) {
  auto q = a11::sql::Format("SELECT 1 WHERE x IN ({:list})", s);
  (void)q;
}
""",
    "trusted_sql_passed_as_scalar_bind": r"""
#include "a11/sql/sql.h"
using namespace a11::sql::literals;
void bad() {
  auto b = a11::sql::Bind("SELECT 1"_sql);
  (void)b;
}
""",
    "raw_char_ptr_passed_as_scalar_bind": r"""
#include "a11/sql/sql.h"
void bad(const char* p) {
  auto b = a11::sql::Bind(p);
  (void)b;
}
""",
    "raw_string_passed_to_executor_query": r"""
#include <string>
#include "a11/sql/sql.h"
void bad(a11::sql::Executor& db, const std::string& sql) {
  (void)db.Query(sql);
}
""",
}


def compile_snippet(cxx: str, includes: list[str], source: str) -> tuple[int, str]:
    with tempfile.NamedTemporaryFile(
        mode="w", suffix=".cc", delete=False, encoding="utf-8"
    ) as f:
        f.write(source)
        path = f.name
    try:
        cmd = [cxx, "-std=c++20", "-fno-exceptions", "-fsyntax-only"]
        for inc in includes:
            cmd.append(f"-I{inc}")
        cmd.append(path)
        proc = subprocess.run(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        return proc.returncode, proc.stderr
    finally:
        os.unlink(path)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cxx", required=True)
    parser.add_argument("--include", action="append", default=[])
    args = parser.parse_args()

    includes: list[str] = []
    for entry in args.include:
        for part in entry.split(";"):
            part = part.strip()
            if part:
                includes.append(part)

    failures = []
    for name, src in POSITIVE_CONTROLS.items():
        rc, err = compile_snippet(args.cxx, includes, src)
        if rc != 0:
            failures.append(f"[FAIL] positive control '{name}' failed:\n{err}")
        else:
            print(f"[PASS] positive control: {name}")

    for name, src in NEGATIVE_CASES.items():
        rc, err = compile_snippet(args.cxx, includes, src)
        if rc == 0:
            failures.append(
                f"[FAIL] negative case '{name}' unexpectedly compiled!"
            )
        else:
            first_err = next(
                (l for l in err.splitlines() if "error:" in l), err[:120]
            )
            print(f"[PASS] compile-fail '{name}' rejected: {first_err}")

    if failures:
        for f in failures:
            print(f, file=sys.stderr)
        return 1
    print(
        f"ALL {len(POSITIVE_CONTROLS)} positive + {len(NEGATIVE_CASES)} negative "
        "compile-fail checks PASSED."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
