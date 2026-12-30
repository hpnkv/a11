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

"""Structured SQL authoring: PEP 750 t-strings, format, compose, and join."""

from __future__ import annotations

from collections.abc import Iterable, Sequence
import functools
from typing import Any

try:
    from typing import LiteralString
except ImportError:  # pragma: no cover
    from typing_extensions import LiteralString

try:
    from string.templatelib import Interpolation as _TemplateInterpolation
    from string.templatelib import Template as _TemplateType
except ImportError:  # Python < 3.14
    _TemplateInterpolation = None  # type: ignore[assignment]
    _TemplateType = None  # type: ignore[assignment]

from a11._native import sql as _native
from a11.sql._adapters import AdapterRegistry, DEFAULT_REGISTRY

_JOIN_SPECS: dict[str, str] = {
    "join": ", ",
    "join_comma": ", ",
    "join_and": " AND ",
    "join_or": " OR ",
}


class ListParam:
    """Explicit non-empty list of scalar values for :list expansion."""

    _a11_sql_is_structural = True
    __slots__ = ("values",)

    def __init__(self, values: Iterable[Any]) -> None:
        if isinstance(values, (str, bytes, bytearray, memoryview, dict)):
            raise TypeError(
                f"list_param rejects {type(values).__name__!r} so strings and "
                "bytes cannot expand element-by-element"
            )
        items = list(values)
        if not items:
            raise ValueError(
                "SQL bound list must not be empty (use"
                " a11.sql.false_predicate() for an explicit empty-set"
                " predicate)"
            )
        self.values = tuple(items)

    def __repr__(self) -> str:
        return f"ListParam({list(self.values)!r})"


def identifier(name: str) -> _native.Identifier:
    """Create a validated, safely-quotable single SQL identifier."""
    if not isinstance(name, str):
        raise TypeError(f"identifier() expects str, got {type(name).__name__}")
    return _native.Identifier.create(name)


def qualified_identifier(*parts: str) -> _native.QualifiedIdentifier:
    """Create a validated component-wise qualified SQL identifier."""
    if not parts:
        raise ValueError("qualified_identifier() requires at least one part")
    for p in parts:
        if not isinstance(p, str):
            raise TypeError(
                "qualified_identifier() parts must be str, got "
                f"{type(p).__name__}"
            )
    return _native.QualifiedIdentifier(list(parts))


def list_param(values: Iterable[Any]) -> ListParam:
    """Wrap a non-empty sequence of scalar values for :list or compose()."""
    return ListParam(values)


def false_predicate() -> _native.SqlQuery:
    """Return the compile-time portable false predicate ('1 = 0')."""
    return _native.false_predicate()


def _append_slot(
    builder: _native._SqlQueryBuilder,
    value: Any,
    spec: str,
    registry: AdapterRegistry,
) -> None:
    if spec == "":
        builder.append_param(registry.encode(value))
        return

    if spec == "sql":
        if not isinstance(value, _native.SqlQuery):
            raise TypeError(
                f":sql slot requires SqlQuery, got {type(value).__name__!r} "
                "(plain strings cannot be spliced as SQL syntax)"
            )
        builder.append_subquery(value)
        return

    if spec == "id":
        if isinstance(value, _native.Identifier):
            builder.append_identifier(value)
            return
        if isinstance(value, _native.QualifiedIdentifier):
            builder.append_qualified_identifier(value)
            return
        raise TypeError(
            ":id slot requires Identifier or QualifiedIdentifier, got "
            f"{type(value).__name__!r} (wrap dynamic names with "
            "a11.sql.identifier(...))"
        )

    if spec == "list":
        lp = value if isinstance(value, ListParam) else ListParam(value)
        encoded = [registry.encode(elem) for elem in lp.values]
        builder.append_list(encoded)
        return

    if spec in _JOIN_SPECS:
        if isinstance(value, (str, bytes, bytearray, memoryview, dict)):
            raise TypeError(
                f":{spec} slot requires a sequence of SqlQuery fragments, "
                f"got {type(value).__name__!r}"
            )
        fragments = list(value)
        if not fragments:
            raise ValueError(
                f":{spec} slot requires at least one SqlQuery fragment"
            )
        sep = _JOIN_SPECS[spec]
        for idx, frag in enumerate(fragments):
            if not isinstance(frag, _native.SqlQuery):
                raise TypeError(
                    f":{spec} slot fragments must be SqlQuery, got "
                    f"{type(frag).__name__!r} at index {idx}"
                )
            if idx > 0:
                builder.append_static(sep)
            builder.append_subquery(frag)
        return

    raise ValueError(
        f"Unsupported SQL template format specifier {spec!r}; allowed "
        "specifiers are '', 'sql', 'id', 'list', 'join', 'join_comma', "
        "'join_and', 'join_or'"
    )


def query(
    tpl: Any,
    *,
    registry: AdapterRegistry | None = None,
    catalogue_id: str | None = None,
) -> _native.SqlQuery:
    """Build a structured SqlQuery from a PEP 750 t-string Template or SqlQuery.

    Strictly rejects plain `str` and f-strings (`TypeError`) so runtime
    interpolated strings can never silently become SQL syntax.
    """
    if isinstance(tpl, _native.SqlQuery):
        if catalogue_id is not None:
            builder = _native._SqlQueryBuilder(catalogue_id)
            builder.append_subquery(tpl)
            return builder.build()
        return tpl

    if isinstance(tpl, (str, bytes, bytearray)):
        raise TypeError(
            "a11.sql.query() rejects plain strings and f-strings; pass a "
            'PEP 750 t-string (t"...") on Python 3.14+ or use '
            "a11.sql.format(...) with a LiteralString"
        )

    if _TemplateType is None or not isinstance(tpl, _TemplateType):
        raise TypeError(
            "a11.sql.query() requires a string.templatelib.Template (PEP 750 "
            f"t-string) or SqlQuery, got {type(tpl).__name__!r}"
        )

    reg = DEFAULT_REGISTRY if registry is None else registry
    return _native._build_from_template(tpl, reg.encode, catalogue_id)


def _parse_restricted_format(
    fmt: str,
) -> list[tuple[str, str | None, str]]:
    """Parse restricted SQL format into (static_text, field_name, spec).

    Allowed placeholders:
      {}, {0}, {name}, {:sql}, {name:id}, {:list}, {:join}, {{, }}
    Forbids attribute access ({x.y}), indexing ({x[0]}), and !r/!s/!a.
    """
    tokens: list[tuple[str, str | None, str]] = []
    n = len(fmt)
    i = 0
    buf: list[str] = []

    while i < n:
        ch = fmt[i]
        if ch == "{":
            if i + 1 < n and fmt[i + 1] == "{":
                buf.append("{")
                i += 2
                continue
            j = i + 1
            while j < n and fmt[j] != "}":
                if fmt[j] == "{":
                    raise ValueError(
                        "Nested '{' is forbidden in SQL format string at "
                        f"offset {j}"
                    )
                j += 1
            if j >= n:
                raise ValueError(
                    f"Unmatched '{{' in SQL format string at offset {i}"
                )
            inner = fmt[i + 1 : j]
            if "!" in inner:
                raise ValueError(
                    "Conversions (!r/!s/!a) are forbidden in SQL format "
                    f"placeholder '{{{inner}}}'"
                )
            if ":" in inner:
                field_name, spec = inner.split(":", 1)
            else:
                field_name, spec = inner, ""
            if field_name:
                if "." in field_name or "[" in field_name or "]" in field_name:
                    raise ValueError(
                        "Attribute/item traversal is forbidden in SQL format "
                        f"placeholder '{{{inner}}}'"
                    )
                if not (field_name.isdigit() or field_name.isidentifier()):
                    raise ValueError(
                        f"Invalid field name {field_name!r} in SQL format "
                        f"placeholder '{{{inner}}}'"
                    )
            tokens.append(("".join(buf), field_name, spec))
            buf.clear()
            i = j + 1
        elif ch == "}":
            if i + 1 < n and fmt[i + 1] == "}":
                buf.append("}")
                i += 2
                continue
            raise ValueError(
                f"Single '}}' encountered in SQL format string at offset {i}"
            )
        else:
            buf.append(ch)
            i += 1

    if buf or not tokens:
        tokens.append(("".join(buf), None, ""))
    return tokens


@functools.lru_cache(maxsize=4096)
def _compile_format_plan(
    fmt: str,
) -> tuple[
    tuple[str, ...],
    tuple[str, ...] | None,
    tuple[int | str, ...] | None,
    int,
    frozenset[int],
    frozenset[str],
]:
    """Compile a restricted SQL format string once into a cached plan.

    Returns ``(strings, specs_or_none, field_ops_or_none, auto_count,
    used_pos_indices, used_kw_names)``. When ``field_ops_or_none`` is None,
    every placeholder is auto-positional (``{}``) in order ``0..auto_count-1``.
    """
    tokens = _parse_restricted_format(fmt)
    strings: list[str] = []
    specs: list[str] = []
    field_ops: list[int | str] = []
    has_nonempty_spec = False
    auto_index = 0
    used_auto = False
    used_manual_pos = False
    used_pos: set[int] = set()
    used_kw: set[str] = set()

    for static_text, field_name, spec in tokens:
        if field_name is None:
            strings.append(static_text)
            continue
        strings.append(static_text)
        specs.append(spec)
        if spec:
            has_nonempty_spec = True
        if field_name == "":
            if used_manual_pos:
                raise ValueError(
                    "Cannot switch from manual field numbering to automatic "
                    "numbering in SQL format string"
                )
            used_auto = True
            field_ops.append(auto_index)
            used_pos.add(auto_index)
            auto_index += 1
        elif field_name.isdigit():
            if used_auto:
                raise ValueError(
                    "Cannot switch from automatic field numbering to manual "
                    "numbering in SQL format string"
                )
            used_manual_pos = True
            idx = int(field_name)
            field_ops.append(idx)
            used_pos.add(idx)
        else:
            field_ops.append(field_name)
            used_kw.add(field_name)

    if len(strings) == len(specs):
        strings.append("")

    pure_auto = not used_manual_pos and not used_kw
    return (
        tuple(strings),
        tuple(specs) if has_nonempty_spec else None,
        None if pure_auto else tuple(field_ops),
        auto_index,
        frozenset(used_pos),
        frozenset(used_kw),
    )


def format(  # noqa: A001
    fmt: LiteralString,
    *args: Any,
    registry: AdapterRegistry | None = None,
    catalogue_id: str | None = None,
    **kwargs: Any,
) -> _native.SqlQuery:
    """Build a structured SqlQuery using a restricted pre-3.14 format grammar.

    Supported placeholders: ``{}``, ``{0}``, ``{name}``, ``{:sql}``, ``{:id}``,
    ``{:list}``, ``{:join}``, ``{{``, ``}}``. Rejects attribute/item traversal,
    conversions (``!r``/``!s``/``!a``), and missing or unused arguments.
    """
    if not isinstance(fmt, str):
        raise TypeError(
            "a11.sql.format() requires a str LiteralString, got "
            f"{type(fmt).__name__!r}"
        )

    strings, specs, field_ops, auto_count, used_pos, used_kw = (
        _compile_format_plan(fmt)
    )
    reg = DEFAULT_REGISTRY if registry is None else registry

    if field_ops is None:
        nargs = len(args)
        if nargs < auto_count:
            raise IndexError(
                f"Missing positional argument for SQL placeholder #{nargs}"
            )
        if nargs > auto_count:
            raise ValueError(
                "Unused positional arguments in a11.sql.format(): expected "
                f"{auto_count}, got {nargs}"
            )
        if kwargs:
            raise ValueError(
                "Unused keyword arguments in a11.sql.format(): "
                f"{sorted(kwargs)}"
            )
        return _native._build_query_fast(
            strings, args, specs, reg.encode, catalogue_id
        )

    nargs = len(args)
    values: list[Any] = []
    for op in field_ops:
        if isinstance(op, int):
            if op >= nargs:
                if used_pos and op == nargs and len(used_pos) == op + 1:
                    raise IndexError(
                        "Missing positional argument for SQL placeholder "
                        f"#{op}"
                    )
                raise IndexError(
                    f"Positional argument index {{{op}}} out of range "
                    f"(got {nargs} positional args)"
                )
            values.append(args[op])
        else:
            if op not in kwargs:
                raise KeyError(
                    f"Missing keyword argument {op!r} for SQL placeholder"
                )
            values.append(kwargs[op])

    if len(used_pos) != nargs:
        raise ValueError(
            "Unused positional arguments in a11.sql.format(): expected "
            f"{len(used_pos)}, got {nargs}"
        )
    if len(kwargs) != len(used_kw):
        unused_kw = set(kwargs) - used_kw
        if unused_kw:
            raise ValueError(
                "Unused keyword arguments in a11.sql.format(): "
                f"{sorted(unused_kw)}"
            )

    return _native._build_query_fast(
        strings, values, specs, reg.encode, catalogue_id
    )


def compose(
    *parts: Any,
    registry: AdapterRegistry | None = None,
    catalogue_id: str | None = None,
) -> _native.SqlQuery:
    """Compose SqlQuery, Identifier, QualifiedIdentifier, or ListParam parts.

    Raw `str` arguments are strictly rejected (`TypeError`); wrap static SQL
    syntax with `a11.sql.format(...)` or `a11.sql.query(t"...")`.
    """
    if not parts:
        raise ValueError("a11.sql.compose() requires at least one part")
    reg = DEFAULT_REGISTRY if registry is None else registry
    builder = _native._SqlQueryBuilder(catalogue_id)
    for idx, part in enumerate(parts):
        if isinstance(part, _native.SqlQuery):
            builder.append_subquery(part)
        elif isinstance(part, _native.Identifier):
            builder.append_identifier(part)
        elif isinstance(part, _native.QualifiedIdentifier):
            builder.append_qualified_identifier(part)
        elif isinstance(part, ListParam):
            builder.append_list([reg.encode(v) for v in part.values])
        elif isinstance(part, str):
            raise TypeError(
                f"a11.sql.compose() rejects raw str at argument {idx}; wrap "
                "static SQL with a11.sql.format(...) or a11.sql.query(t'...')"
            )
        else:
            raise TypeError(
                "a11.sql.compose() unsupported part type "
                f"{type(part).__name__!r} at argument {idx}"
            )
    return builder.build()


def join(
    separator: LiteralString | _native.SqlQuery,
    fragments: Sequence[_native.SqlQuery],
    *,
    catalogue_id: str | None = None,
) -> _native.SqlQuery:
    """Join non-empty structured SqlQuery fragments with a static separator."""
    if not isinstance(separator, (str, _native.SqlQuery)):
        raise TypeError(
            "a11.sql.join() separator must be LiteralString or SqlQuery, "
            f"got {type(separator).__name__!r}"
        )
    if isinstance(fragments, (str, bytes, bytearray, memoryview, dict)):
        raise TypeError(
            "a11.sql.join() fragments must be a sequence of SqlQuery, got "
            f"{type(fragments).__name__!r}"
        )
    items = list(fragments)
    if not items:
        raise ValueError(
            "a11.sql.join() requires at least one SqlQuery fragment "
            "(use a11.sql.false_predicate() for an empty predicate list)"
        )
    builder = _native._SqlQueryBuilder(catalogue_id)
    for idx, frag in enumerate(items):
        if not isinstance(frag, _native.SqlQuery):
            raise TypeError(
                "a11.sql.join() fragments must be SqlQuery, got "
                f"{type(frag).__name__!r} at index {idx}"
            )
        if idx > 0:
            if isinstance(separator, _native.SqlQuery):
                builder.append_subquery(separator)
            else:
                builder.append_static(separator)
        builder.append_subquery(frag)
    return builder.build()
