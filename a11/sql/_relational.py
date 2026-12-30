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

"""Portable relational IR wrappers over A11's native SQL compiler."""

from __future__ import annotations

from collections.abc import Iterable, Sequence
from typing import Any

from a11._native import sql as _native
from a11.sql._adapters import AdapterRegistry, DEFAULT_REGISTRY

LogicalType = _native.LogicalType
JoinKind = _native.JoinKind
NullsOrder = _native.NullsOrder
RowLockMode = _native.RowLockMode
ConflictAction = _native.ConflictAction
ForeignKeyAction = _native.ForeignKeyAction
CompiledPlan = _native.CompiledPlan


def _to_sql_value(
    value: Any, registry: AdapterRegistry | None = None
) -> _native.SqlValue:
    if isinstance(value, _native.SqlValue):
        return value
    reg = DEFAULT_REGISTRY if registry is None else registry
    return reg.encode(value)


def _to_native_expr(
    value: Any, registry: AdapterRegistry | None = None
) -> _native.Expr:
    if isinstance(value, Expr):
        return value._native
    if isinstance(value, _native.Expr):
        return value
    return _native.Expr.val(_to_sql_value(value, registry))


class Expr:
    """Ergonomic wrapper around native portable relational Expr nodes."""

    __slots__ = ("_native",)

    def __init__(self, native_expr: _native.Expr) -> None:
        self._native = native_expr

    def to_native(self) -> _native.Expr:
        return self._native

    @classmethod
    def col(cls, column: str, table_alias: str | None = None) -> Expr:
        if table_alias is not None:
            return cls(_native.Expr.qualified_col(table_alias, column))
        return cls(_native.Expr.col(column))

    @classmethod
    def val(
        cls, value: Any, *, registry: AdapterRegistry | None = None
    ) -> Expr:
        return cls(_native.Expr.val(_to_sql_value(value, registry)))

    @classmethod
    def count_all(cls) -> Expr:
        return cls(_native.Expr.count_all())

    @classmethod
    def count(cls, operand: Expr | str, *, distinct: bool = False) -> Expr:
        expr = cls.col(operand) if isinstance(operand, str) else operand
        return cls(_native.Expr.count(expr._native, distinct))

    @classmethod
    def sum(cls, operand: Expr | str) -> Expr:
        expr = cls.col(operand) if isinstance(operand, str) else operand
        return cls(_native.Expr.sum(expr._native))

    @classmethod
    def min(cls, operand: Expr | str) -> Expr:
        expr = cls.col(operand) if isinstance(operand, str) else operand
        return cls(_native.Expr.min(expr._native))

    @classmethod
    def max(cls, operand: Expr | str) -> Expr:
        expr = cls.col(operand) if isinstance(operand, str) else operand
        return cls(_native.Expr.max(expr._native))

    @classmethod
    def coalesce(cls, *args: Any) -> Expr:
        return cls(_native.Expr.coalesce([_to_native_expr(a) for a in args]))

    @classmethod
    def now(cls) -> Expr:
        return cls(_native.Expr.now())

    @classmethod
    def extension(
        cls,
        kind: str,
        fragment: _native.SqlQuery,
        *,
        required_features: Sequence[_native.BackendFeature] = (),
        required_dialect: _native.Dialect | None = None,
    ) -> Expr:
        return cls(
            _native.Expr.extension(
                kind,
                fragment,
                list(required_features),
                required_dialect,
            )
        )

    @classmethod
    def pg_fts_match(
        cls, ts_config: str, columns: Sequence[Expr | str], query_text: str
    ) -> Expr:
        native_cols = [
            cls.col(c)._native if isinstance(c, str) else c._native
            for c in columns
        ]
        return cls(
            _native.Expr.pg_fts_match(ts_config, native_cols, query_text)
        )

    @classmethod
    def pg_jsonb_contains(cls, lhs: Expr | str, json_text: str) -> Expr:
        expr = cls.col(lhs) if isinstance(lhs, str) else lhs
        return cls(_native.Expr.pg_jsonb_contains(expr._native, json_text))

    @classmethod
    def sqlite_fts5_match(cls, table_name: str, match_query: str) -> Expr:
        return cls(_native.Expr.sqlite_fts5_match(table_name, match_query))

    def eq(self, other: Any) -> Expr:
        return Expr(_native.Expr.eq(self._native, _to_native_expr(other)))

    def ne(self, other: Any) -> Expr:
        return Expr(_native.Expr.ne(self._native, _to_native_expr(other)))

    def lt(self, other: Any) -> Expr:
        return Expr(_native.Expr.lt(self._native, _to_native_expr(other)))

    def le(self, other: Any) -> Expr:
        return Expr(_native.Expr.le(self._native, _to_native_expr(other)))

    def gt(self, other: Any) -> Expr:
        return Expr(_native.Expr.gt(self._native, _to_native_expr(other)))

    def ge(self, other: Any) -> Expr:
        return Expr(_native.Expr.ge(self._native, _to_native_expr(other)))

    def is_distinct_from(self, other: Any) -> Expr:
        return Expr(
            _native.Expr.is_distinct_from(self._native, _to_native_expr(other))
        )

    def is_not_distinct_from(self, other: Any) -> Expr:
        return Expr(
            _native.Expr.is_not_distinct_from(
                self._native, _to_native_expr(other)
            )
        )

    def like(self, pattern: Any) -> Expr:
        return Expr(_native.Expr.like(self._native, _to_native_expr(pattern)))

    def ilike(self, pattern: Any) -> Expr:
        return Expr(_native.Expr.ilike(self._native, _to_native_expr(pattern)))

    def is_null(self) -> Expr:
        return Expr(_native.Expr.is_null(self._native))

    def is_not_null(self) -> Expr:
        return Expr(_native.Expr.is_not_null(self._native))

    def lower(self) -> Expr:
        return Expr(_native.Expr.lower(self._native))

    def in_(
        self,
        values: Iterable[Any],
        *,
        negated: bool = False,
        registry: AdapterRegistry | None = None,
    ) -> Expr:
        encoded = [_to_sql_value(v, registry) for v in values]
        return Expr(_native.Expr.in_list(self._native, encoded, negated))

    def asc(
        self, *, nulls: NullsOrder = NullsOrder.DEFAULT
    ) -> _native.OrderByItem:
        return _native.OrderByItem(self._native, desc=False, nulls=nulls)

    def desc(
        self, *, nulls: NullsOrder = NullsOrder.DEFAULT
    ) -> _native.OrderByItem:
        return _native.OrderByItem(self._native, desc=True, nulls=nulls)

    def alias(self, name: str) -> _native.Projection:
        return _native.Projection(self._native, alias=name)

    def __and__(self, other: Expr) -> Expr:
        return Expr(_native.Expr.and_(self._native, other._native))

    def __or__(self, other: Expr) -> Expr:
        return Expr(_native.Expr.or_(self._native, other._native))

    def __invert__(self) -> Expr:
        return Expr(_native.Expr.not_(self._native))

    def __eq__(self, other: object) -> Expr:  # type: ignore[override]
        return self.eq(other)

    def __ne__(self, other: object) -> Expr:  # type: ignore[override]
        return self.ne(other)

    def __lt__(self, other: Any) -> Expr:
        return self.lt(other)

    def __le__(self, other: Any) -> Expr:
        return self.le(other)

    def __gt__(self, other: Any) -> Expr:
        return self.gt(other)

    def __ge__(self, other: Any) -> Expr:
        return self.ge(other)


def col(column: str, table_alias: str | None = None) -> Expr:
    return Expr.col(column, table_alias)


def val(value: Any, *, registry: AdapterRegistry | None = None) -> Expr:
    return Expr.val(value, registry=registry)


def Projection(
    expr: Expr | _native.Expr | str, alias: str | None = None
) -> _native.Projection:
    native_e = (
        _native.Expr.col(expr)
        if isinstance(expr, str)
        else _to_native_expr(expr)
    )
    return _native.Projection(native_e, alias=alias)


def JoinClause(
    kind: JoinKind,
    table: str,
    *,
    alias: str | None = None,
    on: Expr | _native.Expr | None = None,
) -> _native.JoinClause:
    return _native.JoinClause(
        kind=kind,
        table=table,
        alias=alias,
        on=None if on is None else _to_native_expr(on),
    )


def OrderBy(
    expr: Expr | _native.Expr | str,
    *,
    desc: bool = False,
    nulls: NullsOrder = NullsOrder.DEFAULT,
) -> _native.OrderByItem:
    native_e = (
        _native.Expr.col(expr)
        if isinstance(expr, str)
        else _to_native_expr(expr)
    )
    return _native.OrderByItem(native_e, desc=desc, nulls=nulls)


def Select(
    table: str,
    *,
    alias: str | None = None,
    distinct: bool = False,
    projections: Sequence[_native.Projection | Expr | _native.Expr | str] = (),
    joins: Sequence[_native.JoinClause] = (),
    where: Expr | _native.Expr | None = None,
    group_by: Sequence[Expr | _native.Expr | str] = (),
    having: Expr | _native.Expr | None = None,
    order_by: Sequence[_native.OrderByItem | Expr | str] = (),
    limit: int | None = None,
    offset: int | None = None,
    row_lock: RowLockMode = RowLockMode.NONE,
) -> _native.SelectSpec:
    native_proj: list[_native.Projection] = []
    for p in projections:
        if isinstance(p, _native.Projection):
            native_proj.append(p)
        else:
            native_proj.append(Projection(p))

    native_group = [
        _native.Expr.col(g) if isinstance(g, str) else _to_native_expr(g)
        for g in group_by
    ]

    native_order: list[_native.OrderByItem] = []
    for o in order_by:
        if isinstance(o, _native.OrderByItem):
            native_order.append(o)
        else:
            native_order.append(OrderBy(o))

    return _native.SelectSpec(
        table=table,
        alias=alias,
        distinct=distinct,
        projections=native_proj,
        joins=list(joins),
        where=None if where is None else _to_native_expr(where),
        group_by=native_group,
        having=None if having is None else _to_native_expr(having),
        order_by=native_order,
        limit=limit,
        offset=offset,
        row_lock=row_lock,
    )


def Insert(
    table: str,
    *,
    columns: Sequence[str],
    rows: Sequence[Sequence[Any]],
    on_conflict: ConflictAction = ConflictAction.ERROR,
    conflict_columns: Sequence[str] = (),
    update_columns: Sequence[str] = (),
    returning: Sequence[str] = (),
    registry: AdapterRegistry | None = None,
) -> _native.InsertSpec:
    encoded_rows = [
        [_to_sql_value(cell, registry) for cell in row] for row in rows
    ]
    return _native.InsertSpec(
        table=table,
        columns=list(columns),
        rows=encoded_rows,
        on_conflict=on_conflict,
        conflict_columns=list(conflict_columns),
        update_columns=list(update_columns),
        returning=list(returning),
    )


def Update(
    table: str,
    *,
    assignments: dict[str, Any] | Sequence[_native.Assignment],
    where: Expr | _native.Expr | None = None,
    returning: Sequence[str] = (),
    registry: AdapterRegistry | None = None,
) -> _native.UpdateSpec:
    if isinstance(assignments, dict):
        native_assign = [
            _native.Assignment(col_name, _to_native_expr(v, registry))
            for col_name, v in assignments.items()
        ]
    else:
        native_assign = list(assignments)
    return _native.UpdateSpec(
        table=table,
        assignments=native_assign,
        where=None if where is None else _to_native_expr(where),
        returning=list(returning),
    )


def Delete(
    table: str,
    *,
    where: Expr | _native.Expr | None = None,
    returning: Sequence[str] = (),
) -> _native.DeleteSpec:
    return _native.DeleteSpec(
        table=table,
        where=None if where is None else _to_native_expr(where),
        returning=list(returning),
    )


def ForeignKey(
    columns: Sequence[str],
    ref_table: str,
    ref_columns: Sequence[str],
    *,
    on_delete: ForeignKeyAction = ForeignKeyAction.RESTRICT,
    on_update: ForeignKeyAction = ForeignKeyAction.NO_ACTION,
) -> _native.ForeignKeySpec:
    return _native.ForeignKeySpec(
        columns=list(columns),
        ref_table=ref_table,
        ref_columns=list(ref_columns),
        on_delete=on_delete,
        on_update=on_update,
    )


def ColumnSchema(
    name: str,
    type: LogicalType = LogicalType.TEXT,  # noqa: A002
    *,
    nullable: bool = False,
    primary_key: bool = False,
    auto_increment: bool = False,
    unique: bool = False,
    default_value: Any = None,
    default_now: bool = False,
    registry: AdapterRegistry | None = None,
) -> _native.ColumnSchema:
    native_default = (
        None
        if default_value is None
        else _to_sql_value(default_value, registry)
    )
    return _native.ColumnSchema(
        name=name,
        type=type,
        nullable=nullable,
        primary_key=primary_key,
        auto_increment=auto_increment,
        unique=unique,
        default_value=native_default,
        default_now=default_now,
    )


def UniqueConstraint(
    columns: Sequence[str], *, name: str | None = None
) -> _native.UniqueConstraintSpec:
    return _native.UniqueConstraintSpec(columns=list(columns), name=name)


def IndexSchema(
    name: str,
    table: str,
    columns: Sequence[str],
    *,
    unique: bool = False,
    if_not_exists: bool = True,
) -> _native.IndexSchema:
    return _native.IndexSchema(
        name=name,
        table=table,
        columns=list(columns),
        unique=unique,
        if_not_exists=if_not_exists,
    )


def TableSchema(
    name: str,
    columns: Sequence[_native.ColumnSchema],
    *,
    if_not_exists: bool = True,
    composite_primary_key: Sequence[str] = (),
    unique_constraints: Sequence[_native.UniqueConstraintSpec] = (),
    foreign_keys: Sequence[_native.ForeignKeySpec] = (),
) -> _native.TableSchema:
    return _native.TableSchema(
        name=name,
        columns=list(columns),
        if_not_exists=if_not_exists,
        composite_primary_key=list(composite_primary_key),
        unique_constraints=list(unique_constraints),
        foreign_keys=list(foreign_keys),
    )


def AddColumn(table: str, column: _native.ColumnSchema) -> _native.AddColumnOp:
    return _native.AddColumnOp(table=table, column=column)


def DropIndex(name: str, *, if_exists: bool = True) -> _native.DropIndexOp:
    return _native.DropIndexOp(name=name, if_exists=if_exists)


def DropTable(
    name: str, *, if_exists: bool = True, cascade: bool = False
) -> _native.DropTableOp:
    return _native.DropTableOp(name=name, if_exists=if_exists, cascade=cascade)


compile_select = _native.compile_select
compile_insert = _native.compile_insert
compile_update = _native.compile_update
compile_delete = _native.compile_delete
compile_migration = _native.compile_migration

__all__ = [
    "AddColumn",
    "ColumnSchema",
    "CompiledPlan",
    "ConflictAction",
    "Delete",
    "DropIndex",
    "DropTable",
    "Expr",
    "ForeignKey",
    "ForeignKeyAction",
    "IndexSchema",
    "Insert",
    "JoinClause",
    "JoinKind",
    "LogicalType",
    "NullsOrder",
    "OrderBy",
    "Projection",
    "RowLockMode",
    "Select",
    "TableSchema",
    "UniqueConstraint",
    "Update",
    "col",
    "compile_delete",
    "compile_insert",
    "compile_migration",
    "compile_select",
    "compile_update",
    "val",
]
