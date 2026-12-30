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

"""AST static provenance checker and catalogue extractor for Python SQL."""

from __future__ import annotations

import ast
import dataclasses
from collections.abc import Iterable, Sequence
from pathlib import Path

from a11._native import sql as _native
from a11.sql._query import _JOIN_SPECS, _parse_restricted_format

_TEMPLATE_STR_NODE = getattr(ast, "TemplateStr", None)
_INTERPOLATION_NODE = getattr(ast, "Interpolation", None)

_EXEC_METHOD_NAMES = frozenset(
    {
        "execute",
        "executemany",
        "executescript",
        "query",
        "query_one",
        "query_optional",
        "prepare",
        "stream",
        "stream_sync",
        "astream",
        "aexecute",
        "aquery",
        "aquery_one",
        "aquery_optional",
        "aprepare",
    }
)


@dataclasses.dataclass(frozen=True)
class Diagnostic:
    """One static SQL provenance violation found in Python source."""

    path: str
    line: int
    col: int
    code: str
    message: str

    def format(self) -> str:
        return (
            f"{self.path}:{self.line}:{self.col}: [{self.code}] {self.message}"
        )


@dataclasses.dataclass(frozen=True)
class ExtractedShape:
    """One statically extracted SQL template shape for ApprovedCatalogue."""

    id: str
    path: str
    line: int
    col: int
    shape: _native.TemplateShape


def _slot_kind_for_spec(spec: str) -> _native.TemplateSlotKind | None:
    if spec == "":
        return _native.TemplateSlotKind.SCALAR
    if spec == "list":
        return _native.TemplateSlotKind.LIST
    if spec == "id":
        return _native.TemplateSlotKind.IDENTIFIER
    if spec == "sql" or spec in _JOIN_SPECS:
        return _native.TemplateSlotKind.FRAGMENT
    return None


def _check_static_segments_for_quoted_holes(
    segments: Sequence[str],
) -> int | None:
    """Return hole index if any hole lands inside quotes or SQL comments."""
    state = "normal"  # normal | single | double | line_comment | block_comment
    for seg_idx, seg in enumerate(segments):
        i = 0
        n = len(seg)
        while i < n:
            ch = seg[i]
            if state == "single":
                if ch == "'":
                    if i + 1 < n and seg[i + 1] == "'":
                        i += 2
                        continue
                    state = "normal"
                i += 1
                continue
            if state == "double":
                if ch == '"':
                    if i + 1 < n and seg[i + 1] == '"':
                        i += 2
                        continue
                    state = "normal"
                i += 1
                continue
            if state == "line_comment":
                if ch == "\n":
                    state = "normal"
                i += 1
                continue
            if state == "block_comment":
                if ch == "*" and i + 1 < n and seg[i + 1] == "/":
                    state = "normal"
                    i += 2
                    continue
                i += 1
                continue
            # normal
            if ch == "-" and i + 1 < n and seg[i + 1] == "-":
                state = "line_comment"
                i += 2
                continue
            if ch == "/" and i + 1 < n and seg[i + 1] == "*":
                state = "block_comment"
                i += 2
                continue
            if ch == "'":
                state = "single"
                i += 1
                continue
            if ch == '"':
                state = "double"
                i += 1
                continue
            i += 1
        # Check hole immediately following this segment (if not trailing seg).
        if seg_idx < len(segments) - 1 and state != "normal":
            return seg_idx
    return None


def _extract_constant_str(node: ast.AST) -> str | None:
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    return None


class _SqlProvenanceVisitor(ast.NodeVisitor):
    def __init__(
        self,
        path: str,
        *,
        check_sqlite3: bool = True,
        extract_shapes: bool = False,
    ) -> None:
        self.path = path
        self.check_sqlite3 = check_sqlite3
        self.extract_shapes = extract_shapes
        self.diagnostics: list[Diagnostic] = []
        self.shapes: list[ExtractedShape] = []

        # Imported module/symbol bindings.
        self._sql_modules: set[str] = set()
        self._sql_funcs: dict[str, str] = {}  # local_name -> canonical name
        self._sqlite3_modules: set[str] = set()
        self._sqlite3_funcs: set[str] = set()
        self._template_ctors: set[str] = set()
        self._templatelib_modules: set[str] = set()

        # Simple intraprocedural variable provenance sets (scoped stack).
        self._literal_vars: list[dict[str, str]] = [{}]
        self._query_vars: list[set[str]] = [set()]
        self._id_vars: list[set[str]] = [set()]

    def _report(self, node: ast.AST, code: str, message: str) -> None:
        self.diagnostics.append(
            Diagnostic(
                path=self.path,
                line=getattr(node, "lineno", 1),
                col=getattr(node, "col_offset", 0),
                code=code,
                message=message,
            )
        )

    def _push_scope(self) -> None:
        self._literal_vars.append(dict(self._literal_vars[-1]))
        self._query_vars.append(set(self._query_vars[-1]))
        self._id_vars.append(set(self._id_vars[-1]))

    def _pop_scope(self) -> None:
        self._literal_vars.pop()
        self._query_vars.pop()
        self._id_vars.pop()

    def _is_literal_str_expr(self, node: ast.AST) -> tuple[bool, str | None]:
        const = _extract_constant_str(node)
        if const is not None:
            return True, const
        if isinstance(node, ast.Name) and node.id in self._literal_vars[-1]:
            return True, self._literal_vars[-1][node.id]
        return False, None

    def _is_trusted_query_expr(self, node: ast.AST) -> bool:
        if isinstance(node, ast.Name) and node.id in self._query_vars[-1]:
            return True
        if isinstance(node, ast.Call):
            kind = self._resolve_sql_call(node.func)
            if kind in (
                "query",
                "format",
                "compose",
                "join",
                "false_predicate",
            ):
                return True
        return False

    def _is_trusted_id_expr(self, node: ast.AST) -> bool:
        if isinstance(node, ast.Name) and node.id in self._id_vars[-1]:
            return True
        if isinstance(node, ast.Call):
            kind = self._resolve_sql_call(node.func)
            if kind in (
                "identifier",
                "qualified_identifier",
                "Identifier",
                "QualifiedIdentifier",
            ):
                return True
        return False

    def _resolve_sql_call(self, func: ast.AST) -> str | None:
        if isinstance(func, ast.Name):
            return self._sql_funcs.get(func.id)
        if isinstance(func, ast.Attribute):
            if isinstance(func.value, ast.Name):
                if func.value.id in self._sql_modules:
                    return func.attr
            # Also match `a11.sql.query(...)` when `import a11.sql` was used.
            if (
                isinstance(func.value, ast.Attribute)
                and func.value.attr == "sql"
                and isinstance(func.value.value, ast.Name)
                and func.value.value.id == "a11"
            ):
                return func.attr
        return None

    def _is_manual_template_call(self, node: ast.AST) -> bool:
        if not isinstance(node, ast.Call):
            return False
        if isinstance(node.func, ast.Name):
            return node.func.id in self._template_ctors
        if (
            isinstance(node.func, ast.Attribute)
            and node.func.attr == "Template"
        ):
            if (
                isinstance(node.func.value, ast.Name)
                and node.func.value.id in self._templatelib_modules
            ):
                return True
            if (
                isinstance(node.func.value, ast.Attribute)
                and node.func.value.attr == "templatelib"
            ):
                return True
        return False

    def _is_string_concat_or_format(self, node: ast.AST) -> bool:
        if isinstance(node, ast.JoinedStr):
            return True
        if isinstance(node, ast.BinOp) and isinstance(
            node.op, (ast.Add, ast.Mod)
        ):
            return True
        if (
            isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute)
            and node.func.attr == "format"
            and _extract_constant_str(node.func.value) is not None
        ):
            return True
        return False

    def visit_Import(self, node: ast.Import) -> None:
        for alias in node.names:
            asname = alias.asname or alias.name
            if alias.name == "a11.sql":
                if alias.asname:
                    self._sql_modules.add(alias.asname)
            elif alias.name == "sqlite3":
                self._sqlite3_modules.add(asname)
                if self.check_sqlite3:
                    self._report(
                        node,
                        "SQL008",
                        "Direct 'import sqlite3' bypasses a11.sql trusted "
                        "provenance; use a11.sql.SqliteConnection",
                    )
            elif alias.name == "string.templatelib":
                if alias.asname:
                    self._templatelib_modules.add(alias.asname)
        self.generic_visit(node)

    def visit_ImportFrom(self, node: ast.ImportFrom) -> None:
        mod = node.module or ""
        for alias in node.names:
            asname = alias.asname or alias.name
            if mod == "a11" and alias.name == "sql":
                self._sql_modules.add(asname)
            elif mod == "a11.sql":
                self._sql_funcs[asname] = alias.name
            elif mod == "sqlite3":
                self._sqlite3_funcs.add(asname)
                if self.check_sqlite3:
                    self._report(
                        node,
                        "SQL008",
                        "Direct 'from sqlite3 import ...' bypasses a11.sql "
                        "trusted provenance; use a11.sql.SqliteConnection",
                    )
            elif mod == "string.templatelib" and alias.name == "Template":
                self._template_ctors.add(asname)
            elif mod == "string" and alias.name == "templatelib":
                self._templatelib_modules.add(asname)
        self.generic_visit(node)

    def visit_FunctionDef(self, node: ast.FunctionDef) -> None:
        self._push_scope()
        self._record_param_annotations(node.args)
        self.generic_visit(node)
        self._pop_scope()

    def visit_AsyncFunctionDef(self, node: ast.AsyncFunctionDef) -> None:
        self._push_scope()
        self._record_param_annotations(node.args)
        self.generic_visit(node)
        self._pop_scope()

    def _record_param_annotations(self, args: ast.arguments) -> None:
        all_args = [*args.posonlyargs, *args.args, *args.kwonlyargs]
        for arg in all_args:
            if arg.annotation is None:
                continue
            ann = ast.unparse(arg.annotation)
            if "LiteralString" in ann:
                self._literal_vars[-1][arg.arg] = ""
            if "SqlQuery" in ann:
                self._query_vars[-1].add(arg.arg)
            if "Identifier" in ann:
                self._id_vars[-1].add(arg.arg)

    def _track_assignment(self, target: ast.AST, value: ast.AST | None) -> None:
        if not isinstance(target, ast.Name) or value is None:
            return
        name = target.id
        const = _extract_constant_str(value)
        if const is not None:
            self._literal_vars[-1][name] = const
        else:
            self._literal_vars[-1].pop(name, None)

        if self._is_trusted_query_expr(value):
            self._query_vars[-1].add(name)
        else:
            self._query_vars[-1].discard(name)

        if self._is_trusted_id_expr(value):
            self._id_vars[-1].add(name)
        else:
            self._id_vars[-1].discard(name)

    def visit_Assign(self, node: ast.Assign) -> None:
        self.visit(node.value)
        for target in node.targets:
            self._track_assignment(target, node.value)

    def visit_AnnAssign(self, node: ast.AnnAssign) -> None:
        if node.value is not None:
            self.visit(node.value)
        self._track_assignment(node.target, node.value)
        if isinstance(node.target, ast.Name) and node.annotation is not None:
            ann = ast.unparse(node.annotation)
            if (
                "LiteralString" in ann
                and node.target.id not in self._literal_vars[-1]
            ):
                self._literal_vars[-1][node.target.id] = ""
            if "SqlQuery" in ann:
                self._query_vars[-1].add(node.target.id)
            if "Identifier" in ann:
                self._id_vars[-1].add(node.target.id)

    def visit_Call(self, node: ast.Call) -> None:
        sql_fn = self._resolve_sql_call(node.func)
        if sql_fn == "query":
            self._check_sql_query_call(node)
        elif sql_fn == "format":
            self._check_sql_format_call(node)
        elif sql_fn == "compose":
            self._check_sql_compose_call(node)
        elif sql_fn == "join":
            self._check_sql_join_call(node)
        else:
            self._check_generic_exec_call(node)

        # Flag sqlite3.connect(...) if imported directly.
        if self.check_sqlite3:
            if (
                isinstance(node.func, ast.Attribute)
                and node.func.attr == "connect"
                and isinstance(node.func.value, ast.Name)
                and node.func.value.id in self._sqlite3_modules
            ):
                self._report(
                    node,
                    "SQL008",
                    "Raw sqlite3.connect() bypasses a11.sql; use "
                    "a11.sql.SqliteConnection",
                )
            elif (
                isinstance(node.func, ast.Name)
                and node.func.id in self._sqlite3_funcs
                and node.func.id == "connect"
            ):
                self._report(
                    node,
                    "SQL008",
                    "Raw sqlite3 connect() bypasses a11.sql; use "
                    "a11.sql.SqliteConnection",
                )

        self.generic_visit(node)

    def _check_sql_query_call(self, node: ast.Call) -> None:
        if not node.args:
            return
        arg = node.args[0]
        if isinstance(arg, ast.JoinedStr):
            self._report(
                arg,
                "SQL001",
                "f-string passed to a11.sql.query(); use a PEP 750 t-string "
                '(t"...") or a11.sql.format(...)',
            )
            return
        if self._is_manual_template_call(arg):
            self._report(
                arg,
                "SQL003",
                "Manually constructed Template(...) passed to a11.sql.query(); "
                'use a genuine t-string literal t"..."',
            )
            return
        if _TEMPLATE_STR_NODE is not None and isinstance(
            arg, _TEMPLATE_STR_NODE
        ):
            self._check_template_str(node, arg)
            return
        if self._is_trusted_query_expr(arg):
            return
        if _extract_constant_str(
            arg
        ) is not None or self._is_string_concat_or_format(arg):
            self._report(
                arg,
                "SQL004",
                "Plain or dynamically constructed string passed to "
                "a11.sql.query(); use a t-string literal or"
                " a11.sql.format(...)",
            )
            return
        self._report(
            arg,
            "SQL003",
            "a11.sql.query() argument is not a statically verifiable t-string "
            "literal or SqlQuery",
        )

    def _check_template_str(
        self, call_node: ast.Call, tpl_node: ast.AST
    ) -> None:
        # PEP 750 ast.TemplateStr has `.values`: mix of ast.Constant(str) and
        # ast.Interpolation(value, str, conversion, format_spec).
        values = getattr(tpl_node, "values", [])
        segments: list[str] = [""]
        slot_kinds: list[_native.TemplateSlotKind] = []
        valid_for_catalogue = True

        for item in values:
            if isinstance(item, ast.Constant) and isinstance(item.value, str):
                segments[-1] += item.value
            elif _INTERPOLATION_NODE is not None and isinstance(
                item, _INTERPOLATION_NODE
            ):
                conv = getattr(item, "conversion", -1)
                if conv not in (-1, None):
                    self._report(
                        item,
                        "SQL007",
                        "Conversions (!r/!s/!a) are forbidden in SQL t-strings",
                    )
                    valid_for_catalogue = False

                fmt_spec_node = getattr(item, "format_spec", None)
                spec = ""
                if fmt_spec_node is not None:
                    spec_const = self._extract_static_format_spec(fmt_spec_node)
                    if spec_const is None:
                        self._report(
                            fmt_spec_node,
                            "SQL006",
                            "Dynamic format_spec is forbidden in SQL t-strings",
                        )
                        valid_for_catalogue = False
                    else:
                        spec = spec_const

                expr = getattr(item, "value", None)
                if spec == "sql" and expr is not None:
                    if not self._is_trusted_query_expr(expr):
                        self._report(
                            expr,
                            "SQL006",
                            ":sql interpolation must be a trusted SqlQuery",
                        )
                elif spec == "id" and expr is not None:
                    if not self._is_trusted_id_expr(expr):
                        self._report(
                            expr,
                            "SQL006",
                            ":id interpolation must be an Identifier or "
                            "QualifiedIdentifier",
                        )
                elif (
                    spec not in ("", "sql", "id", "list")
                    and spec not in _JOIN_SPECS
                ):
                    self._report(
                        item,
                        "SQL006",
                        f"Unsupported SQL template specifier {spec!r}",
                    )
                    valid_for_catalogue = False

                kind = _slot_kind_for_spec(spec)
                if kind is None:
                    valid_for_catalogue = False
                else:
                    slot_kinds.append(kind)
                segments.append("")

        bad_hole = _check_static_segments_for_quoted_holes(segments)
        if bad_hole is not None:
            self._report(
                tpl_node,
                "SQL005",
                f"SQL placeholder #{bad_hole} appears inside a quoted literal "
                "or SQL comment",
            )
            valid_for_catalogue = False

        if self.extract_shapes and valid_for_catalogue:
            shape = _native.TemplateShape(segments, slot_kinds)
            shape_id = f"{self.path}:{call_node.lineno}:{call_node.col_offset}"
            self.shapes.append(
                ExtractedShape(
                    id=shape_id,
                    path=self.path,
                    line=call_node.lineno,
                    col=call_node.col_offset,
                    shape=shape,
                )
            )

    def _extract_static_format_spec(self, spec_node: ast.AST) -> str | None:
        if isinstance(spec_node, ast.Constant) and isinstance(
            spec_node.value, str
        ):
            return spec_node.value
        if isinstance(spec_node, ast.JoinedStr):
            parts: list[str] = []
            for v in spec_node.values:
                if isinstance(v, ast.Constant) and isinstance(v.value, str):
                    parts.append(v.value)
                else:
                    return None
            return "".join(parts)
        return None

    def _check_sql_format_call(self, node: ast.Call) -> None:
        if not node.args:
            return
        fmt_arg = node.args[0]
        if isinstance(fmt_arg, ast.JoinedStr):
            self._report(
                fmt_arg,
                "SQL001",
                "f-string passed as format template to a11.sql.format(); use "
                "a static LiteralString template with {} placeholders",
            )
            return
        is_lit, literal_text = self._is_literal_str_expr(fmt_arg)
        if not is_lit:
            code = (
                "SQL004"
                if self._is_string_concat_or_format(fmt_arg)
                else "SQL002"
            )
            self._report(
                fmt_arg,
                code,
                "a11.sql.format() template must be a static LiteralString",
            )
            return
        if not literal_text:
            return

        try:
            tokens = _parse_restricted_format(literal_text)
        except ValueError as exc:
            self._report(fmt_arg, "SQL007", str(exc))
            return

        pos_args = node.args[1:]
        kw_args = {
            kw.arg: kw.value
            for kw in node.keywords
            if kw.arg is not None and kw.arg not in ("registry", "catalogue_id")
        }

        segments: list[str] = []
        slot_kinds: list[_native.TemplateSlotKind] = []
        auto_idx = 0
        valid_for_catalogue = True

        for static_text, field_name, spec in tokens:
            if field_name is None:
                segments.append(static_text)
                continue
            segments.append(static_text)
            kind = _slot_kind_for_spec(spec)
            if kind is None:
                self._report(
                    fmt_arg,
                    "SQL006",
                    f"Unsupported SQL format specifier {spec!r}",
                )
                valid_for_catalogue = False
            else:
                slot_kinds.append(kind)

            # Resolve AST argument expression for :sql / :id checks.
            arg_expr: ast.AST | None = None
            if field_name == "":
                if auto_idx < len(pos_args):
                    arg_expr = pos_args[auto_idx]
                auto_idx += 1
            elif field_name.isdigit():
                idx = int(field_name)
                if idx < len(pos_args):
                    arg_expr = pos_args[idx]
            else:
                arg_expr = kw_args.get(field_name)

            if arg_expr is not None:
                if spec == "sql" and not self._is_trusted_query_expr(arg_expr):
                    self._report(
                        arg_expr,
                        "SQL006",
                        ":sql format argument must be a trusted SqlQuery",
                    )
                elif spec == "id" and not self._is_trusted_id_expr(arg_expr):
                    self._report(
                        arg_expr,
                        "SQL006",
                        ":id format argument must be an Identifier or "
                        "QualifiedIdentifier",
                    )

        if len(segments) == len(slot_kinds):
            segments.append("")

        bad_hole = _check_static_segments_for_quoted_holes(segments)
        if bad_hole is not None:
            self._report(
                fmt_arg,
                "SQL005",
                f"SQL placeholder #{bad_hole} appears inside a quoted literal "
                "or SQL comment",
            )
            valid_for_catalogue = False

        if self.extract_shapes and valid_for_catalogue:
            shape = _native.TemplateShape(segments, slot_kinds)
            shape_id = f"{self.path}:{node.lineno}:{node.col_offset}"
            self.shapes.append(
                ExtractedShape(
                    id=shape_id,
                    path=self.path,
                    line=node.lineno,
                    col=node.col_offset,
                    shape=shape,
                )
            )

    def _check_sql_compose_call(self, node: ast.Call) -> None:
        for arg in node.args:
            if isinstance(arg, ast.JoinedStr):
                self._report(
                    arg,
                    "SQL001",
                    "f-string passed to a11.sql.compose(); wrap static SQL "
                    'with a11.sql.format(...) or a11.sql.query(t"...")',
                )
            elif _extract_constant_str(
                arg
            ) is not None or self._is_string_concat_or_format(arg):
                self._report(
                    arg,
                    "SQL004",
                    "Raw string passed to a11.sql.compose(); wrap static SQL "
                    'with a11.sql.format(...) or a11.sql.query(t"...")',
                )

    def _check_sql_join_call(self, node: ast.Call) -> None:
        if not node.args:
            return
        sep = node.args[0]
        if isinstance(sep, ast.JoinedStr):
            self._report(
                sep,
                "SQL001",
                "f-string separator passed to a11.sql.join(); use a static "
                "LiteralString separator",
            )
        elif not self._is_literal_str_expr(sep)[
            0
        ] and not self._is_trusted_query_expr(sep):
            self._report(
                sep,
                "SQL002",
                "a11.sql.join() separator must be a static LiteralString or "
                "SqlQuery",
            )

    def _check_generic_exec_call(self, node: ast.Call) -> None:
        if not (
            isinstance(node.func, ast.Attribute)
            and node.func.attr in _EXEC_METHOD_NAMES
            and node.args
        ):
            return
        first = node.args[0]
        if isinstance(first, ast.JoinedStr):
            self._report(
                first,
                "SQL001",
                f"f-string passed directly to .{node.func.attr}(); construct "
                "a structured query via a11.sql.query / a11.sql.format",
            )
        elif self._is_string_concat_or_format(first):
            self._report(
                first,
                "SQL004",
                f"Dynamically formatted string passed to .{node.func.attr}(); "
                "use a11.sql.query / a11.sql.format",
            )
        elif (
            self.check_sqlite3
            and node.func.attr in ("execute", "executemany", "executescript")
            and _extract_constant_str(first) is not None
        ):
            # Flag raw SQL strings passed to cursor.execute("SELECT ...")
            # when it clearly looks like a SQL statement.
            text = _extract_constant_str(first) or ""
            upper = text.lstrip().upper()
            if upper.startswith(
                (
                    "SELECT ",
                    "INSERT ",
                    "UPDATE ",
                    "DELETE ",
                    "CREATE ",
                    "ALTER ",
                    "DROP ",
                    "PRAGMA ",
                    "BEGIN",
                    "WITH ",
                )
            ):
                self._report(
                    first,
                    "SQL008",
                    f"Raw SQL string passed to .{node.func.attr}(); wrap with "
                    f'a11.sql.format(...) or a11.sql.query(t"...")',
                )


def check_source(
    source: str,
    *,
    filename: str = "<string>",
    check_sqlite3: bool = True,
) -> list[Diagnostic]:
    """Statically check Python source for SQL provenance violations."""
    tree = ast.parse(source, filename=filename)
    visitor = _SqlProvenanceVisitor(
        filename, check_sqlite3=check_sqlite3, extract_shapes=False
    )
    visitor.visit(tree)
    return visitor.diagnostics


def check_path(
    path: str | Path,
    *,
    check_sqlite3: bool = True,
) -> list[Diagnostic]:
    """Statically check a Python file or directory tree for SQL violations."""
    p = Path(path)
    if p.is_file():
        return check_source(
            p.read_text(encoding="utf-8"),
            filename=str(p),
            check_sqlite3=check_sqlite3,
        )
    diagnostics: list[Diagnostic] = []
    if p.is_dir():
        for py_file in sorted(p.rglob("*.py")):
            diagnostics.extend(
                check_source(
                    py_file.read_text(encoding="utf-8"),
                    filename=str(py_file),
                    check_sqlite3=check_sqlite3,
                )
            )
    return diagnostics


def extract_catalogue_shapes(
    paths: Iterable[str | Path],
) -> list[ExtractedShape]:
    """Extract all statically verified SQL TemplateShapes from Python files."""
    extracted: list[ExtractedShape] = []
    for raw_path in paths:
        p = Path(raw_path)
        files = [p] if p.is_file() else sorted(p.rglob("*.py"))
        for py_file in files:
            tree = ast.parse(
                py_file.read_text(encoding="utf-8"), filename=str(py_file)
            )
            visitor = _SqlProvenanceVisitor(
                str(py_file), check_sqlite3=False, extract_shapes=True
            )
            visitor.visit(tree)
            extracted.extend(visitor.shapes)
    return extracted
