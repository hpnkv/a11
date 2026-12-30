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

"""A11 trusted, dialect-portable, provenance-checked Python SQL API."""

from __future__ import annotations

from a11._native import sql as _native
from a11.sql import _relational as relational
from a11.sql._adapters import (
    AdapterRegistry,
    BindContext,
    DEFAULT_REGISTRY,
    Iso8601Utc,
    JsonValue,
    MsgpackValue,
    ReadContext,
    ResultSet,
    Row,
    SharedBlob,
    UnixMicros,
    UuidValue,
    decode_plan_cache_stats,
)
from a11.sql._checker import (
    Diagnostic,
    ExtractedShape,
    check_path,
    check_source,
    extract_catalogue_shapes,
)
from a11.sql._connection import (
    PgCopyFormat,
    PgTextArray,
    PostgresExtension,
    PostgresOptions,
    PostgresPool,
    PreparedStatement,
    SqliteConnection,
    SqliteOptions,
    Transaction,
    get_sql_error_category,
    get_sqlite_extended_code,
    get_sqlstate,
)
from a11.sql._query import (
    ListParam,
    compose,
    false_predicate,
    format,
    identifier,
    join,
    list_param,
    qualified_identifier,
    query,
)

ApprovedCatalogue = _native.ApprovedCatalogue
BackendCapabilities = _native.BackendCapabilities
BackendFeature = _native.BackendFeature
Dialect = _native.Dialect
ExecutionPolicy = _native.ExecutionPolicy
ExplicitRawSql = _native.ExplicitRawSql
Identifier = _native.Identifier
LogicalType = _native.LogicalType
Provenance = _native.Provenance
QualifiedIdentifier = _native.QualifiedIdentifier
QueryOptions = _native.QueryOptions
RenderedQuery = _native.RenderedQuery
SqlQuery = _native.SqlQuery
SqlValue = _native.SqlValue
SqliteBlob = _native.SqliteBlob
SqliteCheckpointMode = _native.SqliteCheckpointMode
SqliteCheckpointResult = _native.SqliteCheckpointResult
SqliteExtension = _native.SqliteExtension
SqliteSynchronous = _native.SqliteSynchronous
SqliteTxMode = _native.SqliteTxMode
SupportLevel = _native.SupportLevel
TemplateShape = _native.TemplateShape
TemplateSlotKind = _native.TemplateSlotKind
TxIsolation = _native.TxIsolation
TxOptions = _native.TxOptions
Uuid = _native.Uuid

__all__ = [
    "AdapterRegistry",
    "ApprovedCatalogue",
    "BackendCapabilities",
    "BackendFeature",
    "BindContext",
    "DEFAULT_REGISTRY",
    "Diagnostic",
    "Dialect",
    "ExecutionPolicy",
    "ExplicitRawSql",
    "ExtractedShape",
    "Identifier",
    "Iso8601Utc",
    "JsonValue",
    "ListParam",
    "LogicalType",
    "MsgpackValue",
    "PgCopyFormat",
    "PgTextArray",
    "PostgresExtension",
    "PostgresOptions",
    "PostgresPool",
    "PreparedStatement",
    "Provenance",
    "QualifiedIdentifier",
    "QueryOptions",
    "ReadContext",
    "RenderedQuery",
    "ResultSet",
    "Row",
    "SharedBlob",
    "SqlQuery",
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
    "TemplateShape",
    "TemplateSlotKind",
    "Transaction",
    "TxIsolation",
    "TxOptions",
    "UnixMicros",
    "Uuid",
    "UuidValue",
    "check_path",
    "check_source",
    "compose",
    "decode_plan_cache_stats",
    "extract_catalogue_shapes",
    "false_predicate",
    "format",
    "get_sql_error_category",
    "get_sqlite_extended_code",
    "get_sqlstate",
    "identifier",
    "join",
    "list_param",
    "qualified_identifier",
    "query",
    "relational",
]
