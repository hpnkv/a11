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

"""
Native trusted SQL engine, relational compiler, and drivers.
"""

from __future__ import annotations
import collections.abc
import typing
from a11._native import ERROR

__all__: list[str] = [
    "AddColumnOp",
    "ApprovedCatalogue",
    "Assignment",
    "BackendCapabilities",
    "BackendFeature",
    "ColumnSchema",
    "CompiledPlan",
    "ConflictAction",
    "DeleteSpec",
    "Dialect",
    "DropIndexOp",
    "DropTableOp",
    "ExecutionPolicy",
    "ExplicitRawSql",
    "Expr",
    "ForeignKeyAction",
    "ForeignKeySpec",
    "Identifier",
    "IndexSchema",
    "InsertSpec",
    "JoinClause",
    "JoinKind",
    "LogicalType",
    "NullsOrder",
    "OrderByItem",
    "PgCopyFormat",
    "PgTextArray",
    "PostgresExtension",
    "PostgresOptions",
    "PostgresPool",
    "PostgresTransaction",
    "Projection",
    "Provenance",
    "QualifiedIdentifier",
    "QueryOptions",
    "RenderedQuery",
    "RowLockMode",
    "SelectSpec",
    "SqlCell",
    "SqlPreparedStatement",
    "SqlQuery",
    "SqlResultSet",
    "SqlRow",
    "SqlTransaction",
    "SqlValue",
    "SqliteBlob",
    "SqliteCheckpointMode",
    "SqliteCheckpointResult",
    "SqliteConnection",
    "SqliteExtension",
    "SqliteOptions",
    "SqliteSynchronous",
    "SqliteTxMode",
    "SupportLevel",
    "TableSchema",
    "TemplateShape",
    "TemplateSlotKind",
    "TxIsolation",
    "TxOptions",
    "UniqueConstraintSpec",
    "UpdateSpec",
    "Uuid",
    "check_execution_policy",
    "compile_delete",
    "compile_insert",
    "compile_migration",
    "compile_select",
    "compile_update",
    "false_predicate",
]

class AddColumnOp:
    """
    Portable ALTER TABLE ADD COLUMN migration op.
    """

    def __init__(self, table: str, column: ColumnSchema) -> None:
        """
        Create an ADD COLUMN migration op.
        """

    @property
    def column(self) -> ColumnSchema:
        """
        Column to add.
        """
    @column.setter
    def column(self, arg0: ColumnSchema) -> None: ...

    @property
    def table(self) -> str:
        """
        Target table.
        """
    @table.setter
    def table(self, arg0: str) -> None: ...

class ApprovedCatalogue:
    """
    Host-controlled catalogue of approved Python SQL template shapes.
    """

    def __init__(self) -> None:
        """
        Create an empty, unsealed ApprovedCatalogue.
        """

    def is_approved(self, shape: TemplateShape) -> bool:
        """
        Return whether a shape matches any registered entry.
        """

    def matches_id(self, id: str, shape: TemplateShape) -> bool:
        """
        Return whether a shape matches a specific registered id.
        """

    def register(self, id: str, shape: TemplateShape) -> None:
        """
        Register a template shape under an id before sealing.
        """

    def seal(self) -> None:
        """
        Seal the catalogue so no further shapes can be registered.
        """

    @property
    def sealed(self) -> bool:
        """
        Whether the catalogue is sealed.
        """

class Assignment:
    """
    UPDATE column assignment.
    """

    def __init__(self, column: str, value: Expr) -> None:
        """
        Create an UPDATE column assignment.
        """

    @property
    def column(self) -> str:
        """
        Target column.
        """
    @column.setter
    def column(self, arg0: str) -> None: ...

    @property
    def value(self) -> Expr:
        """
        Assigned expression.
        """
    @value.setter
    def value(self, arg0: Expr) -> None: ...

class BackendCapabilities:
    """
    Runtime capability matrix for a SQL backend connection.
    """

    @staticmethod
    def default_postgres() -> BackendCapabilities:
        """
        Return default capabilities for PostgreSQL 16+.
        """

    @staticmethod
    def default_sqlite() -> BackendCapabilities:
        """
        Return default capabilities for A11's bundled SQLite.
        """

    def __init__(self) -> None:
        """
        Construct default backend capabilities.
        """

    def support_for(self, feature: BackendFeature) -> SupportLevel:
        """
        Return the SupportLevel for a BackendFeature.
        """

    def supports(self, feature: BackendFeature) -> bool:
        """
        Return whether a BackendFeature is supported.
        """

    @property
    def case_insensitive_like(self) -> SupportLevel:
        """
        Case-insensitive LIKE / ILIKE support level.
        """
    @case_insensitive_like.setter
    def case_insensitive_like(self, arg0: SupportLevel) -> None: ...

    @property
    def dialect(self) -> Dialect:
        """
        Target dialect.
        """
    @dialect.setter
    def dialect(self, arg0: Dialect) -> None: ...

    @property
    def engine_version(self) -> str:
        """
        Human-readable engine version string.
        """
    @engine_version.setter
    def engine_version(self, arg0: str) -> None: ...

    @property
    def foreign_keys(self) -> SupportLevel:
        """
        Foreign keys support level.
        """
    @foreign_keys.setter
    def foreign_keys(self, arg0: SupportLevel) -> None: ...

    @property
    def foreign_keys_enforced(self) -> bool:
        """
        Whether foreign-key constraints are enforced.
        """
    @foreign_keys_enforced.setter
    def foreign_keys_enforced(self, arg0: bool) -> None: ...

    @property
    def is_distinct_from(self) -> SupportLevel:
        """
        IS [NOT] DISTINCT FROM support level.
        """
    @is_distinct_from.setter
    def is_distinct_from(self, arg0: SupportLevel) -> None: ...

    @property
    def max_parameters(self) -> int:
        """
        Maximum bound parameters in one query.
        """
    @max_parameters.setter
    def max_parameters(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def nulls_ordering(self) -> SupportLevel:
        """
        NULLS FIRST/LAST ordering support level.
        """
    @nulls_ordering.setter
    def nulls_ordering(self, arg0: SupportLevel) -> None: ...

    @property
    def on_conflict_upsert(self) -> SupportLevel:
        """
        ON CONFLICT upsert support level.
        """
    @on_conflict_upsert.setter
    def on_conflict_upsert(self, arg0: SupportLevel) -> None: ...

    @property
    def out_of_band_cancel(self) -> SupportLevel:
        """
        Out-of-band query cancellation support level.
        """
    @out_of_band_cancel.setter
    def out_of_band_cancel(self, arg0: SupportLevel) -> None: ...

    @property
    def pg_advisory_locks(self) -> SupportLevel:
        """
        PostgreSQL advisory locks support level.
        """
    @pg_advisory_locks.setter
    def pg_advisory_locks(self, arg0: SupportLevel) -> None: ...

    @property
    def pg_arrays(self) -> SupportLevel:
        """
        PostgreSQL arrays support level.
        """
    @pg_arrays.setter
    def pg_arrays(self, arg0: SupportLevel) -> None: ...

    @property
    def pg_copy(self) -> SupportLevel:
        """
        PostgreSQL COPY support level.
        """
    @pg_copy.setter
    def pg_copy(self, arg0: SupportLevel) -> None: ...

    @property
    def pg_full_text_search(self) -> SupportLevel:
        """
        PostgreSQL full-text search support level.
        """
    @pg_full_text_search.setter
    def pg_full_text_search(self, arg0: SupportLevel) -> None: ...

    @property
    def pg_jsonb_operators(self) -> SupportLevel:
        """
        PostgreSQL JSONB operators support level.
        """
    @pg_jsonb_operators.setter
    def pg_jsonb_operators(self, arg0: SupportLevel) -> None: ...

    @property
    def prepared_statements(self) -> SupportLevel:
        """
        Prepared statement support level.
        """
    @prepared_statements.setter
    def prepared_statements(self, arg0: SupportLevel) -> None: ...

    @property
    def read_only(self) -> bool:
        """
        Whether the connection is read-only.
        """
    @read_only.setter
    def read_only(self, arg0: bool) -> None: ...

    @property
    def returning(self) -> SupportLevel:
        """
        RETURNING support level.
        """
    @returning.setter
    def returning(self, arg0: SupportLevel) -> None: ...

    @property
    def row_lock_for_update(self) -> SupportLevel:
        """
        SELECT ... FOR UPDATE support level.
        """
    @row_lock_for_update.setter
    def row_lock_for_update(self, arg0: SupportLevel) -> None: ...

    @property
    def row_lock_skip_locked(self) -> SupportLevel:
        """
        SELECT ... FOR UPDATE SKIP LOCKED support level.
        """
    @row_lock_skip_locked.setter
    def row_lock_skip_locked(self, arg0: SupportLevel) -> None: ...

    @property
    def savepoints(self) -> SupportLevel:
        """
        SAVEPOINT support level.
        """
    @savepoints.setter
    def savepoints(self, arg0: SupportLevel) -> None: ...

    @property
    def sqlite_change_hooks(self) -> SupportLevel:
        """
        SQLite change hook support level.
        """
    @sqlite_change_hooks.setter
    def sqlite_change_hooks(self, arg0: SupportLevel) -> None: ...

    @property
    def sqlite_fts5(self) -> SupportLevel:
        """
        SQLite FTS5 support level.
        """
    @sqlite_fts5.setter
    def sqlite_fts5(self, arg0: SupportLevel) -> None: ...

    @property
    def sqlite_incremental_blob_io(self) -> SupportLevel:
        """
        SQLite incremental BLOB I/O support level.
        """
    @sqlite_incremental_blob_io.setter
    def sqlite_incremental_blob_io(self, arg0: SupportLevel) -> None: ...

    @property
    def sqlite_pragmas(self) -> SupportLevel:
        """
        SQLite typed PRAGMA support level.
        """
    @sqlite_pragmas.setter
    def sqlite_pragmas(self, arg0: SupportLevel) -> None: ...

    @property
    def version_number(self) -> int:
        """
        Numeric engine version.
        """
    @version_number.setter
    def version_number(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

class BackendFeature:
    """
    Capabilities queried on a backend connection.

    Members:

      RETURNING

      ON_CONFLICT_UPSERT

      SAVEPOINTS

      FOREIGN_KEYS

      NULLS_ORDERING

      IS_DISTINCT_FROM

      CASE_INSENSITIVE_LIKE

      ROW_LOCK_FOR_UPDATE

      ROW_LOCK_SKIP_LOCKED

      PG_FULL_TEXT_SEARCH

      PG_JSONB_OPERATORS

      PG_ARRAYS

      PG_COPY

      PG_ADVISORY_LOCKS

      SQLITE_INCREMENTAL_BLOB_IO

      SQLITE_FTS5

      SQLITE_PRAGMAS

      SQLITE_CHANGE_HOOKS

      PREPARED_STATEMENTS

      OUT_OF_BAND_CANCEL
    """

    CASE_INSENSITIVE_LIKE: typing.ClassVar[BackendFeature]
    FOREIGN_KEYS: typing.ClassVar[BackendFeature]
    IS_DISTINCT_FROM: typing.ClassVar[BackendFeature]
    NULLS_ORDERING: typing.ClassVar[BackendFeature]
    ON_CONFLICT_UPSERT: typing.ClassVar[BackendFeature]
    OUT_OF_BAND_CANCEL: typing.ClassVar[BackendFeature]
    PG_ADVISORY_LOCKS: typing.ClassVar[BackendFeature]
    PG_ARRAYS: typing.ClassVar[BackendFeature]
    PG_COPY: typing.ClassVar[BackendFeature]
    PG_FULL_TEXT_SEARCH: typing.ClassVar[BackendFeature]
    PG_JSONB_OPERATORS: typing.ClassVar[BackendFeature]
    PREPARED_STATEMENTS: typing.ClassVar[BackendFeature]
    RETURNING: typing.ClassVar[BackendFeature]
    ROW_LOCK_FOR_UPDATE: typing.ClassVar[BackendFeature]
    ROW_LOCK_SKIP_LOCKED: typing.ClassVar[BackendFeature]
    SAVEPOINTS: typing.ClassVar[BackendFeature]
    SQLITE_CHANGE_HOOKS: typing.ClassVar[BackendFeature]
    SQLITE_FTS5: typing.ClassVar[BackendFeature]
    SQLITE_INCREMENTAL_BLOB_IO: typing.ClassVar[BackendFeature]
    SQLITE_PRAGMAS: typing.ClassVar[BackendFeature]
    __members__: typing.ClassVar[dict[str, BackendFeature]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class ColumnSchema:
    """
    Portable table column definition.
    """

    def __init__(
        self,
        name: str,
        type: LogicalType = ...,
        nullable: bool = False,
        primary_key: bool = False,
        auto_increment: bool = False,
        unique: bool = False,
        default_value: SqlValue | None = None,
        default_now: bool = False,
    ) -> None:
        """
        Create a portable column schema.
        """

    @property
    def auto_increment(self) -> bool:
        """
        Whether the column auto-increments.
        """
    @auto_increment.setter
    def auto_increment(self, arg0: bool) -> None: ...

    @property
    def default_now(self) -> bool:
        """
        Whether default is CURRENT_TIMESTAMP.
        """
    @default_now.setter
    def default_now(self, arg0: bool) -> None: ...

    @property
    def default_value(self) -> SqlValue | None:
        """
        Optional constant default SqlValue.
        """
    @default_value.setter
    def default_value(self, arg0: SqlValue | None) -> None: ...

    @property
    def name(self) -> str:
        """
        Column name.
        """
    @name.setter
    def name(self, arg0: str) -> None: ...

    @property
    def nullable(self) -> bool:
        """
        Whether NULL is allowed.
        """
    @nullable.setter
    def nullable(self, arg0: bool) -> None: ...

    @property
    def primary_key(self) -> bool:
        """
        Whether this column is the primary key.
        """
    @primary_key.setter
    def primary_key(self, arg0: bool) -> None: ...

    @property
    def type(self) -> LogicalType:
        """
        Logical column type.
        """
    @type.setter
    def type(self, arg0: LogicalType) -> None: ...

    @property
    def unique(self) -> bool:
        """
        Whether values must be unique.
        """
    @unique.setter
    def unique(self, arg0: bool) -> None: ...

class CompiledPlan:
    """
    Dialect-compiled relational plan carrying RELATIONAL_COMPILER provenance.
    """

    @property
    def dialect(self) -> Dialect:
        """
        Target dialect.
        """

    @property
    def required_features(self) -> list[BackendFeature]:
        """
        Backend features required by this plan.
        """

    @property
    def result_columns(self) -> list[str]:
        """
        Result column names.
        """

    @property
    def statements(self) -> list[SqlQuery]:
        """
        Compiled SqlQuery statements.
        """

class ConflictAction:
    """
    INSERT ON CONFLICT resolution action.

    Members:

      ERROR

      DO_NOTHING

      DO_UPDATE
    """

    DO_NOTHING: typing.ClassVar[ConflictAction]
    DO_UPDATE: typing.ClassVar[ConflictAction]
    ERROR: typing.ClassVar[ConflictAction]
    __members__: typing.ClassVar[dict[str, ConflictAction]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class DeleteSpec:
    """
    Portable DELETE specification.
    """

    def __init__(
        self,
        table: str,
        where: Expr | None = None,
        returning: collections.abc.Sequence[str] = [],
    ) -> None:
        """
        Create a portable DELETE specification.
        """

    @property
    def returning(self) -> list[str]:
        """
        RETURNING column list.
        """
    @returning.setter
    def returning(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def table(self) -> str:
        """
        Target table.
        """
    @table.setter
    def table(self, arg0: str) -> None: ...

    @property
    def where(self) -> Expr | None:
        """
        Optional WHERE predicate.
        """
    @where.setter
    def where(self, arg0: Expr | None) -> None: ...

class Dialect:
    """
    Target SQL backend dialect.

    Members:

      SQLITE

      POSTGRES
    """

    POSTGRES: typing.ClassVar[Dialect]
    SQLITE: typing.ClassVar[Dialect]
    __members__: typing.ClassVar[dict[str, Dialect]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class DropIndexOp:
    """
    Portable DROP INDEX migration op.
    """

    def __init__(self, name: str, if_exists: bool = True) -> None:
        """
        Create a DROP INDEX migration op.
        """

    @property
    def if_exists(self) -> bool:
        """
        Emit IF EXISTS.
        """
    @if_exists.setter
    def if_exists(self, arg0: bool) -> None: ...

    @property
    def name(self) -> str:
        """
        Index name.
        """
    @name.setter
    def name(self, arg0: str) -> None: ...

class DropTableOp:
    """
    Portable DROP TABLE migration op.
    """

    def __init__(
        self, name: str, if_exists: bool = True, cascade: bool = False
    ) -> None:
        """
        Create a DROP TABLE migration op.
        """

    @property
    def cascade(self) -> bool:
        """
        Emit CASCADE when supported.
        """
    @cascade.setter
    def cascade(self, arg0: bool) -> None: ...

    @property
    def if_exists(self) -> bool:
        """
        Emit IF EXISTS.
        """
    @if_exists.setter
    def if_exists(self, arg0: bool) -> None: ...

    @property
    def name(self) -> str:
        """
        Table name.
        """
    @name.setter
    def name(self, arg0: str) -> None: ...

class ExecutionPolicy:
    """
    Policy governing which query provenances a connection accepts.

    Members:

      COMPILE_TIME_ONLY

      ALLOW_PYTHON_TEMPLATES

      STRICT_CATALOGUE
    """

    ALLOW_PYTHON_TEMPLATES: typing.ClassVar[ExecutionPolicy]
    COMPILE_TIME_ONLY: typing.ClassVar[ExecutionPolicy]
    STRICT_CATALOGUE: typing.ClassVar[ExecutionPolicy]
    __members__: typing.ClassVar[dict[str, ExecutionPolicy]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class ExplicitRawSql:
    """
    Explicit escape hatch for intentional user-authored raw SQL.
    """

    @staticmethod
    def unsafe_from_user_script(
        sql: str, params: collections.abc.Sequence[SqlValue] = []
    ) -> ExplicitRawSql:
        """
        Create an ExplicitRawSql from user-authored SQL text.
        """

    @property
    def params(self) -> list[SqlValue]:
        """
        Ordered bound parameters.
        """

    @property
    def sql(self) -> str:
        """
        Raw SQL text.
        """

class Expr:
    """
    Portable backend-neutral relational expression AST node.
    """

    @staticmethod
    def add(lhs: Expr, rhs: Expr) -> Expr:
        """
        Arithmetic addition (+).
        """

    @staticmethod
    def and_(lhs: Expr, rhs: Expr) -> Expr:
        """
        Logical AND.
        """

    @staticmethod
    def coalesce(args: collections.abc.Sequence[Expr]) -> Expr:
        """
        COALESCE(a, b, ...) expression.
        """

    @staticmethod
    def col(column: str) -> Expr:
        """
        Reference an unqualified column.
        """

    @staticmethod
    def concat(lhs: Expr, rhs: Expr) -> Expr:
        """
        String concatenation (||).
        """

    @staticmethod
    def count(operand: Expr, distinct: bool = False) -> Expr:
        """
        COUNT([DISTINCT] expr) aggregate.
        """

    @staticmethod
    def count_all() -> Expr:
        """
        COUNT(*) aggregate.
        """

    @staticmethod
    def eq(lhs: Expr, rhs: Expr) -> Expr:
        """
        Equality comparison (=).
        """

    @staticmethod
    def extension(
        kind: str,
        fragment: SqlQuery,
        required_features: collections.abc.Sequence[BackendFeature] = [],
        required_dialect: Dialect | None = None,
    ) -> Expr:
        """
        Open custom/backend-specific trusted relational expression.
        """

    @staticmethod
    def ge(lhs: Expr, rhs: Expr) -> Expr:
        """
        Greater-than-or-equal comparison (>=).
        """

    @staticmethod
    def gt(lhs: Expr, rhs: Expr) -> Expr:
        """
        Greater-than comparison (>).
        """

    @staticmethod
    def ilike(lhs: Expr, rhs: Expr) -> Expr:
        """
        Case-insensitive LIKE / ILIKE pattern match.
        """

    @staticmethod
    def in_list(
        lhs: Expr,
        values: collections.abc.Sequence[SqlValue],
        negated: bool = False,
    ) -> Expr:
        """
        IN (...) / NOT IN (...) list predicate.
        """

    @staticmethod
    def is_distinct_from(lhs: Expr, rhs: Expr) -> Expr:
        """
        NULL-safe inequality (IS DISTINCT FROM).
        """

    @staticmethod
    def is_not_distinct_from(lhs: Expr, rhs: Expr) -> Expr:
        """
        NULL-safe equality (IS NOT DISTINCT FROM).
        """

    @staticmethod
    def is_not_null(operand: Expr) -> Expr:
        """
        IS NOT NULL predicate.
        """

    @staticmethod
    def is_null(operand: Expr) -> Expr:
        """
        IS NULL predicate.
        """

    @staticmethod
    def le(lhs: Expr, rhs: Expr) -> Expr:
        """
        Less-than-or-equal comparison (<=).
        """

    @staticmethod
    def like(lhs: Expr, rhs: Expr) -> Expr:
        """
        LIKE pattern match.
        """

    @staticmethod
    def lower(operand: Expr) -> Expr:
        """
        LOWER(expr) function.
        """

    @staticmethod
    def lt(lhs: Expr, rhs: Expr) -> Expr:
        """
        Less-than comparison (<).
        """

    @staticmethod
    def max(operand: Expr) -> Expr:
        """
        MAX(expr) aggregate.
        """

    @staticmethod
    def min(operand: Expr) -> Expr:
        """
        MIN(expr) aggregate.
        """

    @staticmethod
    def ne(lhs: Expr, rhs: Expr) -> Expr:
        """
        Inequality comparison (<>).
        """

    @staticmethod
    def not_(operand: Expr) -> Expr:
        """
        Logical NOT.
        """

    @staticmethod
    def now() -> Expr:
        """
        CURRENT_TIMESTAMP expression.
        """

    @staticmethod
    def or_(lhs: Expr, rhs: Expr) -> Expr:
        """
        Logical OR.
        """

    @staticmethod
    def pg_fts_match(
        ts_config: str, columns: collections.abc.Sequence[Expr], query_text: str
    ) -> Expr:
        """
        PostgreSQL full-text search extension expression.
        """

    @staticmethod
    def pg_jsonb_contains(lhs: Expr, json_text: str) -> Expr:
        """
        PostgreSQL JSONB @> containment extension expression.
        """

    @staticmethod
    def qualified_col(alias: str, column: str) -> Expr:
        """
        Reference a table-alias-qualified column.
        """

    @staticmethod
    def sqlite_fts5_match(table_name: str, match_query: str) -> Expr:
        """
        SQLite FTS5 MATCH extension expression.
        """

    @staticmethod
    def sub(lhs: Expr, rhs: Expr) -> Expr:
        """
        Arithmetic subtraction (-).
        """

    @staticmethod
    def sum(operand: Expr) -> Expr:
        """
        SUM(expr) aggregate.
        """

    @staticmethod
    def val(value: SqlValue) -> Expr:
        """
        Create a bound scalar literal expression.
        """

class ForeignKeyAction:
    """
    Foreign key ON DELETE / ON UPDATE action.

    Members:

      NO_ACTION

      RESTRICT

      CASCADE

      SET_NULL
    """

    CASCADE: typing.ClassVar[ForeignKeyAction]
    NO_ACTION: typing.ClassVar[ForeignKeyAction]
    RESTRICT: typing.ClassVar[ForeignKeyAction]
    SET_NULL: typing.ClassVar[ForeignKeyAction]
    __members__: typing.ClassVar[dict[str, ForeignKeyAction]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class ForeignKeySpec:
    """
    Portable foreign key constraint.
    """

    def __init__(
        self,
        columns: collections.abc.Sequence[str],
        ref_table: str,
        ref_columns: collections.abc.Sequence[str],
        on_delete: ForeignKeyAction = ...,
        on_update: ForeignKeyAction = ...,
    ) -> None:
        """
        Create a foreign key specification.
        """

    @property
    def columns(self) -> list[str]:
        """
        Local column names.
        """
    @columns.setter
    def columns(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def on_delete(self) -> ForeignKeyAction:
        """
        ON DELETE action.
        """
    @on_delete.setter
    def on_delete(self, arg0: ForeignKeyAction) -> None: ...

    @property
    def on_update(self) -> ForeignKeyAction:
        """
        ON UPDATE action.
        """
    @on_update.setter
    def on_update(self, arg0: ForeignKeyAction) -> None: ...

    @property
    def ref_columns(self) -> list[str]:
        """
        Referenced column names.
        """
    @ref_columns.setter
    def ref_columns(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def ref_table(self) -> str:
        """
        Referenced table name.
        """
    @ref_table.setter
    def ref_table(self, arg0: str) -> None: ...

class Identifier:
    """
    Single validated, safely-quotable SQL identifier.
    """

    __hash__: None = None  # pyright: ignore[reportIncompatibleMethodOverride]
    @staticmethod
    def create(name: str) -> Identifier:
        """
        Create a validated SQL identifier.
        """

    def __eq__(self, other: object) -> bool:
        """
        Compare two identifiers for equality.
        """

    def __init__(self, name: str) -> None:
        """
        Create a validated SQL identifier.
        """

    def __repr__(self) -> str:
        """
        Return a debug representation.
        """

    def __str__(self) -> str:
        """
        Return the double-quoted SQL identifier.
        """

    def quote(self) -> str:
        """
        Return the double-quoted SQL identifier.
        """

    @property
    def name(self) -> str:
        """
        Unquoted identifier name.
        """

class IndexSchema:
    """
    Portable CREATE INDEX spec.
    """

    def __init__(
        self,
        name: str,
        table: str,
        columns: collections.abc.Sequence[str],
        unique: bool = False,
        if_not_exists: bool = True,
    ) -> None:
        """
        Create a portable index schema.
        """

    @property
    def columns(self) -> list[str]:
        """
        Indexed columns.
        """
    @columns.setter
    def columns(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def if_not_exists(self) -> bool:
        """
        Emit IF NOT EXISTS.
        """
    @if_not_exists.setter
    def if_not_exists(self, arg0: bool) -> None: ...

    @property
    def name(self) -> str:
        """
        Index name.
        """
    @name.setter
    def name(self, arg0: str) -> None: ...

    @property
    def table(self) -> str:
        """
        Target table.
        """
    @table.setter
    def table(self, arg0: str) -> None: ...

    @property
    def unique(self) -> bool:
        """
        Whether the index enforces uniqueness.
        """
    @unique.setter
    def unique(self, arg0: bool) -> None: ...

class InsertSpec:
    """
    Portable INSERT specification.
    """

    def __init__(
        self,
        table: str,
        columns: collections.abc.Sequence[str] = [],
        rows: collections.abc.Sequence[collections.abc.Sequence[SqlValue]] = [],
        on_conflict: ConflictAction = ...,
        conflict_columns: collections.abc.Sequence[str] = [],
        update_columns: collections.abc.Sequence[str] = [],
        returning: collections.abc.Sequence[str] = [],
    ) -> None:
        """
        Create a portable INSERT specification.
        """

    @property
    def columns(self) -> list[str]:
        """
        Column names.
        """
    @columns.setter
    def columns(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def conflict_columns(self) -> list[str]:
        """
        Conflict target columns.
        """
    @conflict_columns.setter
    def conflict_columns(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def on_conflict(self) -> ConflictAction:
        """
        ON CONFLICT resolution.
        """
    @on_conflict.setter
    def on_conflict(self, arg0: ConflictAction) -> None: ...

    @property
    def returning(self) -> list[str]:
        """
        RETURNING column list.
        """
    @returning.setter
    def returning(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def rows(self) -> list[list[SqlValue]]:
        """
        Rows of SqlValues.
        """
    @rows.setter
    def rows(
        self, arg0: collections.abc.Sequence[collections.abc.Sequence[SqlValue]]
    ) -> None: ...

    @property
    def table(self) -> str:
        """
        Target table.
        """
    @table.setter
    def table(self, arg0: str) -> None: ...

    @property
    def update_columns(self) -> list[str]:
        """
        Columns updated on conflict.
        """
    @update_columns.setter
    def update_columns(self, arg0: collections.abc.Sequence[str]) -> None: ...

class JoinClause:
    """
    SELECT JOIN clause.
    """

    def __init__(
        self,
        kind: JoinKind,
        table: str,
        alias: str | None = None,
        on: Expr | None = None,
    ) -> None:
        """
        Create a JOIN clause.
        """

    @property
    def alias(self) -> str | None:
        """
        Optional table alias.
        """
    @alias.setter
    def alias(self, arg0: str | None) -> None: ...

    @property
    def kind(self) -> JoinKind:
        """
        Join kind.
        """
    @kind.setter
    def kind(self, arg0: JoinKind) -> None: ...

    @property
    def on(self) -> Expr | None:
        """
        Join ON predicate.
        """
    @on.setter
    def on(self, arg0: Expr | None) -> None: ...

    @property
    def table(self) -> str:
        """
        Target table.
        """
    @table.setter
    def table(self, arg0: str) -> None: ...

class JoinKind:
    """
    Relational JOIN kind.

    Members:

      INNER

      LEFT

      RIGHT
    """

    INNER: typing.ClassVar[JoinKind]
    LEFT: typing.ClassVar[JoinKind]
    RIGHT: typing.ClassVar[JoinKind]
    __members__: typing.ClassVar[dict[str, JoinKind]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class LogicalType:
    """
    Portable logical scalar/column type.

    Members:

      NULL

      BOOL

      INT64

      DOUBLE

      TEXT

      BLOB

      UUID

      TIMESTAMP_MICROS

      JSON
    """

    BLOB: typing.ClassVar[LogicalType]
    BOOL: typing.ClassVar[LogicalType]
    DOUBLE: typing.ClassVar[LogicalType]
    INT64: typing.ClassVar[LogicalType]
    JSON: typing.ClassVar[LogicalType]
    NULL: typing.ClassVar[LogicalType]
    TEXT: typing.ClassVar[LogicalType]
    TIMESTAMP_MICROS: typing.ClassVar[LogicalType]
    UUID: typing.ClassVar[LogicalType]
    __members__: typing.ClassVar[dict[str, LogicalType]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class NullsOrder:
    """
    NULLS FIRST/LAST ordering.

    Members:

      DEFAULT

      FIRST

      LAST
    """

    DEFAULT: typing.ClassVar[NullsOrder]
    FIRST: typing.ClassVar[NullsOrder]
    LAST: typing.ClassVar[NullsOrder]
    __members__: typing.ClassVar[dict[str, NullsOrder]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class OrderByItem:
    """
    SELECT ORDER BY item.
    """

    def __init__(
        self, expr: Expr, desc: bool = False, nulls: NullsOrder = ...
    ) -> None:
        """
        Create an ORDER BY item.
        """

    @property
    def desc(self) -> bool:
        """
        Whether to sort DESC.
        """
    @desc.setter
    def desc(self, arg0: bool) -> None: ...

    @property
    def expr(self) -> Expr:
        """
        Sort key expression.
        """
    @expr.setter
    def expr(self, arg0: Expr) -> None: ...

    @property
    def nulls(self) -> NullsOrder:
        """
        NULLS ordering.
        """
    @nulls.setter
    def nulls(self, arg0: NullsOrder) -> None: ...

class PgCopyFormat:
    """
    PostgreSQL COPY FROM STDIN input format.

    Members:

      AUTO

      TEXT

      CSV
    """

    AUTO: typing.ClassVar[PgCopyFormat]
    CSV: typing.ClassVar[PgCopyFormat]
    TEXT: typing.ClassVar[PgCopyFormat]
    __members__: typing.ClassVar[dict[str, PgCopyFormat]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class PgTextArray:
    """
    PostgreSQL text[] array carrier using C++ BackendEncoder<PostgresTag, PgTextArray> and Reader<PgTextArray>.
    """

    __hash__: None = None  # pyright: ignore[reportIncompatibleMethodOverride]
    @staticmethod
    def a11_sql_read(ctx: typing.Any) -> PgTextArray:
        """
        Decode this native C++ type using its C++ a11::sql Reader/ADL hook.
        """

    def __eq__(self, other: object) -> bool:
        """
        Compare two PgTextArray instances for equality.
        """

    @typing.overload
    def __init__(self) -> None:
        """
        Construct an empty PostgreSQL text[] value.
        """
    @typing.overload
    def __init__(self, elements: collections.abc.Sequence[str]) -> None:
        """
        Construct a PostgreSQL text[] value from a list of strings.
        """

    def __len__(self) -> int:
        """
        Number of elements in the array.
        """

    def __repr__(self) -> str:
        """
        Return a debug representation.
        """

    def a11_sql_bind(self, ctx: typing.Any) -> None:
        """
        Bind this PgTextArray using C++ BackendEncoder<PostgresTag, PgTextArray>.
        """

    def to_sql_value(self) -> SqlValue:
        """
        Encode this text[] value as a PostgreSQL backend-encoded SqlValue.
        """

    @property
    def elements(self) -> list[str]:
        """
        String elements of the PostgreSQL text[] array.
        """
    @elements.setter
    def elements(self, arg0: collections.abc.Sequence[str]) -> None: ...

class PostgresExtension:
    """
    Typed PostgreSQL-only extension view over a PostgresPool or active PostgresTransaction.
    """

    def advisory_lock(
        self,
        key: typing.SupportsInt | typing.SupportsIndex,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Acquire a session-level PostgreSQL advisory lock.
        """

    def advisory_unlock(
        self,
        key: typing.SupportsInt | typing.SupportsIndex,
        options: QueryOptions | None = None,
    ) -> bool:
        """
        Release a session-level PostgreSQL advisory lock.
        """

    def advisory_xact_lock(
        self,
        key: typing.SupportsInt | typing.SupportsIndex,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Acquire a transaction-scoped PostgreSQL advisory lock.
        """

    def copy_from_stdin(
        self,
        table_name: str,
        columns: collections.abc.Sequence[str],
        payload: str,
        format: PgCopyFormat = ...,
        options: QueryOptions | None = None,
    ) -> int:
        """
        Bulk-load rows via PGWire v3 COPY FROM STDIN.
        """

    def try_advisory_lock(
        self,
        key: typing.SupportsInt | typing.SupportsIndex,
        options: QueryOptions | None = None,
    ) -> bool:
        """
        Try to acquire a session-level PostgreSQL advisory lock without blocking.
        """

    def try_advisory_xact_lock(
        self,
        key: typing.SupportsInt | typing.SupportsIndex,
        options: QueryOptions | None = None,
    ) -> bool:
        """
        Try to acquire a transaction-scoped PostgreSQL advisory lock without blocking.
        """

class PostgresOptions:
    """
    Configuration for opening a fiber-safe native PostgresPool.
    """

    def __init__(
        self,
        host: str = "127.0.0.1",
        port: typing.SupportsInt | typing.SupportsIndex = 5432,
        user: str = "postgres",
        password: str = "",
        database: str = "postgres",
        schema: str = "",
        application_name: str = "a11-sql",
        ssl_mode: str = "",
        connect_timeout_ms: typing.SupportsInt | typing.SupportsIndex = 10000,
        io_timeout_ms: typing.SupportsInt | typing.SupportsIndex = 10000,
        pool_size: typing.SupportsInt | typing.SupportsIndex = 6,
        max_pipeline_depth: typing.SupportsInt | typing.SupportsIndex = 16,
        io_loops: typing.SupportsInt | typing.SupportsIndex = 1,
        use_shared_uv_loop: bool = True,
        statement_cache_capacity: (
            typing.SupportsInt | typing.SupportsIndex
        ) = 256,
        policy: ExecutionPolicy = ...,
        catalogue: ApprovedCatalogue | None = None,
        allow_explicit_raw_sql: bool = False,
    ) -> None:
        """
        Create PostgreSQL pool options.
        """

    @property
    def allow_explicit_raw_sql(self) -> bool:
        """
        Allow ExplicitRawSql escape hatch on this pool.
        """
    @allow_explicit_raw_sql.setter
    def allow_explicit_raw_sql(self, arg0: bool) -> None: ...

    @property
    def application_name(self) -> str:
        """
        Client application_name startup parameter.
        """
    @application_name.setter
    def application_name(self, arg0: str) -> None: ...

    @property
    def catalogue(self) -> ApprovedCatalogue | None:
        """
        Optional ApprovedCatalogue for STRICT_CATALOGUE policy.
        """
    @catalogue.setter
    def catalogue(self, arg0: ApprovedCatalogue | None) -> None: ...

    @property
    def connect_timeout_ms(self) -> int:
        """
        TCP/TLS/auth connect timeout in milliseconds.
        """
    @connect_timeout_ms.setter
    def connect_timeout_ms(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def database(self) -> str:
        """
        Target PostgreSQL database name.
        """
    @database.setter
    def database(self, arg0: str) -> None: ...

    @property
    def host(self) -> str:
        """
        PostgreSQL server hostname or IP address.
        """
    @host.setter
    def host(self, arg0: str) -> None: ...

    @property
    def io_loops(self) -> int:
        """
        Number of dedicated libuv I/O shards when not using the shared loop.
        """
    @io_loops.setter
    def io_loops(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def io_timeout_ms(self) -> int:
        """
        Default I/O timeout in milliseconds.
        """
    @io_timeout_ms.setter
    def io_timeout_ms(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def max_pipeline_depth(self) -> int:
        """
        Maximum pipelined Extended Query requests per socket.
        """
    @max_pipeline_depth.setter
    def max_pipeline_depth(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def password(self) -> str:
        """
        PostgreSQL authentication password.
        """
    @password.setter
    def password(self, arg0: str) -> None: ...

    @property
    def policy(self) -> ExecutionPolicy:
        """
        Query provenance execution policy.
        """
    @policy.setter
    def policy(self, arg0: ExecutionPolicy) -> None: ...

    @property
    def pool_size(self) -> int:
        """
        Maximum pooled PostgreSQL connections.
        """
    @pool_size.setter
    def pool_size(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def port(self) -> int:
        """
        PostgreSQL server TCP port.
        """
    @port.setter
    def port(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None: ...

    @property
    def schema(self) -> str:
        """
        Optional initial search_path schema.
        """
    @schema.setter
    def schema(self, arg0: str) -> None: ...

    @property
    def ssl_mode(self) -> str:
        """
        TLS mode ('', 'disable', 'prefer', 'require', 'verify-ca', 'verify-full').
        """
    @ssl_mode.setter
    def ssl_mode(self, arg0: str) -> None: ...

    @property
    def statement_cache_capacity(self) -> int:
        """
        Per-connection prepared statement LRU cache capacity.
        """
    @statement_cache_capacity.setter
    def statement_cache_capacity(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def use_shared_uv_loop(self) -> bool:
        """
        Whether to share A11's global libuv executor loop.
        """
    @use_shared_uv_loop.setter
    def use_shared_uv_loop(self, arg0: bool) -> None: ...

    @property
    def user(self) -> str:
        """
        PostgreSQL authentication username.
        """
    @user.setter
    def user(self, arg0: str) -> None: ...

class PostgresPool:
    """
    Fiber-safe, event-driven, pipelined native PostgreSQL connection pool.
    """

    @staticmethod
    def open(options: PostgresOptions = ...) -> PostgresPool:
        """
        Create a PostgreSQL connection pool with the given PostgresOptions.
        """

    def apply_migration(
        self,
        op: TableSchema | AddColumnOp | IndexSchema | DropIndexOp | DropTableOp,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Apply a portable MigrationOp.
        """

    def begin(self, options: TxOptions = ...) -> PostgresTransaction:
        """
        Begin a pinned PostgreSQL transaction.
        """

    def close(self) -> None:
        """
        Close all pooled PostgreSQL connections.
        """

    def delete(
        self, spec: DeleteSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable DeleteSpec.
        """

    def execute(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> int:
        """
        Execute a structured SqlQuery and return affected rows.
        """

    def execute_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> int:
        """
        Execute an ExplicitRawSql statement (only when explicitly enabled).
        """

    def extension(self) -> PostgresExtension:
        """
        Access PostgreSQL-exclusive typed extensions on this pool.
        """

    def insert(
        self, spec: InsertSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable InsertSpec.
        """

    def ping(self) -> None:
        """
        Verify connectivity to PostgreSQL.
        """

    def prepare(self, template_query: SqlQuery) -> SqlPreparedStatement:
        """
        Prepare a reusable statement bound to this pool.
        """

    def prewarm(
        self, count: typing.SupportsInt | typing.SupportsIndex = 4
    ) -> None:
        """
        Asynchronously pre-warm up to `count` pooled connections.
        """

    def query(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a structured SqlQuery and materialize its rows.
        """

    def query_one(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow:
        """
        Execute a SqlQuery expecting exactly one row.
        """

    def query_optional(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow | None:
        """
        Execute a SqlQuery expecting zero or one row.
        """

    def query_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute an ExplicitRawSql query (only when explicitly enabled).
        """

    def query_rows(
        self,
        query: SqlQuery,
        on_row: collections.abc.Callable,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Stream rows from a SqlQuery to `on_row`.
        """

    def select(
        self, spec: SelectSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable SelectSpec.
        """

    def update(
        self, spec: UpdateSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable UpdateSpec.
        """

    @property
    def capabilities(self) -> BackendCapabilities:
        """
        Backend capabilities for this pool.
        """

    @property
    def dialect(self) -> Dialect:
        """
        Target SQL dialect (POSTGRES).
        """

    @property
    def policy(self) -> ExecutionPolicy:
        """
        Active query provenance ExecutionPolicy.
        """

class PostgresTransaction:
    """
    Pinned RAII PostgreSQL transaction supporting Commit, Rollback, Savepoints, and PostgreSQL extensions.
    """

    def apply_migration(
        self,
        op: TableSchema | AddColumnOp | IndexSchema | DropIndexOp | DropTableOp,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Apply a portable MigrationOp.
        """

    def commit(self) -> None:
        """
        Commit the transaction.
        """

    def delete(
        self, spec: DeleteSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable DeleteSpec.
        """

    def execute(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> int:
        """
        Execute a structured SqlQuery and return affected rows.
        """

    def execute_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> int:
        """
        Execute an ExplicitRawSql statement (only when explicitly enabled).
        """

    def extension(self) -> PostgresExtension:
        """
        Access PostgreSQL-exclusive extensions pinned to this transaction.
        """

    def insert(
        self, spec: InsertSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable InsertSpec.
        """

    def prepare(self, template_query: SqlQuery) -> SqlPreparedStatement:
        """
        Prepare a reusable statement inside this transaction.
        """

    def query(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a structured SqlQuery and materialize its rows.
        """

    def query_one(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow:
        """
        Execute a SqlQuery expecting exactly one row.
        """

    def query_optional(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow | None:
        """
        Execute a SqlQuery expecting zero or one row.
        """

    def query_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute an ExplicitRawSql query (only when explicitly enabled).
        """

    def query_rows(
        self,
        query: SqlQuery,
        on_row: collections.abc.Callable,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Stream rows from a SqlQuery to `on_row`.
        """

    def release_savepoint(self, name: str) -> None:
        """
        Release a named savepoint.
        """

    def rollback(self) -> None:
        """
        Roll back the transaction.
        """

    def rollback_to_savepoint(self, name: str) -> None:
        """
        Roll back to a named savepoint.
        """

    def savepoint(self, name: str) -> None:
        """
        Create a named savepoint.
        """

    def select(
        self, spec: SelectSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable SelectSpec.
        """

    def update(
        self, spec: UpdateSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable UpdateSpec.
        """

    @property
    def active(self) -> bool:
        """
        Whether the transaction is still active.
        """

    @property
    def capabilities(self) -> BackendCapabilities:
        """
        Backend capabilities.
        """

    @property
    def dialect(self) -> Dialect:
        """
        Target SQL dialect (POSTGRES).
        """

    @property
    def policy(self) -> ExecutionPolicy:
        """
        Execution policy.
        """

class Projection:
    """
    SELECT projection item.
    """

    def __init__(self, expr: Expr, alias: str | None = None) -> None:
        """
        Create a SELECT projection item.
        """

    @property
    def alias(self) -> str | None:
        """
        Optional column alias.
        """
    @alias.setter
    def alias(self, arg0: str | None) -> None: ...

    @property
    def expr(self) -> Expr:
        """
        Projected expression.
        """
    @expr.setter
    def expr(self, arg0: Expr) -> None: ...

class Provenance:
    """
    Origin provenance of SQL syntax.

    Members:

      COMPILE_TIME

      RELATIONAL_COMPILER

      APPROVED_CATALOGUE

      PYTHON_TEMPLATE

      EXPLICIT_RAW
    """

    APPROVED_CATALOGUE: typing.ClassVar[Provenance]
    COMPILE_TIME: typing.ClassVar[Provenance]
    EXPLICIT_RAW: typing.ClassVar[Provenance]
    PYTHON_TEMPLATE: typing.ClassVar[Provenance]
    RELATIONAL_COMPILER: typing.ClassVar[Provenance]
    __members__: typing.ClassVar[dict[str, Provenance]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class QualifiedIdentifier:
    """
    Component-wise validated qualified SQL identifier (e.g. schema.table).
    """

    __hash__: None = None  # pyright: ignore[reportIncompatibleMethodOverride]
    @staticmethod
    def create(
        parts: collections.abc.Sequence[Identifier],
    ) -> QualifiedIdentifier:
        """
        Create a qualified SQL identifier from Identifier components.
        """

    def __eq__(self, other: object) -> bool:
        """
        Compare two qualified identifiers for equality.
        """

    def __init__(self, parts: collections.abc.Sequence[str]) -> None:
        """
        Create a qualified SQL identifier from component names.
        """

    def __repr__(self) -> str:
        """
        Return a debug representation.
        """

    def __str__(self) -> str:
        """
        Return the component-wise quoted SQL identifier.
        """

    def quote(self) -> str:
        """
        Return the component-wise double-quoted qualified SQL identifier.
        """

    @property
    def parts(self) -> list[Identifier]:
        """
        Component Identifier list.
        """

class QueryOptions:
    """
    Per-query execution limits and timeout.
    """

    def __init__(
        self,
        timeout_seconds: (
            typing.SupportsFloat | typing.SupportsIndex | None
        ) = None,
        max_rows: typing.SupportsInt | typing.SupportsIndex = 0,
        max_bytes: typing.SupportsInt | typing.SupportsIndex = 0,
    ) -> None:
        """
        Construct per-query execution options.
        """

    @property
    def max_bytes(self) -> int:
        """
        Maximum result bytes to read (0 = unlimited).
        """
    @max_bytes.setter
    def max_bytes(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def max_rows(self) -> int:
        """
        Maximum rows to read (0 = unlimited).
        """
    @max_rows.setter
    def max_rows(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def timeout_seconds(self) -> float | None:
        """
        Optional query timeout in seconds.
        """
    @timeout_seconds.setter
    def timeout_seconds(
        self, arg0: typing.SupportsFloat | typing.SupportsIndex | None
    ) -> None: ...

class RenderedQuery:
    """
    Dialect-rendered SQL statement text with ordered bound parameters.
    """

    @property
    def dialect(self) -> Dialect:
        """
        Target dialect.
        """

    @property
    def params(self) -> list[SqlValue]:
        """
        Ordered bound SqlValue parameters.
        """

    @property
    def provenance(self) -> Provenance:
        """
        Weakest provenance carried by the query.
        """

    @property
    def required_dialect(self) -> Dialect | None:
        """
        Optional dialect pinned by this query.
        """

    @property
    def required_features(self) -> list[BackendFeature]:
        """
        Backend features required by this query.
        """

    @property
    def sql(self) -> str:
        """
        Rendered SQL text.
        """

class RowLockMode:
    """
    SELECT row-locking mode.

    Members:

      NONE

      FOR_UPDATE

      FOR_UPDATE_SKIP_LOCKED

      FOR_SHARE
    """

    FOR_SHARE: typing.ClassVar[RowLockMode]
    FOR_UPDATE: typing.ClassVar[RowLockMode]
    FOR_UPDATE_SKIP_LOCKED: typing.ClassVar[RowLockMode]
    NONE: typing.ClassVar[RowLockMode]
    __members__: typing.ClassVar[dict[str, RowLockMode]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class SelectSpec:
    """
    Portable SELECT specification.
    """

    def __init__(
        self,
        table: str,
        alias: str | None = None,
        distinct: bool = False,
        projections: collections.abc.Sequence[Projection] = [],
        joins: collections.abc.Sequence[JoinClause] = [],
        where: Expr | None = None,
        group_by: collections.abc.Sequence[Expr] = [],
        having: Expr | None = None,
        order_by: collections.abc.Sequence[OrderByItem] = [],
        limit: typing.SupportsInt | typing.SupportsIndex | None = None,
        offset: typing.SupportsInt | typing.SupportsIndex | None = None,
        row_lock: RowLockMode = ...,
    ) -> None:
        """
        Create a portable SELECT specification.
        """

    @property
    def alias(self) -> str | None:
        """
        Optional table alias.
        """
    @alias.setter
    def alias(self, arg0: str | None) -> None: ...

    @property
    def distinct(self) -> bool:
        """
        SELECT DISTINCT.
        """
    @distinct.setter
    def distinct(self, arg0: bool) -> None: ...

    @property
    def group_by(self) -> list[Expr]:
        """
        GROUP BY keys.
        """
    @group_by.setter
    def group_by(self, arg0: collections.abc.Sequence[Expr]) -> None: ...

    @property
    def having(self) -> Expr | None:
        """
        Optional HAVING predicate.
        """
    @having.setter
    def having(self, arg0: Expr | None) -> None: ...

    @property
    def joins(self) -> list[JoinClause]:
        """
        JOIN clauses.
        """
    @joins.setter
    def joins(self, arg0: collections.abc.Sequence[JoinClause]) -> None: ...

    @property
    def limit(self) -> int | None:
        """
        Optional LIMIT.
        """
    @limit.setter
    def limit(
        self, arg0: typing.SupportsInt | typing.SupportsIndex | None
    ) -> None: ...

    @property
    def offset(self) -> int | None:
        """
        Optional OFFSET.
        """
    @offset.setter
    def offset(
        self, arg0: typing.SupportsInt | typing.SupportsIndex | None
    ) -> None: ...

    @property
    def order_by(self) -> list[OrderByItem]:
        """
        ORDER BY items.
        """
    @order_by.setter
    def order_by(self, arg0: collections.abc.Sequence[OrderByItem]) -> None: ...

    @property
    def projections(self) -> list[Projection]:
        """
        Selected projections.
        """
    @projections.setter
    def projections(
        self, arg0: collections.abc.Sequence[Projection]
    ) -> None: ...

    @property
    def row_lock(self) -> RowLockMode:
        """
        Row lock mode.
        """
    @row_lock.setter
    def row_lock(self, arg0: RowLockMode) -> None: ...

    @property
    def table(self) -> str:
        """
        Primary table.
        """
    @table.setter
    def table(self, arg0: str) -> None: ...

    @property
    def where(self) -> Expr | None:
        """
        Optional WHERE predicate.
        """
    @where.setter
    def where(self, arg0: Expr | None) -> None: ...

class SqlCell:
    """
    Owned column cell metadata used by SQL ReadContext.
    """

    def read_blob(self) -> bytes:
        """
        Decode this cell strictly as bytes.
        """

    def read_bool(self) -> bool:
        """
        Decode this cell strictly as bool.
        """

    def read_double(self) -> float:
        """
        Decode this cell strictly as finite float.
        """

    def read_int64(self) -> int:
        """
        Decode this cell strictly as int64.
        """

    def read_iso8601_utc_micros(self) -> int:
        """
        Decode an ISO-8601 / RFC 3339 UTC text cell as Unix microseconds.
        """

    def read_text(self) -> str:
        """
        Decode this cell strictly as str.
        """

    def read_unix_micros(self) -> int:
        """
        Decode this cell as signed Unix epoch microseconds.
        """

    def to_python(self) -> typing.Any:
        """
        Convert this cell to a natural Python scalar.
        """

    @property
    def column_index(self) -> int:
        """
        Zero-based column index.
        """

    @property
    def column_name(self) -> str:
        """
        Column name reported by the driver.
        """

    @property
    def is_null(self) -> bool:
        """
        Whether this cell is SQL NULL.
        """

    @property
    def kind(self) -> str:
        """
        Storage kind of this cell.
        """

class SqlPreparedStatement:
    """
    Reusable prepared SQL statement pinned to a connection or transaction.
    """

    def _execute_fast(
        self,
        params: typing.Any,
        encode_fn: typing.Any,
        options: QueryOptions | None = None,
    ) -> int:
        """
        Internal fast prepared execute taking raw Python scalar params.
        """

    def _query_fast(
        self,
        params: typing.Any,
        encode_fn: typing.Any,
        options: QueryOptions | None = None,
    ) -> SqlResultSet:
        """
        Internal fast prepared query taking raw Python scalar params.
        """

    def execute(
        self,
        params: collections.abc.Sequence[SqlValue] = [],
        options: QueryOptions | None = None,
    ) -> int:
        """
        Execute the prepared statement and return affected row count.
        """

    def query(
        self,
        params: collections.abc.Sequence[SqlValue] = [],
        options: QueryOptions | None = None,
    ) -> SqlResultSet:
        """
        Execute the prepared query with bound SqlValue parameters.
        """

    def query_rows(
        self,
        params: collections.abc.Sequence[SqlValue],
        on_row: collections.abc.Callable,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Stream rows to `on_row` callback; return False or raise StopIteration to stop early.
        """

class SqlQuery:
    """
    Immutable, structured, provenance-carrying SQL query.
    """

    def extract_template_shape(self) -> TemplateShape:
        """
        Extract the structural TemplateShape for catalogue verification.
        """

    def render(
        self,
        dialect: Dialect,
        capabilities: BackendCapabilities | None = None,
        allow_multi_statement: bool = False,
    ) -> RenderedQuery:
        """
        Render this query for a target dialect.
        """

    def with_dialect(self, dialect: Dialect) -> SqlQuery:
        """
        Return a copy pinned to a specific SQL Dialect.
        """

    def with_feature(self, feature: BackendFeature) -> SqlQuery:
        """
        Return a copy declaring an explicit BackendFeature requirement.
        """

    @property
    def catalogue_id(self) -> str | None:
        """
        Optional ApprovedCatalogue id attached to query.
        """

    @property
    def empty(self) -> bool:
        """
        Whether this query contains no parts.
        """

    @property
    def provenance(self) -> Provenance:
        """
        Weakest provenance of this query.
        """

    @property
    def required_dialect(self) -> Dialect | None:
        """
        Optional dialect required by this query.
        """

    @property
    def required_features(self) -> list[BackendFeature]:
        """
        Backend features required by this query.
        """

class SqlResultSet:
    """
    Materialized SQL query result set.
    """

    def __getitem__(
        self, index: typing.SupportsInt | typing.SupportsIndex
    ) -> SqlRow:
        """
        Return the row at `index`.
        """

    def __len__(self) -> int:
        """
        Number of rows in the result set.
        """

    def _columns_tuple(self) -> tuple:
        """
        Return column names as a tuple without intermediate list copy.
        """

    def _decode_dataclass_rows(
        self,
        cls: typing.Any,
        col_indices: collections.abc.Sequence[
            typing.SupportsInt | typing.SupportsIndex
        ],
        type_tags: collections.abc.Sequence[
            typing.SupportsInt | typing.SupportsIndex
        ],
        nullables: collections.abc.Sequence[bool],
    ) -> list:
        """
        Internal fast C++ batch dataclass decoder for all rows.
        """

    def to_tuples(self) -> list:
        """
        Return all rows directly as a list of tuples.
        """

    @property
    def affected_rows(self) -> int:
        """
        Number of rows affected by a write statement.
        """

    @property
    def columns(self) -> list:
        """
        Column names in result order.
        """

    @property
    def empty(self) -> bool:
        """
        Whether the result set contains zero rows.
        """

    @property
    def rows(self) -> list:
        """
        Materialized SqlRow list (zero-copy views into result set).
        """

class SqlRow:
    """
    Materialized, owned SQL result row.
    """

    def __len__(self) -> int:
        """
        Number of columns in this row.
        """

    def _decode_dataclass(
        self,
        cls: typing.Any,
        col_indices: collections.abc.Sequence[
            typing.SupportsInt | typing.SupportsIndex
        ],
        type_tags: collections.abc.Sequence[
            typing.SupportsInt | typing.SupportsIndex
        ],
        nullables: collections.abc.Sequence[bool],
    ) -> typing.Any:
        """
        Internal fast C++ dataclass decoder for one row.
        """

    def as_dict(self) -> dict:
        """
        Return this row as a dict mapping column names to Python values.
        """

    def cell(self, index: typing.SupportsInt | typing.SupportsIndex) -> SqlCell:
        """
        Return the owned SqlCell at `index`.
        """

    def cell_by_name(self, name: str) -> SqlCell:
        """
        Return the owned SqlCell for column `name`.
        """

    def columns(self) -> list[str]:
        """
        List of column names.
        """

    def is_null(self, index: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Return whether the column at `index` is SQL NULL.
        """

    def value_at(
        self, index: typing.SupportsInt | typing.SupportsIndex
    ) -> typing.Any:
        """
        Return the natural Python value at column `index` without wrapper allocation.
        """

    def value_by_name(self, name: str) -> typing.Any:
        """
        Return the natural Python value for column `name` without wrapper allocation.
        """

    def values(self) -> list:
        """
        Return all column values as natural Python scalars.
        """

    @property
    def empty(self) -> bool:
        """
        Whether this row has zero columns.
        """

class SqlTransaction:
    """
    Pinned RAII SQL transaction supporting Commit, Rollback, and Savepoints.
    """

    def apply_migration(
        self,
        op: TableSchema | AddColumnOp | IndexSchema | DropIndexOp | DropTableOp,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Apply a portable MigrationOp.
        """

    def commit(self) -> None:
        """
        Commit the transaction.
        """

    def delete(
        self, spec: DeleteSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable DeleteSpec.
        """

    def execute(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> int:
        """
        Execute a structured SqlQuery and return affected rows.
        """

    def execute_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> int:
        """
        Execute an ExplicitRawSql statement (only when explicitly enabled).
        """

    def extension(self) -> SqliteExtension:
        """
        Access SQLite-exclusive extensions on this transaction's connection.
        """

    def insert(
        self, spec: InsertSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable InsertSpec.
        """

    def prepare(self, template_query: SqlQuery) -> SqlPreparedStatement:
        """
        Prepare a reusable statement inside this transaction.
        """

    def query(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a structured SqlQuery and materialize its rows.
        """

    def query_one(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow:
        """
        Execute a SqlQuery expecting exactly one row.
        """

    def query_optional(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow | None:
        """
        Execute a SqlQuery expecting zero or one row.
        """

    def query_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute an ExplicitRawSql query (only when explicitly enabled).
        """

    def query_rows(
        self,
        query: SqlQuery,
        on_row: collections.abc.Callable,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Stream rows from a SqlQuery to `on_row`.
        """

    def release_savepoint(self, name: str) -> None:
        """
        Release a named savepoint.
        """

    def rollback(self) -> None:
        """
        Roll back the transaction.
        """

    def rollback_to_savepoint(self, name: str) -> None:
        """
        Roll back to a named savepoint.
        """

    def savepoint(self, name: str) -> None:
        """
        Create a named savepoint.
        """

    def select(
        self, spec: SelectSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable SelectSpec.
        """

    def update(
        self, spec: UpdateSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable UpdateSpec.
        """

    @property
    def active(self) -> bool:
        """
        Whether the transaction is still active.
        """

    @property
    def capabilities(self) -> BackendCapabilities:
        """
        Backend capabilities.
        """

    @property
    def dialect(self) -> Dialect:
        """
        Target SQL dialect.
        """

    @property
    def policy(self) -> ExecutionPolicy:
        """
        Execution policy.
        """

class SqlValue:
    """
    Typed logical SQL scalar value bound to a parameter.
    """

    __hash__: None = None  # pyright: ignore[reportIncompatibleMethodOverride]
    @staticmethod
    def blob(value: bytes) -> SqlValue:
        """
        Create a SQL binary BLOB value.
        """

    @staticmethod
    def bool_(value: bool) -> SqlValue:
        """
        Create a SQL boolean value.
        """

    @staticmethod
    def double_(value: typing.SupportsFloat | typing.SupportsIndex) -> SqlValue:
        """
        Create a finite SQL double value (rejects NaN/Inf).
        """

    @staticmethod
    def int64(value: typing.SupportsInt | typing.SupportsIndex) -> SqlValue:
        """
        Create a signed 64-bit SQL integer value.
        """

    @staticmethod
    def json(value: str) -> SqlValue:
        """
        Create a SQL JSON text value.
        """

    @staticmethod
    def null() -> SqlValue:
        """
        Create a SQL NULL value.
        """

    @staticmethod
    def shared_blob(value: bytes) -> SqlValue:
        """
        Create a shared immutable SQL binary BLOB value.
        """

    @staticmethod
    def text(value: str) -> SqlValue:
        """
        Create a SQL UTF-8 text value.
        """

    @staticmethod
    def timestamp_micros(
        micros: typing.SupportsInt | typing.SupportsIndex,
    ) -> SqlValue:
        """
        Create a SQL UTC timestamp value in Unix microseconds.
        """

    @staticmethod
    def uuid(value: str) -> SqlValue:
        """
        Create a validated canonical SQL UUID value.
        """

    def __eq__(self, other: object) -> bool:
        """
        Compare two SqlValue instances for equality.
        """

    def to_python(self) -> typing.Any:
        """
        Convert this value into a plain Python scalar.
        """

    @property
    def is_null(self) -> bool:
        """
        Whether this value is SQL NULL.
        """

    @property
    def logical_type(self) -> LogicalType:
        """
        Logical SQL type of this value.
        """

class SqliteBlob:
    """
    Checked SQLite incremental BLOB I/O handle.
    """

    def close(self) -> None:
        """
        Close the BLOB handle.
        """

    def read_bytes(
        self,
        offset: typing.SupportsInt | typing.SupportsIndex,
        length: typing.SupportsInt | typing.SupportsIndex,
    ) -> bytes:
        """
        Read `length` bytes starting at `offset`.
        """

    def reopen(self, rowid: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Rebind this BLOB handle to another rowid.
        """

    def write_bytes(
        self, offset: typing.SupportsInt | typing.SupportsIndex, data: bytes
    ) -> None:
        """
        Write `data` bytes starting at `offset`.
        """

    @property
    def is_open(self) -> bool:
        """
        Whether the BLOB handle is open.
        """

    @property
    def size(self) -> int:
        """
        Total byte length of the BLOB.
        """

class SqliteCheckpointMode:
    """
    SQLite WAL checkpoint mode.

    Members:

      PASSIVE

      FULL

      RESTART

      TRUNCATE
    """

    FULL: typing.ClassVar[SqliteCheckpointMode]
    PASSIVE: typing.ClassVar[SqliteCheckpointMode]
    RESTART: typing.ClassVar[SqliteCheckpointMode]
    TRUNCATE: typing.ClassVar[SqliteCheckpointMode]
    __members__: typing.ClassVar[dict[str, SqliteCheckpointMode]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class SqliteCheckpointResult:
    """
    Outcome of a SQLite WAL checkpoint.
    """

    @property
    def checkpointed_frames(self) -> int:
        """
        WAL frames checkpointed to the database file.
        """

    @property
    def log_frames(self) -> int:
        """
        Total WAL log frames.
        """

class SqliteConnection:
    """
    Single-connection SQLite database backed by A11's vendored SQLite.
    """

    @staticmethod
    def open(options: SqliteOptions = ...) -> SqliteConnection:
        """
        Open a SQLite database connection with the given SqliteOptions.
        """

    def apply_migration(
        self,
        op: TableSchema | AddColumnOp | IndexSchema | DropIndexOp | DropTableOp,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Apply a portable MigrationOp.
        """

    def begin(self, options: TxOptions = ...) -> SqlTransaction:
        """
        Begin a pinned SQLite transaction.
        """

    def close(self) -> None:
        """
        Close the SQLite connection.
        """

    def delete(
        self, spec: DeleteSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable DeleteSpec.
        """

    def execute(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> int:
        """
        Execute a structured SqlQuery and return affected rows.
        """

    def execute_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> int:
        """
        Execute an ExplicitRawSql statement (only when explicitly enabled).
        """

    def extension(self) -> SqliteExtension:
        """
        Access SQLite-exclusive typed extensions on this connection.
        """

    def insert(
        self, spec: InsertSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable InsertSpec.
        """

    def ping(self) -> None:
        """
        Verify the connection is alive.
        """

    def prepare(self, template_query: SqlQuery) -> SqlPreparedStatement:
        """
        Prepare a reusable statement pinned to this connection.
        """

    def query(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a structured SqlQuery and materialize its rows.
        """

    def query_one(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow:
        """
        Execute a SqlQuery expecting exactly one row.
        """

    def query_optional(
        self, query: SqlQuery, options: QueryOptions | None = None
    ) -> SqlRow | None:
        """
        Execute a SqlQuery expecting zero or one row.
        """

    def query_raw(
        self, raw: ExplicitRawSql, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute an ExplicitRawSql query (only when explicitly enabled).
        """

    def query_rows(
        self,
        query: SqlQuery,
        on_row: collections.abc.Callable,
        options: QueryOptions | None = None,
    ) -> None:
        """
        Stream rows from a SqlQuery to `on_row`.
        """

    def select(
        self, spec: SelectSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable SelectSpec.
        """

    def update(
        self, spec: UpdateSpec, options: QueryOptions | None = None
    ) -> SqlResultSet:
        """
        Execute a portable UpdateSpec.
        """

    @property
    def capabilities(self) -> BackendCapabilities:
        """
        Backend capabilities for this connection.
        """

    @property
    def dialect(self) -> Dialect:
        """
        Target SQL dialect (SQLITE).
        """

    @property
    def in_transaction(self) -> bool:
        """
        Whether a transaction is currently active on this connection.
        """

    @property
    def is_open(self) -> bool:
        """
        Whether the SQLite connection is open.
        """

    @property
    def policy(self) -> ExecutionPolicy:
        """
        Active query provenance ExecutionPolicy.
        """

class SqliteExtension:
    """
    Typed SQLite-only extension view over a live SqliteConnection.
    """

    def create_fts5_table(
        self,
        table_name: str,
        columns: collections.abc.Sequence[str],
        if_not_exists: bool = True,
    ) -> None:
        """
        Create an FTS5 virtual table with validated identifiers.
        """

    def incremental_vacuum(
        self, pages: typing.SupportsInt | typing.SupportsIndex = 64
    ) -> None:
        """
        Run PRAGMA incremental_vacuum(pages).
        """

    def interrupt(self) -> None:
        """
        Interrupt any in-flight statement on this connection.
        """

    def last_insert_row_id(self) -> int:
        """
        Return the last inserted rowid on this connection.
        """

    def open_blob(
        self,
        table_name: str,
        column_name: str,
        rowid: typing.SupportsInt | typing.SupportsIndex,
        read_write: bool = False,
        db_name: str = "main",
    ) -> SqliteBlob:
        """
        Open an incremental BLOB handle for `table.column` at `rowid`.
        """

    def query_data_version(self) -> int:
        """
        Read PRAGMA data_version.
        """

    def query_journal_mode(self) -> str:
        """
        Read PRAGMA journal_mode.
        """

    def query_user_version(self) -> int:
        """
        Read PRAGMA user_version.
        """

    def quick_check(
        self, max_errors: typing.SupportsInt | typing.SupportsIndex = 1
    ) -> list[str]:
        """
        Run PRAGMA quick_check.
        """

    def reset_all_cached_statements(self) -> None:
        """
        Reset all cached statements to release WAL read snapshots.
        """

    def set_cache_size(
        self, cache_size: typing.SupportsInt | typing.SupportsIndex
    ) -> None:
        """
        Set PRAGMA cache_size.
        """

    def set_synchronous(self, mode: SqliteSynchronous) -> None:
        """
        Set PRAGMA synchronous.
        """

    def set_user_version(
        self, version: typing.SupportsInt | typing.SupportsIndex
    ) -> None:
        """
        Set PRAGMA user_version.
        """

    def wal_checkpoint(
        self, mode: SqliteCheckpointMode = ...
    ) -> SqliteCheckpointResult:
        """
        Run a SQLite WAL checkpoint.
        """

class SqliteOptions:
    """
    Configuration for opening a SqliteConnection.
    """

    def __init__(
        self,
        path: str = ":memory:",
        read_only: bool = False,
        create_if_missing: bool = True,
        uri: bool = False,
        wal_mode: bool = True,
        synchronous: SqliteSynchronous = ...,
        foreign_keys: bool = True,
        temp_store_memory: bool = False,
        auto_vacuum_incremental: bool = False,
        page_size: typing.SupportsInt | typing.SupportsIndex = 0,
        cache_size: typing.SupportsInt | typing.SupportsIndex = 0,
        busy_retry_budget_seconds: (
            typing.SupportsFloat | typing.SupportsIndex
        ) = 10.0,
        statement_cache_capacity: (
            typing.SupportsInt | typing.SupportsIndex
        ) = 128,
        max_sql_length: typing.SupportsInt | typing.SupportsIndex = 1048576,
        max_blob_length: typing.SupportsInt | typing.SupportsIndex = 67108864,
        vfs_name: str = "",
        policy: ExecutionPolicy = ...,
        catalogue: ApprovedCatalogue | None = None,
        allow_explicit_raw_sql: bool = False,
    ) -> None:
        """
        Create SQLite connection options.
        """

    @property
    def allow_explicit_raw_sql(self) -> bool:
        """
        Allow ExplicitRawSql escape hatch on this connection.
        """
    @allow_explicit_raw_sql.setter
    def allow_explicit_raw_sql(self, arg0: bool) -> None: ...

    @property
    def auto_vacuum_incremental(self) -> bool:
        """
        Enable incremental auto_vacuum.
        """
    @auto_vacuum_incremental.setter
    def auto_vacuum_incremental(self, arg0: bool) -> None: ...

    @property
    def busy_retry_budget_seconds(self) -> float:
        """
        Busy/locked retry budget in seconds.
        """
    @busy_retry_budget_seconds.setter
    def busy_retry_budget_seconds(
        self, arg0: typing.SupportsFloat | typing.SupportsIndex
    ) -> None: ...

    @property
    def cache_size(self) -> int:
        """
        Optional SQLite cache size.
        """
    @cache_size.setter
    def cache_size(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def catalogue(self) -> ApprovedCatalogue | None:
        """
        Optional ApprovedCatalogue for STRICT_CATALOGUE policy.
        """
    @catalogue.setter
    def catalogue(self, arg0: ApprovedCatalogue | None) -> None: ...

    @property
    def create_if_missing(self) -> bool:
        """
        Create database file if missing.
        """
    @create_if_missing.setter
    def create_if_missing(self, arg0: bool) -> None: ...

    @property
    def foreign_keys(self) -> bool:
        """
        Enforce foreign key constraints.
        """
    @foreign_keys.setter
    def foreign_keys(self, arg0: bool) -> None: ...

    @property
    def max_blob_length(self) -> int:
        """
        Maximum BLOB size in bytes.
        """
    @max_blob_length.setter
    def max_blob_length(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def max_sql_length(self) -> int:
        """
        Maximum SQL statement length.
        """
    @max_sql_length.setter
    def max_sql_length(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def page_size(self) -> int:
        """
        Optional SQLite page size.
        """
    @page_size.setter
    def page_size(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def path(self) -> str:
        """
        Database file path, ':memory:', or URI.
        """
    @path.setter
    def path(self, arg0: str) -> None: ...

    @property
    def policy(self) -> ExecutionPolicy:
        """
        Query provenance execution policy.
        """
    @policy.setter
    def policy(self, arg0: ExecutionPolicy) -> None: ...

    @property
    def read_only(self) -> bool:
        """
        Open database read-only.
        """
    @read_only.setter
    def read_only(self, arg0: bool) -> None: ...

    @property
    def statement_cache_capacity(self) -> int:
        """
        Prepared statement LRU cache capacity.
        """
    @statement_cache_capacity.setter
    def statement_cache_capacity(
        self, arg0: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...

    @property
    def synchronous(self) -> SqliteSynchronous:
        """
        PRAGMA synchronous setting.
        """
    @synchronous.setter
    def synchronous(self, arg0: SqliteSynchronous) -> None: ...

    @property
    def temp_store_memory(self) -> bool:
        """
        Store temporary tables in memory.
        """
    @temp_store_memory.setter
    def temp_store_memory(self, arg0: bool) -> None: ...

    @property
    def uri(self) -> bool:
        """
        Interpret `path` as a SQLite URI.
        """
    @uri.setter
    def uri(self, arg0: bool) -> None: ...

    @property
    def vfs_name(self) -> str:
        """
        Optional SQLite VFS name.
        """
    @vfs_name.setter
    def vfs_name(self, arg0: str) -> None: ...

    @property
    def wal_mode(self) -> bool:
        """
        Enable WAL journal mode.
        """
    @wal_mode.setter
    def wal_mode(self, arg0: bool) -> None: ...

class SqliteSynchronous:
    """
    SQLite PRAGMA synchronous mode.

    Members:

      OFF

      NORMAL

      FULL
    """

    FULL: typing.ClassVar[SqliteSynchronous]
    NORMAL: typing.ClassVar[SqliteSynchronous]
    OFF: typing.ClassVar[SqliteSynchronous]
    __members__: typing.ClassVar[dict[str, SqliteSynchronous]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class SqliteTxMode:
    """
    SQLite transaction lock mode.

    Members:

      DEFERRED

      IMMEDIATE

      EXCLUSIVE
    """

    DEFERRED: typing.ClassVar[SqliteTxMode]
    EXCLUSIVE: typing.ClassVar[SqliteTxMode]
    IMMEDIATE: typing.ClassVar[SqliteTxMode]
    __members__: typing.ClassVar[dict[str, SqliteTxMode]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class SupportLevel:
    """
    Whether a backend supports a feature natively, via equivalence, or not.

    Members:

      UNSUPPORTED

      EQUIVALENT

      NATIVE
    """

    EQUIVALENT: typing.ClassVar[SupportLevel]
    NATIVE: typing.ClassVar[SupportLevel]
    UNSUPPORTED: typing.ClassVar[SupportLevel]
    __members__: typing.ClassVar[dict[str, SupportLevel]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class TableSchema:
    """
    Portable CREATE TABLE spec.
    """

    def __init__(
        self,
        name: str,
        columns: collections.abc.Sequence[ColumnSchema] = [],
        if_not_exists: bool = True,
        composite_primary_key: collections.abc.Sequence[str] = [],
        unique_constraints: collections.abc.Sequence[UniqueConstraintSpec] = [],
        foreign_keys: collections.abc.Sequence[ForeignKeySpec] = [],
    ) -> None:
        """
        Create a portable table schema.
        """

    @property
    def columns(self) -> list[ColumnSchema]:
        """
        Column list.
        """
    @columns.setter
    def columns(self, arg0: collections.abc.Sequence[ColumnSchema]) -> None: ...

    @property
    def composite_primary_key(self) -> list[str]:
        """
        Optional composite primary key columns.
        """
    @composite_primary_key.setter
    def composite_primary_key(
        self, arg0: collections.abc.Sequence[str]
    ) -> None: ...

    @property
    def foreign_keys(self) -> list[ForeignKeySpec]:
        """
        Foreign key constraints.
        """
    @foreign_keys.setter
    def foreign_keys(
        self, arg0: collections.abc.Sequence[ForeignKeySpec]
    ) -> None: ...

    @property
    def if_not_exists(self) -> bool:
        """
        Emit IF NOT EXISTS.
        """
    @if_not_exists.setter
    def if_not_exists(self, arg0: bool) -> None: ...

    @property
    def name(self) -> str:
        """
        Table name.
        """
    @name.setter
    def name(self, arg0: str) -> None: ...

    @property
    def unique_constraints(self) -> list[UniqueConstraintSpec]:
        """
        Table-level UNIQUE constraints.
        """
    @unique_constraints.setter
    def unique_constraints(
        self, arg0: collections.abc.Sequence[UniqueConstraintSpec]
    ) -> None: ...

class TemplateShape:
    """
    Structural template shape verified by ApprovedCatalogue.
    """

    __hash__: None = None  # pyright: ignore[reportIncompatibleMethodOverride]
    def __eq__(self, other: object) -> bool:
        """
        Compare two template shapes for structural equality.
        """

    def __init__(
        self,
        static_segments: collections.abc.Sequence[str],
        slot_kinds: collections.abc.Sequence[TemplateSlotKind],
    ) -> None:
        """
        Construct a TemplateShape from static segments and slot kinds.
        """

    @property
    def slot_kinds(self) -> list[TemplateSlotKind]:
        """
        Slot kinds for each hole.
        """
    @slot_kinds.setter
    def slot_kinds(
        self, arg0: collections.abc.Sequence[TemplateSlotKind]
    ) -> None: ...

    @property
    def static_segments(self) -> list[str]:
        """
        Static SQL text segments separating holes.
        """
    @static_segments.setter
    def static_segments(self, arg0: collections.abc.Sequence[str]) -> None: ...

class TemplateSlotKind:
    """
    Slot kind recorded in a TemplateShape for ApprovedCatalogue matching.

    Members:

      SCALAR

      LIST

      IDENTIFIER

      QUALIFIED_IDENTIFIER

      FRAGMENT
    """

    FRAGMENT: typing.ClassVar[TemplateSlotKind]
    IDENTIFIER: typing.ClassVar[TemplateSlotKind]
    LIST: typing.ClassVar[TemplateSlotKind]
    QUALIFIED_IDENTIFIER: typing.ClassVar[TemplateSlotKind]
    SCALAR: typing.ClassVar[TemplateSlotKind]
    __members__: typing.ClassVar[dict[str, TemplateSlotKind]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class TxIsolation:
    """
    Transaction isolation level.

    Members:

      READ_COMMITTED

      REPEATABLE_READ

      SERIALIZABLE
    """

    READ_COMMITTED: typing.ClassVar[TxIsolation]
    REPEATABLE_READ: typing.ClassVar[TxIsolation]
    SERIALIZABLE: typing.ClassVar[TxIsolation]
    __members__: typing.ClassVar[dict[str, TxIsolation]]
    def __eq__(self, other: object) -> bool: ...
    def __getstate__(self) -> int: ...
    def __hash__(self) -> int: ...
    def __index__(self) -> int: ...
    def __init__(
        self, value: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __int__(self) -> int: ...
    def __ne__(self, other: object) -> bool: ...
    def __repr__(self) -> str: ...
    def __setstate__(
        self, state: typing.SupportsInt | typing.SupportsIndex
    ) -> None: ...
    def __str__(self) -> str: ...
    @property
    def name(self) -> str: ...
    @property
    def value(self) -> int: ...

class TxOptions:
    """
    Transaction configuration.
    """

    def __init__(
        self,
        isolation: TxIsolation = ...,
        read_only: bool = False,
        sqlite_mode: SqliteTxMode = ...,
    ) -> None:
        """
        Construct transaction options.
        """

    @property
    def isolation(self) -> TxIsolation:
        """
        Isolation level.
        """
    @isolation.setter
    def isolation(self, arg0: TxIsolation) -> None: ...

    @property
    def read_only(self) -> bool:
        """
        Whether the transaction is read-only.
        """
    @read_only.setter
    def read_only(self, arg0: bool) -> None: ...

    @property
    def sqlite_mode(self) -> SqliteTxMode:
        """
        SQLite lock acquisition mode.
        """
    @sqlite_mode.setter
    def sqlite_mode(self, arg0: SqliteTxMode) -> None: ...

class UniqueConstraintSpec:
    """
    Portable table UNIQUE constraint.
    """

    def __init__(
        self, columns: collections.abc.Sequence[str], name: str | None = None
    ) -> None:
        """
        Create a UNIQUE constraint.
        """

    @property
    def columns(self) -> list[str]:
        """
        Columns covered by the constraint.
        """
    @columns.setter
    def columns(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def name(self) -> str | None:
        """
        Optional constraint name.
        """
    @name.setter
    def name(self, arg0: str | None) -> None: ...

class UpdateSpec:
    """
    Portable UPDATE specification.
    """

    def __init__(
        self,
        table: str,
        assignments: collections.abc.Sequence[Assignment] = [],
        where: Expr | None = None,
        returning: collections.abc.Sequence[str] = [],
    ) -> None:
        """
        Create a portable UPDATE specification.
        """

    @property
    def assignments(self) -> list[Assignment]:
        """
        Column assignments.
        """
    @assignments.setter
    def assignments(
        self, arg0: collections.abc.Sequence[Assignment]
    ) -> None: ...

    @property
    def returning(self) -> list[str]:
        """
        RETURNING column list.
        """
    @returning.setter
    def returning(self, arg0: collections.abc.Sequence[str]) -> None: ...

    @property
    def table(self) -> str:
        """
        Target table.
        """
    @table.setter
    def table(self, arg0: str) -> None: ...

    @property
    def where(self) -> Expr | None:
        """
        Optional WHERE predicate.
        """
    @where.setter
    def where(self, arg0: Expr | None) -> None: ...

class Uuid:
    """
    Native C++ canonical UUID type whose C++ A11SqlBind/A11SqlRead codecs are exposed directly to Python via ExposeNativeSqlType<T>.
    """

    @staticmethod
    def a11_sql_read(ctx: typing.Any) -> Uuid:
        """
        Decode this native C++ type using its C++ a11::sql Reader/ADL hook.
        """

    @staticmethod
    def parse(text: str) -> Uuid:
        """
        Parse and validate a canonical hyphenated UUID string.
        """

    def __eq__(self, other: object) -> bool:
        """
        Compare two Uuid instances for equality.
        """

    def __hash__(self) -> int:
        """
        Return a hash of the canonical UUID string.
        """

    def __init__(self, text: str) -> None:
        """
        Parse and validate a canonical hyphenated UUID string.
        """

    def __repr__(self) -> str:
        """
        Return a debug representation.
        """

    def __str__(self) -> str:
        """
        Return the canonical UUID string.
        """

    def a11_sql_bind(self, ctx: typing.Any) -> None:
        """
        Bind this native C++ value using its C++ a11::sql Binder/ADL hook.
        """

    @property
    def value(self) -> str:
        """
        Canonical lowercase UUID string.
        """

class _SqlQueryBuilder:
    """
    Internal builder for Python-template SqlQuery instances (never emits COMPILE_TIME provenance).
    """

    def __init__(self, catalogue_id: str | None = None) -> None:
        """
        Create a builder with PYTHON_TEMPLATE or APPROVED_CATALOGUE provenance.
        """

    def append_identifier(self, identifier: Identifier) -> None:
        """
        Append a validated SQL identifier.
        """

    def append_list(self, values: collections.abc.Sequence[SqlValue]) -> None:
        """
        Append a non-empty bound list parameter.
        """

    def append_param(self, value: SqlValue) -> None:
        """
        Append a bound scalar parameter.
        """

    def append_qualified_identifier(
        self, identifier: QualifiedIdentifier
    ) -> None:
        """
        Append a validated qualified SQL identifier.
        """

    def append_static(self, segment: str) -> None:
        """
        Append a static SQL segment.
        """

    def append_subquery(self, subquery: SqlQuery) -> None:
        """
        Append a structured SqlQuery fragment.
        """

    def build(self) -> SqlQuery:
        """
        Finalize and return an immutable SqlQuery.
        """

    def require_dialect(self, dialect: Dialect) -> None:
        """
        Pin the built query to a specific Dialect.
        """

    def require_feature(self, feature: BackendFeature) -> None:
        """
        Require a BackendFeature on the built query.
        """

def _build_from_template(
    template: typing.Any, encode_fn: typing.Any, catalogue_id: str | None = None
) -> SqlQuery:
    """
    Internal single-call fast SqlQuery builder for PEP 750 t-strings.
    """

def _build_query_fast(
    strings: typing.Any,
    values: typing.Any,
    specs: typing.Any,
    encode_fn: typing.Any,
    catalogue_id: str | None = None,
) -> SqlQuery:
    """
    Internal single-call fast SqlQuery builder for compiled Python templates.
    """

def check_execution_policy(
    query: SqlQuery,
    policy: ExecutionPolicy,
    catalogue: ApprovedCatalogue | None = None,
) -> None:
    """
    Validate a SqlQuery against an ExecutionPolicy and optional catalogue.
    """

def compile_delete(
    spec: DeleteSpec, capabilities: BackendCapabilities
) -> CompiledPlan:
    """
    Compile a portable DeleteSpec against BackendCapabilities.
    """

def compile_insert(
    spec: InsertSpec, capabilities: BackendCapabilities
) -> CompiledPlan:
    """
    Compile a portable InsertSpec against BackendCapabilities.
    """

def compile_migration(
    op: TableSchema | AddColumnOp | IndexSchema | DropIndexOp | DropTableOp,
    capabilities: BackendCapabilities,
) -> CompiledPlan:
    """
    Compile a portable MigrationOp against BackendCapabilities.
    """

def compile_select(
    spec: SelectSpec, capabilities: BackendCapabilities
) -> CompiledPlan:
    """
    Compile a portable SelectSpec against BackendCapabilities.
    """

def compile_update(
    spec: UpdateSpec, capabilities: BackendCapabilities
) -> CompiledPlan:
    """
    Compile a portable UpdateSpec against BackendCapabilities.
    """

def false_predicate() -> SqlQuery:
    """
    Return the compile-time portable false predicate ('1 = 0').
    """
