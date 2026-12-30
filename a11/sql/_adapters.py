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

"""Type-safe SQL scalar adapters, scoped contexts, and row decoding."""

from __future__ import annotations

import dataclasses
import datetime
import enum
import json
import math
import types
import typing
import uuid
from collections import OrderedDict
from collections.abc import Callable
from typing import Any, Generic, TypeVar, get_args, get_origin, get_type_hints

from a11._native import sql as _native

T = TypeVar("T")

_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1
_MAX_RECURSION_DEPTH = 32
_UNIX_EPOCH = datetime.datetime(1970, 1, 1, tzinfo=datetime.timezone.utc)
_MAX_DECODE_PLAN_CACHE = 512

# Built-in scalar types whose encoding cannot be silently overridden.
_PROTECTED_BUILTIN_TYPES = frozenset(
    {
        type(None),
        bool,
        int,
        float,
        str,
        bytes,
        bytearray,
        memoryview,
    }
)


def _is_structural_sql_type(value: Any) -> bool:
    """Return True if value is a structural SQL object, never a scalar."""
    if isinstance(
        value,
        (
            _native.SqlQuery,
            _native.Identifier,
            _native.QualifiedIdentifier,
            _native.ExplicitRawSql,
        ),
    ):
        return True
    # Avoid circular import with _query.ListParam by checking marker attribute.
    return bool(getattr(value, "_a11_sql_is_structural", False))


def _check_int64(value: int) -> int:
    if value < _INT64_MIN or value > _INT64_MAX:
        raise OverflowError(
            f"Integer {value} is outside signed 64-bit SQL range "
            f"[{_INT64_MIN}, {_INT64_MAX}]"
        )
    return value


def _datetime_to_unix_micros(dt: datetime.datetime) -> int:
    if dt.tzinfo is None or dt.utcoffset() is None:
        raise ValueError(
            "Naive datetime is rejected for SQL timestamps; pass a "
            "timezone-aware UTC datetime"
        )
    utc = dt.astimezone(datetime.timezone.utc)
    delta = utc - _UNIX_EPOCH
    return (
        delta.days * 86_400 + delta.seconds
    ) * 1_000_000 + delta.microseconds


def _unix_micros_to_datetime(micros: int) -> datetime.datetime:
    return _UNIX_EPOCH + datetime.timedelta(microseconds=micros)


def _format_iso8601_utc(dt: datetime.datetime) -> str:
    if dt.tzinfo is None or dt.utcoffset() is None:
        raise ValueError(
            "Naive datetime is rejected for Iso8601Utc; pass a timezone-aware "
            "datetime"
        )
    utc = dt.astimezone(datetime.timezone.utc)
    return utc.strftime("%Y-%m-%dT%H:%M:%S.%fZ")


def _parse_iso8601_utc(text: str) -> datetime.datetime:
    normalized = text.strip()
    if normalized.endswith(("Z", "z")):
        normalized = normalized[:-1] + "+00:00"
    dt = datetime.datetime.fromisoformat(normalized)
    if dt.tzinfo is None:
        return dt.replace(tzinfo=datetime.timezone.utc)
    return dt.astimezone(datetime.timezone.utc)


# ---- Explicit Representation Wrappers ----


class UnixMicros:
    """Bind/read a UTC timestamp as signed 64-bit Unix microseconds."""

    __slots__ = ("micros",)

    def __init__(self, value: datetime.datetime | int) -> None:
        if isinstance(value, datetime.datetime):
            self.micros = _check_int64(_datetime_to_unix_micros(value))
        elif type(value) is int:
            self.micros = _check_int64(value)
        else:
            raise TypeError(
                "UnixMicros expects aware datetime or int, got"
                f" {type(value).__name__}"
            )

    def to_datetime(self) -> datetime.datetime:
        """Convert microseconds back to a timezone-aware UTC datetime."""
        return _unix_micros_to_datetime(self.micros)

    def a11_sql_bind(self, ctx: BindContext) -> None:
        ctx.bind_timestamp_micros(self.micros)

    @classmethod
    def a11_sql_read(cls, ctx: ReadContext) -> UnixMicros:
        return cls(ctx.read_unix_micros())

    def __eq__(self, other: object) -> bool:
        return isinstance(other, UnixMicros) and self.micros == other.micros

    def __repr__(self) -> str:
        return f"UnixMicros({self.micros!r})"


class Iso8601Utc:
    """Bind/read a UTC timestamp explicitly as RFC 3339 / ISO-8601 UTC text."""

    __slots__ = ("value", "iso_text")

    def __init__(self, value: datetime.datetime | str) -> None:
        if isinstance(value, datetime.datetime):
            self.iso_text = _format_iso8601_utc(value)
            self.value = value.astimezone(datetime.timezone.utc)
        elif isinstance(value, str):
            parsed = _parse_iso8601_utc(value)
            self.value = parsed
            self.iso_text = _format_iso8601_utc(parsed)
        else:
            raise TypeError(
                "Iso8601Utc expects aware datetime or ISO-8601 str, got "
                f"{type(value).__name__}"
            )

    def a11_sql_bind(self, ctx: BindContext) -> None:
        ctx.bind_text(self.iso_text)

    @classmethod
    def a11_sql_read(cls, ctx: ReadContext) -> Iso8601Utc:
        return cls(ctx.read_iso8601_utc())

    def __eq__(self, other: object) -> bool:
        return isinstance(other, Iso8601Utc) and self.value == other.value

    def __repr__(self) -> str:
        return f"Iso8601Utc({self.iso_text!r})"


class UuidValue:
    """Bind/read a canonical validated UUID value."""

    __slots__ = ("uuid",)

    def __init__(self, value: uuid.UUID | str) -> None:
        if isinstance(value, uuid.UUID):
            self.uuid = value
        elif isinstance(value, str):
            self.uuid = uuid.UUID(value)
        else:
            raise TypeError(
                "UuidValue expects uuid.UUID or str, got"
                f" {type(value).__name__}"
            )

    @property
    def canonical(self) -> str:
        return str(self.uuid)

    def a11_sql_bind(self, ctx: BindContext) -> None:
        ctx.bind_uuid(self.canonical)

    @classmethod
    def a11_sql_read(cls, ctx: ReadContext) -> UuidValue:
        return cls(ctx.read_str())

    def __eq__(self, other: object) -> bool:
        return isinstance(other, UuidValue) and self.uuid == other.uuid

    def __repr__(self) -> str:
        return f"UuidValue({self.canonical!r})"


class JsonValue:
    """Bind/read an explicit JSON document value."""

    __slots__ = ("value", "raw_json")

    def __init__(
        self, value: Any = None, *, raw_json: str | None = None
    ) -> None:
        if raw_json is not None:
            if not isinstance(raw_json, str):
                raise TypeError("JsonValue raw_json must be str")
            self.value = json.loads(raw_json)
            self.raw_json = raw_json
        else:
            self.value = value
            self.raw_json = json.dumps(
                value, allow_nan=False, separators=(",", ":")
            )

    def a11_sql_bind(self, ctx: BindContext) -> None:
        ctx.bind_json(self.raw_json)

    @classmethod
    def a11_sql_read(cls, ctx: ReadContext) -> JsonValue:
        return cls(raw_json=ctx.read_str())

    def __eq__(self, other: object) -> bool:
        return isinstance(other, JsonValue) and self.value == other.value

    def __repr__(self) -> str:
        return f"JsonValue({self.value!r})"


class MsgpackValue:
    """Bind/read an explicit MessagePack binary payload."""

    __slots__ = ("value", "raw_bytes")

    def __init__(
        self, value: Any = None, *, raw_bytes: bytes | None = None
    ) -> None:
        import msgpack

        if raw_bytes is not None:
            if not isinstance(raw_bytes, (bytes, bytearray, memoryview)):
                raise TypeError("MsgpackValue raw_bytes must be bytes-like")
            raw = bytes(raw_bytes)
            self.value = msgpack.unpackb(raw, raw=False)
            self.raw_bytes = raw
        else:
            self.value = value
            self.raw_bytes = msgpack.packb(value, use_bin_type=True)

    def a11_sql_bind(self, ctx: BindContext) -> None:
        ctx.bind_bytes(self.raw_bytes)

    @classmethod
    def a11_sql_read(cls, ctx: ReadContext) -> MsgpackValue:
        return cls(raw_bytes=ctx.read_bytes())

    def __eq__(self, other: object) -> bool:
        return isinstance(other, MsgpackValue) and self.value == other.value

    def __repr__(self) -> str:
        return f"MsgpackValue({self.value!r})"


class SharedBlob:
    """Bind/read an immutable binary payload using shared native ownership."""

    __slots__ = ("data",)

    def __init__(self, data: bytes | bytearray | memoryview) -> None:
        if not isinstance(data, (bytes, bytearray, memoryview)):
            raise TypeError(
                "SharedBlob expects bytes-like object, got"
                f" {type(data).__name__}"
            )
        self.data = bytes(data)

    def a11_sql_bind(self, ctx: BindContext) -> None:
        ctx.bind_shared_bytes(self.data)

    @classmethod
    def a11_sql_read(cls, ctx: ReadContext) -> SharedBlob:
        return cls(ctx.read_bytes())

    def __eq__(self, other: object) -> bool:
        return isinstance(other, SharedBlob) and self.data == other.data

    def __repr__(self) -> str:
        return f"SharedBlob(len={len(self.data)})"


# ---- Scoped Contexts ----


class BindContext:
    """Scoped, single-write scalar binding context invalidated on exit."""

    __slots__ = (
        "_registry",
        "_active",
        "_written",
        "_value",
        "_visiting",
        "_depth",
    )

    def __init__(
        self,
        registry: AdapterRegistry,
        *,
        _visiting: set[int] | None = None,
        _depth: int = 0,
    ) -> None:
        self._registry = registry
        self._active = True
        self._written = False
        self._value: _native.SqlValue | None = None
        self._visiting = set() if _visiting is None else _visiting
        self._depth = _depth

    def _ensure_writable(self) -> None:
        if not self._active:
            raise RuntimeError(
                "BindContext has expired and cannot be used outside its "
                "encoder callback"
            )
        if self._written:
            raise ValueError(
                "BindContext already received a value; each scalar encoder "
                "must bind exactly one value"
            )

    def _invalidate(self) -> None:
        self._active = False

    def _finalize(self) -> _native.SqlValue:
        if not self._written or self._value is None:
            raise ValueError(
                "SQL scalar encoder returned without binding a value"
            )
        return self._value

    def _set_value(self, value: _native.SqlValue) -> None:
        self._ensure_writable()
        self._value = value
        self._written = True

    def _bind_native(self, value: _native.SqlValue) -> None:
        """Internal hook used by C++ ExposeNativeSqlType<T> bindings."""
        if not isinstance(value, _native.SqlValue):
            raise TypeError(
                f"Expected native SqlValue, got {type(value).__name__}"
            )
        self._set_value(value)

    def bind_null(self) -> None:
        self._set_value(_native.SqlValue.null())

    def bind_bool(self, value: bool) -> None:
        if type(value) is not bool:
            raise TypeError(
                f"bind_bool requires bool, got {type(value).__name__}"
            )
        self._set_value(_native.SqlValue.bool_(value))

    def bind_int(self, value: int) -> None:
        if isinstance(value, bool) or not isinstance(value, int):
            raise TypeError(
                f"bind_int requires int (not bool), got {type(value).__name__}"
            )
        self._set_value(_native.SqlValue.int64(_check_int64(value)))

    def bind_float(self, value: float) -> None:
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise TypeError(
                f"bind_float requires float, got {type(value).__name__}"
            )
        fval = float(value)
        if not math.isfinite(fval):
            raise ValueError(
                "SQL floating-point parameter must be finite (NaN/Inf rejected)"
            )
        self._set_value(_native.SqlValue.double_(fval))

    def bind_text(self, value: str) -> None:
        if not isinstance(value, str):
            raise TypeError(
                f"bind_text requires str, got {type(value).__name__}"
            )
        self._set_value(_native.SqlValue.text(value))

    def bind_bytes(self, value: bytes | bytearray | memoryview) -> None:
        if not isinstance(value, (bytes, bytearray, memoryview)):
            raise TypeError(
                "bind_bytes requires bytes-like object, got "
                f"{type(value).__name__}"
            )
        self._set_value(_native.SqlValue.blob(bytes(value)))

    def bind_shared_bytes(self, value: bytes | bytearray | memoryview) -> None:
        if not isinstance(value, (bytes, bytearray, memoryview)):
            raise TypeError(
                "bind_shared_bytes requires bytes-like object, got "
                f"{type(value).__name__}"
            )
        self._set_value(_native.SqlValue.shared_blob(bytes(value)))

    def bind_uuid(self, value: str | uuid.UUID) -> None:
        if isinstance(value, uuid.UUID):
            text = str(value)
        elif isinstance(value, str):
            text = value
        else:
            raise TypeError(
                "bind_uuid requires str or uuid.UUID, got "
                f"{type(value).__name__}"
            )
        self._set_value(_native.SqlValue.uuid(text))

    def bind_timestamp_micros(self, micros: int) -> None:
        if isinstance(micros, bool) or not isinstance(micros, int):
            raise TypeError(
                "bind_timestamp_micros requires int, got "
                f"{type(micros).__name__}"
            )
        self._set_value(_native.SqlValue.timestamp_micros(_check_int64(micros)))

    def bind_json(self, json_text: str) -> None:
        if not isinstance(json_text, str):
            raise TypeError(
                f"bind_json requires str, got {type(json_text).__name__}"
            )
        self._set_value(_native.SqlValue.json(json_text))

    def bind(self, value: Any) -> None:
        """Delegate encoding of `value` through the active AdapterRegistry."""
        self._ensure_writable()
        encoded = self._registry._encode_recursive(
            value, visiting=self._visiting, depth=self._depth + 1
        )
        self._set_value(encoded)


class ReadContext:
    """Scoped column-decoding context invalidated on callback exit."""

    __slots__ = ("_cell", "_registry", "_active", "_depth")

    def __init__(
        self,
        cell: _native.SqlCell,
        registry: AdapterRegistry,
        *,
        _depth: int = 0,
    ) -> None:
        self._cell = cell
        self._registry = registry
        self._active = True
        self._depth = _depth

    def _ensure_active(self) -> None:
        if not self._active:
            raise RuntimeError(
                "ReadContext has expired and cannot be used outside its "
                "decoder callback"
            )

    def _invalidate(self) -> None:
        self._active = False

    def _read_native_cell(self) -> _native.SqlCell:
        """Internal hook used by C++ ExposeNativeSqlType<T> bindings."""
        self._ensure_active()
        return self._cell

    @property
    def column_index(self) -> int:
        self._ensure_active()
        return self._cell.column_index

    @property
    def column_name(self) -> str:
        self._ensure_active()
        return self._cell.column_name

    @property
    def is_null(self) -> bool:
        self._ensure_active()
        return self._cell.is_null

    @property
    def kind(self) -> str:
        self._ensure_active()
        return self._cell.kind

    def read_raw(self) -> Any:
        self._ensure_active()
        return self._cell.to_python()

    def read_bool(self) -> bool:
        self._ensure_active()
        return self._cell.read_bool()

    def read_int(self) -> int:
        self._ensure_active()
        return self._cell.read_int64()

    def read_float(self) -> float:
        self._ensure_active()
        return self._cell.read_double()

    def read_str(self) -> str:
        self._ensure_active()
        return self._cell.read_text()

    def read_bytes(self) -> bytes:
        self._ensure_active()
        return self._cell.read_blob()

    def read_unix_micros(self) -> int:
        self._ensure_active()
        return self._cell.read_unix_micros()

    def read_iso8601_utc(self) -> datetime.datetime:
        self._ensure_active()
        micros = self._cell.read_iso8601_utc_micros()
        return _unix_micros_to_datetime(micros)

    def read(self, target_type: type[T]) -> T:
        """Delegate decoding of the current cell to `target_type`."""
        self._ensure_active()
        return self._registry._decode_cell_recursive(
            self._cell, target_type, depth=self._depth + 1
        )


# ---- Scoped Adapter Registry ----


class AdapterRegistry:
    """Scoped encoder/decoder registry with deterministic dispatch."""

    def __init__(self, *, parent: AdapterRegistry | None = None) -> None:
        self._parent = parent
        self._encoders: dict[type, Callable[[BindContext, Any], None]] = {}
        self._scalar_adapters: dict[type, Callable[[Any], Any]] = {}
        self._decoders: dict[type, Callable[[ReadContext], Any]] = {}
        self._generation = 0

    @property
    def generation(self) -> int:
        parent_gen = self._parent.generation if self._parent is not None else 0
        return self._generation + parent_gen

    def _check_not_protected_builtin(self, target_type: type) -> None:
        if target_type in _PROTECTED_BUILTIN_TYPES:
            raise TypeError(
                "Cannot override built-in SQL scalar type "
                f"{target_type.__name__!r}"
            )
        if target_type in (
            _native.SqlQuery,
            _native.Identifier,
            _native.QualifiedIdentifier,
            _native.ExplicitRawSql,
        ):
            raise TypeError(
                "Cannot register a scalar adapter for structural SQL type "
                f"{target_type.__name__!r}"
            )

    def register_encoder(
        self, target_type: type[T], fn: Callable[[BindContext, T], None]
    ) -> Callable[[BindContext, T], None]:
        self._check_not_protected_builtin(target_type)
        self._encoders[target_type] = fn
        self._scalar_adapters.pop(target_type, None)
        self._generation += 1
        return fn

    def encoder(
        self, target_type: type[T]
    ) -> Callable[
        [Callable[[BindContext, T], None]], Callable[[BindContext, T], None]
    ]:
        def decorator(
            fn: Callable[[BindContext, T], None],
        ) -> Callable[[BindContext, T], None]:
            return self.register_encoder(target_type, fn)

        return decorator

    def register_scalar_adapter(
        self, target_type: type[T], fn: Callable[[T], Any]
    ) -> Callable[[T], Any]:
        self._check_not_protected_builtin(target_type)
        self._scalar_adapters[target_type] = fn
        self._encoders.pop(target_type, None)
        self._generation += 1
        return fn

    def scalar_adapter(
        self, target_type: type[T]
    ) -> Callable[[Callable[[T], Any]], Callable[[T], Any]]:
        def decorator(fn: Callable[[T], Any]) -> Callable[[T], Any]:
            return self.register_scalar_adapter(target_type, fn)

        return decorator

    def register_decoder(
        self, target_type: type[T], fn: Callable[[ReadContext], T]
    ) -> Callable[[ReadContext], T]:
        self._decoders[target_type] = fn
        self._generation += 1
        return fn

    def decoder(
        self, target_type: type[T]
    ) -> Callable[[Callable[[ReadContext], T]], Callable[[ReadContext], T]]:
        def decorator(
            fn: Callable[[ReadContext], T],
        ) -> Callable[[ReadContext], T]:
            return self.register_decoder(target_type, fn)

        return decorator

    def _lookup_encode_override(
        self, cls: type
    ) -> tuple[str, Callable[..., Any]] | None:
        reg: AdapterRegistry | None = self
        while reg is not None:
            for base in cls.__mro__:
                if base in reg._encoders:
                    return ("encoder", reg._encoders[base])
                if base in reg._scalar_adapters:
                    return ("scalar", reg._scalar_adapters[base])
            reg = reg._parent
        return None

    def _lookup_decoder(self, cls: type) -> Callable[[ReadContext], Any] | None:
        reg: AdapterRegistry | None = self
        while reg is not None:
            if cls in reg._decoders:
                return reg._decoders[cls]
            reg = reg._parent
        return None

    def encode(self, value: Any) -> _native.SqlValue:
        """Encode one Python value into a typed native SqlValue."""
        return self._encode_recursive(value, visiting=set(), depth=0)

    def _encode_recursive(
        self, value: Any, *, visiting: set[int], depth: int
    ) -> _native.SqlValue:
        if depth > _MAX_RECURSION_DEPTH:
            raise RecursionError(
                "SQL scalar adapter exceeded maximum recursion depth"
            )

        # 0. Structural SQL types are strictly forbidden as scalar values.
        if _is_structural_sql_type(value):
            raise TypeError(
                f"Structural SQL object {type(value).__name__!r} cannot be "
                "bound as a scalar parameter (use :sql, :id, or :list)"
            )

        # 1. Explicit native SqlValue / representation wrappers.
        if isinstance(value, _native.SqlValue):
            return value
        if isinstance(
            value,
            (
                UnixMicros,
                Iso8601Utc,
                UuidValue,
                JsonValue,
                MsgpackValue,
                SharedBlob,
            ),
        ):
            return self._invoke_bind_hook(
                value, value.a11_sql_bind, visiting=visiting, depth=depth
            )

        # 2. Exact protected built-ins (bool MUST be checked before int!).
        val_type = type(value)
        if value is None:
            return _native.SqlValue.null()
        if val_type is bool:
            return _native.SqlValue.bool_(value)
        if val_type is int:
            return _native.SqlValue.int64(_check_int64(value))
        if val_type is float:
            if not math.isfinite(value):
                raise ValueError(
                    "SQL floating-point parameter must be finite "
                    "(NaN/Inf rejected)"
                )
            return _native.SqlValue.double_(value)
        if val_type is str:
            return _native.SqlValue.text(value)
        if val_type is bytes:
            return _native.SqlValue.blob(value)
        if val_type is bytearray or val_type is memoryview:
            return _native.SqlValue.blob(bytes(value))

        # Cycle detection for user/composite objects.
        obj_id = id(value)
        if obj_id in visiting:
            raise ValueError(
                f"Cyclic SQL scalar adapter detected for {val_type.__name__!r}"
            )
        visiting.add(obj_id)
        try:
            # 3. Scoped registry overrides.
            override = self._lookup_encode_override(val_type)
            if override is not None:
                kind, fn = override
                if kind == "encoder":
                    return self._invoke_encoder_fn(
                        fn, value, visiting=visiting, depth=depth
                    )
                adapted = fn(value)
                if _is_structural_sql_type(adapted):
                    raise TypeError(
                        f"Scalar adapter for {val_type.__name__!r} returned "
                        f"structural SQL type {type(adapted).__name__!r}"
                    )
                return self._encode_recursive(
                    adapted, visiting=visiting, depth=depth + 1
                )

            # 4. Type-owned hooks: a11_sql_bind(ctx) or a11_sql_value().
            bind_hook = getattr(value, "a11_sql_bind", None)
            if callable(bind_hook):
                return self._invoke_bind_hook(
                    value, bind_hook, visiting=visiting, depth=depth
                )
            value_hook = getattr(value, "a11_sql_value", None)
            if callable(value_hook):
                adapted = value_hook()
                if _is_structural_sql_type(adapted):
                    raise TypeError(
                        f"{val_type.__name__}.a11_sql_value() returned "
                        f"structural SQL type {type(adapted).__name__!r}"
                    )
                return self._encode_recursive(
                    adapted, visiting=visiting, depth=depth + 1
                )

            # 5. Built-in standard-library fallbacks.
            if isinstance(value, uuid.UUID):
                return _native.SqlValue.uuid(str(value))
            if isinstance(value, enum.IntEnum):
                return _native.SqlValue.int64(_check_int64(int(value)))
            if isinstance(value, str):
                # StrEnum or str subclass without custom hooks.
                return _native.SqlValue.text(str(value))
            if isinstance(value, int) and not isinstance(value, bool):
                return _native.SqlValue.int64(_check_int64(int(value)))
            if isinstance(value, float):
                fval = float(value)
                if not math.isfinite(fval):
                    raise ValueError(
                        "SQL floating-point parameter must be finite"
                    )
                return _native.SqlValue.double_(fval)
            if isinstance(value, (bytes, bytearray, memoryview)):
                return _native.SqlValue.blob(bytes(value))

            raise TypeError(
                f"Unsupported SQL scalar parameter type: {val_type.__name__!r}"
            )
        finally:
            visiting.discard(obj_id)

    def _invoke_bind_hook(
        self,
        _value: Any,
        hook: Callable[[BindContext], None],
        *,
        visiting: set[int],
        depth: int,
    ) -> _native.SqlValue:
        ctx = BindContext(self, _visiting=visiting, _depth=depth)
        try:
            hook(ctx)
        finally:
            ctx._invalidate()
        return ctx._finalize()

    def _invoke_encoder_fn(
        self,
        fn: Callable[[BindContext, Any], None],
        value: Any,
        *,
        visiting: set[int],
        depth: int,
    ) -> _native.SqlValue:
        ctx = BindContext(self, _visiting=visiting, _depth=depth)
        try:
            fn(ctx, value)
        finally:
            ctx._invalidate()
        return ctx._finalize()

    def decode_cell(self, cell: _native.SqlCell, target_type: Any) -> Any:
        """Decode one SqlCell into `target_type`."""
        return self._decode_cell_recursive(cell, target_type, depth=0)

    def _decode_cell_recursive(
        self, cell: _native.SqlCell, target_type: Any, *, depth: int
    ) -> Any:
        if depth > _MAX_RECURSION_DEPTH:
            raise RecursionError(
                "SQL column decoder exceeded maximum recursion depth"
            )

        if target_type is None or target_type is Any or target_type is object:
            return cell.to_python()

        # Optional[T] / T | None
        origin = get_origin(target_type)
        if origin is typing.Union or origin is types.UnionType:
            args = get_args(target_type)
            non_none = [a for a in args if a is not type(None)]
            if len(non_none) == 1 and len(non_none) != len(args):
                if cell.is_null:
                    return None
                return self._decode_cell_recursive(
                    cell, non_none[0], depth=depth + 1
                )

        if not isinstance(target_type, type):
            raise TypeError(
                f"Unsupported SQL decode target annotation: {target_type!r}"
            )

        # 1. Scoped decoder override.
        custom = self._lookup_decoder(target_type)
        if custom is not None:
            ctx = ReadContext(cell, self, _depth=depth)
            try:
                return custom(ctx)
            finally:
                ctx._invalidate()

        # 2. Type-owned hook (handles Python @classmethod and C++
        #    ExposeNativeSqlType<T> @staticmethod identically!).
        read_hook = getattr(target_type, "a11_sql_read", None)
        if callable(read_hook):
            ctx = ReadContext(cell, self, _depth=depth)
            try:
                return read_hook(ctx)
            finally:
                ctx._invalidate()

        # 3. Built-in target types.
        if target_type is bool:
            return cell.read_bool()
        if target_type is int:
            return cell.read_int64()
        if target_type is float:
            return cell.read_double()
        if target_type is str:
            return cell.read_text()
        if target_type is bytes:
            return cell.read_blob()
        if target_type is uuid.UUID:
            return uuid.UUID(cell.read_text())
        if target_type is datetime.datetime:
            return _unix_micros_to_datetime(cell.read_iso8601_utc_micros())
        if issubclass(target_type, enum.IntEnum):
            return target_type(cell.read_int64())
        if issubclass(target_type, enum.Enum) and issubclass(target_type, str):
            return target_type(cell.read_text())

        raise TypeError(
            f"No SQL decoder registered for type {target_type.__name__!r}"
        )


DEFAULT_REGISTRY = AdapterRegistry()


# ---- Row Wrapper & Cached Dataclass Decoding Plans ----


_FAST_TYPE_TAG_MAP: dict[type, int] = {
    object: 0,
    bool: 1,
    int: 2,
    float: 3,
    str: 4,
    bytes: 5,
}


class _DecodePlan:
    __slots__ = (
        "target_type",
        "field_plan",
        "positional_fast",
        "all_positional",
        "c_col_indices",
        "c_type_tags",
        "c_nullables",
    )

    def __init__(
        self,
        target_type: type,
        field_plan: tuple[
            tuple[str, int, Callable[[_native.SqlCell], Any]], ...
        ],
        positional_fast: tuple[tuple[int, type, bool], ...] | None = None,
        all_positional: bool = False,
    ) -> None:
        self.target_type = target_type
        self.field_plan = field_plan
        self.positional_fast = positional_fast
        self.all_positional = all_positional
        if positional_fast is not None:
            self.c_col_indices: list[int] | None = [
                col_idx for col_idx, _, _ in positional_fast
            ]
            self.c_type_tags: list[int] | None = [
                _FAST_TYPE_TAG_MAP[base_type]
                for _, base_type, _ in positional_fast
            ]
            self.c_nullables: list[bool] | None = [
                nullable for _, _, nullable in positional_fast
            ]
        else:
            self.c_col_indices = None
            self.c_type_tags = None
            self.c_nullables = None

    def decode_row(
        self, native_row: _native.SqlRow, _registry: AdapterRegistry
    ) -> Any:
        if self.c_col_indices is not None:
            return native_row._decode_dataclass(
                self.target_type,
                self.c_col_indices,
                self.c_type_tags,
                self.c_nullables,
            )
        fast = self.positional_fast
        if fast is not None:
            vals = native_row.values()
            args = []
            for col_idx, base_type, nullable in fast:
                v = vals[col_idx]
                if v is None:
                    if nullable:
                        args.append(None)
                        continue
                    # Fall back to native SqlCell error semantics.
                    cell = native_row.cell(col_idx)
                    args.append(self.field_plan[len(args)][2](cell))
                elif base_type is bool:
                    if isinstance(v, bool):
                        args.append(v)
                    elif isinstance(v, int) and v in (0, 1):
                        args.append(bool(v))
                    else:
                        args.append(
                            self.field_plan[len(args)][2](
                                native_row.cell(col_idx)
                            )
                        )
                elif base_type is int:
                    if type(v) is int:
                        args.append(v)
                    else:
                        args.append(
                            self.field_plan[len(args)][2](
                                native_row.cell(col_idx)
                            )
                        )
                elif base_type is float:
                    if type(v) is float:
                        args.append(v)
                    elif type(v) is int:
                        args.append(float(v))
                    else:
                        args.append(
                            self.field_plan[len(args)][2](
                                native_row.cell(col_idx)
                            )
                        )
                elif base_type is str:
                    if type(v) is str:
                        args.append(v)
                    else:
                        args.append(
                            self.field_plan[len(args)][2](
                                native_row.cell(col_idx)
                            )
                        )
                elif base_type is bytes:
                    if type(v) is bytes:
                        args.append(v)
                    else:
                        args.append(
                            self.field_plan[len(args)][2](
                                native_row.cell(col_idx)
                            )
                        )
                else:
                    args.append(v)
            return self.target_type(*args)

        if self.all_positional:
            return self.target_type(
                *(
                    decoder(native_row.cell(col_idx))
                    for _, col_idx, decoder in self.field_plan
                )
            )
        return self.target_type(
            **{
                field_name: decoder(native_row.cell(col_idx))
                for field_name, col_idx, decoder in self.field_plan
            }
        )


def _compile_cell_decoder(
    target_type: Any, registry: AdapterRegistry
) -> tuple[Callable[[_native.SqlCell], Any], tuple[type, bool] | None]:
    """Compile a per-column decoder once when building a cached _DecodePlan."""
    if target_type is None or target_type is Any or target_type is object:
        return (lambda cell: cell.to_python()), (object, True)

    nullable = False
    inner = target_type
    origin = get_origin(target_type)
    if origin is typing.Union or origin is types.UnionType:
        args = get_args(target_type)
        non_none = [a for a in args if a is not type(None)]
        if len(non_none) == 1 and len(non_none) != len(args):
            nullable = True
            inner = non_none[0]

    if isinstance(inner, type):
        custom = registry._lookup_decoder(inner)
        read_hook = getattr(inner, "a11_sql_read", None)
        if custom is None and not callable(read_hook):
            if inner is bool:
                fn = (
                    (lambda c: None if c.is_null else c.read_bool())
                    if nullable
                    else (lambda c: c.read_bool())
                )
                return fn, (bool, nullable)
            if inner is int:
                fn = (
                    (lambda c: None if c.is_null else c.read_int64())
                    if nullable
                    else (lambda c: c.read_int64())
                )
                return fn, (int, nullable)
            if inner is float:
                fn = (
                    (lambda c: None if c.is_null else c.read_double())
                    if nullable
                    else (lambda c: c.read_double())
                )
                return fn, (float, nullable)
            if inner is str:
                fn = (
                    (lambda c: None if c.is_null else c.read_text())
                    if nullable
                    else (lambda c: c.read_text())
                )
                return fn, (str, nullable)
            if inner is bytes:
                fn = (
                    (lambda c: None if c.is_null else c.read_blob())
                    if nullable
                    else (lambda c: c.read_blob())
                )
                return fn, (bytes, nullable)

    return (lambda cell: registry.decode_cell(cell, target_type)), None


class _DecodePlanCache:
    def __init__(self, maxsize: int = _MAX_DECODE_PLAN_CACHE) -> None:
        self._maxsize = maxsize
        self._cache: OrderedDict[tuple[Any, ...], _DecodePlan] = OrderedDict()
        self.hits = 0
        self.misses = 0

    def get_or_build(
        self,
        columns: tuple[str, ...],
        target_type: type,
        registry: AdapterRegistry,
    ) -> _DecodePlan:
        key = (columns, target_type, id(registry), registry.generation)
        cached = self._cache.get(key)
        if cached is not None:
            self.hits += 1
            self._cache.move_to_end(key)
            return cached

        self.misses += 1
        plan = _build_dataclass_plan(columns, target_type, registry)
        self._cache[key] = plan
        if len(self._cache) > self._maxsize:
            self._cache.popitem(last=False)
        return plan

    def clear(self) -> None:
        self._cache.clear()
        self.hits = 0
        self.misses = 0


_DECODE_PLAN_CACHE = _DecodePlanCache()


def decode_plan_cache_stats() -> dict[str, int]:
    """Return decoding-plan cache hit/miss/size statistics."""
    return {
        "hits": _DECODE_PLAN_CACHE.hits,
        "misses": _DECODE_PLAN_CACHE.misses,
        "size": len(_DECODE_PLAN_CACHE._cache),
    }


def _build_dataclass_plan(
    columns: tuple[str, ...], target_type: type, registry: AdapterRegistry
) -> _DecodePlan:
    if not dataclasses.is_dataclass(target_type):
        raise TypeError(
            f"as_type requires a @dataclass type, got {target_type!r}"
        )
    col_map: dict[str, int] = {}
    for idx, col_name in enumerate(columns):
        if col_name in col_map:
            raise ValueError(
                f"Ambiguous duplicate SQL column name {col_name!r} for "
                f"dataclass {target_type.__name__}"
            )
        col_map[col_name] = idx

    hints = get_type_hints(target_type)
    plan_items: list[tuple[str, int, Callable[[_native.SqlCell], Any]]] = []
    fast_items: list[tuple[int, type, bool]] = []
    can_fast = True
    all_init_present = True
    for field in dataclasses.fields(target_type):
        if not field.init:
            continue
        if field.name not in col_map:
            has_default = (
                field.default is not dataclasses.MISSING
                or field.default_factory is not dataclasses.MISSING
            )
            if has_default:
                all_init_present = False
                can_fast = False
                continue
            raise KeyError(
                f"Required column {field.name!r} missing from SQL result for "
                f"dataclass {target_type.__name__}"
            )
        field_type = hints.get(field.name, Any)
        col_idx = col_map[field.name]
        decoder, fast_spec = _compile_cell_decoder(field_type, registry)
        plan_items.append((field.name, col_idx, decoder))
        if fast_spec is not None and can_fast:
            fast_items.append((col_idx, fast_spec[0], fast_spec[1]))
        else:
            can_fast = False
    return _DecodePlan(
        target_type,
        tuple(plan_items),
        tuple(fast_items) if (can_fast and all_init_present) else None,
        all_init_present,
    )


class Row:
    """Materialized SQL result row with typed column & dataclass decoding."""

    __slots__ = ("_native_row", "_registry", "_columns")

    def __init__(
        self,
        native_row: _native.SqlRow,
        *,
        registry: AdapterRegistry | None = None,
    ) -> None:
        self._native_row = native_row
        self._registry = DEFAULT_REGISTRY if registry is None else registry
        self._columns: tuple[str, ...] | None = None

    @property
    def columns(self) -> tuple[str, ...]:
        if self._columns is None:
            self._columns = tuple(self._native_row.columns())
        return self._columns

    def __len__(self) -> int:
        return len(self._native_row)

    def _resolve_cell(self, column: int | str) -> _native.SqlCell:
        if isinstance(column, int) and not isinstance(column, bool):
            idx = column if column >= 0 else len(self._native_row) + column
            if idx < 0:
                raise IndexError("SQL row column index out of range")
            return self._native_row.cell(idx)
        if isinstance(column, str):
            return self._native_row.cell_by_name(column)
        raise TypeError(
            f"Column selector must be int or str, got {type(column).__name__}"
        )

    def is_null(self, column: int | str) -> bool:
        return self._resolve_cell(column).is_null

    def get(
        self,
        column: int | str,
        target_type: type[T] | None = None,
        *,
        registry: AdapterRegistry | None = None,
    ) -> Any:
        cell = self._resolve_cell(column)
        reg = self._registry if registry is None else registry
        return reg.decode_cell(cell, target_type)

    def __getitem__(self, column: int | str) -> Any:
        if isinstance(column, int) and not isinstance(column, bool):
            return self._native_row.value_at(column)
        if isinstance(column, str):
            return self._native_row.value_by_name(column)
        raise TypeError(
            f"Column selector must be int or str, got {type(column).__name__}"
        )

    def as_dict(self) -> dict[str, Any]:
        return self._native_row.as_dict()

    def as_tuple(self) -> tuple[Any, ...]:
        return tuple(self._native_row.values())

    def as_type(
        self,
        target_type: type[T],
        *,
        registry: AdapterRegistry | None = None,
    ) -> T:
        reg = self._registry if registry is None else registry
        plan = _DECODE_PLAN_CACHE.get_or_build(self.columns, target_type, reg)
        return plan.decode_row(self._native_row, reg)

    def __repr__(self) -> str:
        return f"Row({self.as_dict()!r})"


class ResultSet(Generic[T]):
    """Materialized SQL query result set."""

    __slots__ = (
        "columns",
        "_rows",
        "_native_rs",
        "_registry",
        "affected_rows",
    )

    def __init__(
        self,
        columns: tuple[str, ...],
        rows: list[T] | None,
        affected_rows: int = 0,
        *,
        _native_rs: _native.SqlResultSet | None = None,
        _registry: AdapterRegistry | None = None,
    ) -> None:
        self.columns = columns
        self._rows: list[T] | None = rows
        self._native_rs = _native_rs
        self._registry = _registry
        self.affected_rows = affected_rows

    @property
    def rows(self) -> list[T]:
        if self._rows is None:
            if self._native_rs is None:
                self._rows = []
            else:
                reg = (
                    DEFAULT_REGISTRY
                    if self._registry is None
                    else self._registry
                )
                self._rows = [
                    Row(r, registry=reg) for r in self._native_rs.rows
                ]  # type: ignore[misc]
        return self._rows

    def as_tuples(self) -> list[tuple[Any, ...]]:
        """Return all rows directly as a list of tuples."""
        if self._native_rs is not None and self._rows is None:
            return self._native_rs.to_tuples()
        return [
            r.as_tuple() if isinstance(r, Row) else tuple(r)  # type: ignore[arg-type]
            for r in self.rows
        ]

    @classmethod
    def from_native(
        cls,
        native_rs: _native.SqlResultSet,
        *,
        as_type: type[T] | None = None,
        registry: AdapterRegistry | None = None,
    ) -> ResultSet[Any]:
        reg = DEFAULT_REGISTRY if registry is None else registry
        cols = native_rs._columns_tuple()
        if as_type is None:
            return cls(
                cols,
                None,
                native_rs.affected_rows,
                _native_rs=native_rs,
                _registry=reg,
            )
        plan = _DECODE_PLAN_CACHE.get_or_build(cols, as_type, reg)
        if plan.c_col_indices is not None:
            rows = native_rs._decode_dataclass_rows(
                as_type,
                plan.c_col_indices,
                plan.c_type_tags,
                plan.c_nullables,
            )
        else:
            rows = [plan.decode_row(r, reg) for r in native_rs.rows]
        return cls(cols, rows, native_rs.affected_rows)

    def __len__(self) -> int:
        if self._rows is not None:
            return len(self._rows)
        return len(self._native_rs) if self._native_rs is not None else 0

    def __iter__(self):
        return iter(self.rows)

    def __getitem__(self, index: int) -> T:
        if self._rows is not None:
            return self._rows[index]
        if self._native_rs is not None and isinstance(index, int):
            reg = (
                DEFAULT_REGISTRY if self._registry is None else self._registry
            )
            return Row(self._native_rs[index], registry=reg)  # type: ignore[return-value]
        return self.rows[index]

    @property
    def empty(self) -> bool:
        return len(self) == 0
