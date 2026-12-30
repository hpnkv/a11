// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/typing.h>

#include "a11/sql/adapters/uuid.h"
#include "a11/sql/sql.h"
#ifdef A11_BUILD_SQLITE
#include "a11/sql/sqlite.h"
#endif
#ifdef A11_BUILD_POSTGRES_SQL
#include "a11/sql/postgres.h"
#endif
#include "python/bindings.h"
#include "python/interop.h"
#include "python/sql_type_bridge.h"

namespace py = pybind11;

namespace a11::python {
namespace {

using sql::python::NativeSqlCell;

// Value-wrapper for ApprovedCatalogue so SqliteOptions can hold a
// std::shared_ptr<const ApprovedCatalogue> cleanly across pybind11.
struct PyApprovedCatalogue {
  std::shared_ptr<sql::ApprovedCatalogue> ptr =
      std::make_shared<sql::ApprovedCatalogue>();
};

// Value-wrapper for immutable relational expressions.
struct PySqlExpr {
  std::shared_ptr<const sql::Expr> ptr;
};

// Value-wrapper for materialized SQL rows that preserves column names.
// When created from a PySqlResultSet, borrows the row zero-copy via shared_ptr
// to the immutable ResultSet instead of deep-copying cells and strings.
struct PySqlRow {
  std::shared_ptr<const sql::ResultSet> owner_rs{};
  size_t row_index = 0;
  sql::Row owned_row{};
  std::shared_ptr<const std::vector<std::string>> owned_columns{};

  static PySqlRow FromOwned(
      sql::Row row, std::shared_ptr<const std::vector<std::string>> columns) {
    PySqlRow out;
    out.owned_row = std::move(row);
    out.owned_columns = std::move(columns);
    return out;
  }

  static PySqlRow FromResultSet(std::shared_ptr<const sql::ResultSet> rs,
                                size_t index) {
    PySqlRow out;
    out.owner_rs = std::move(rs);
    out.row_index = index;
    return out;
  }

  [[nodiscard]] const sql::Row& row_ref() const noexcept {
    return owner_rs != nullptr ? owner_rs->rows[row_index] : owned_row;
  }

  [[nodiscard]] const std::shared_ptr<const std::vector<std::string>>&
  columns_ref() const noexcept {
    return owner_rs != nullptr ? owner_rs->columns : owned_columns;
  }

  [[nodiscard]] size_t size() const noexcept { return row_ref().size(); }
  [[nodiscard]] bool empty() const noexcept { return row_ref().empty(); }

  [[nodiscard]] std::vector<std::string> ColumnNames() const {
    const auto& cols = columns_ref();
    if (cols == nullptr) {
      return {};
    }
    return *cols;
  }

  [[nodiscard]] absl::StatusOr<size_t> ResolveColumnIndex(
      std::string_view name) const {
    const auto& cols = columns_ref();
    if (cols == nullptr) {
      return absl::NotFoundError("SQL result has no column metadata");
    }
    std::optional<size_t> match;
    for (size_t i = 0; i < cols->size(); ++i) {
      if ((*cols)[i] == name) {
        if (match.has_value()) {
          return absl::InvalidArgumentError(
              "Ambiguous duplicate SQL column name");
        }
        match = i;
      }
    }
    if (!match.has_value()) {
      return absl::NotFoundError("SQL column name not found in result row");
    }
    return *match;
  }

  [[nodiscard]] absl::StatusOr<NativeSqlCell> CellAt(size_t index) const {
    const auto& cells = row_ref().cells();
    if (index >= cells.size()) {
      return absl::OutOfRangeError("SQL row column index out of bounds");
    }
    std::string col_name;
    const auto& cols = columns_ref();
    if (cols != nullptr && index < cols->size()) {
      col_name = (*cols)[index];
    }
    return NativeSqlCell{
        .column_index = index,
        .column_name = std::move(col_name),
        .cell = cells[index],
    };
  }
};

struct PySqlResultSet {
  std::shared_ptr<const sql::ResultSet> rs{};

  static PySqlResultSet FromNative(sql::ResultSet rs_in) {
    return PySqlResultSet{
        .rs = std::make_shared<sql::ResultSet>(std::move(rs_in)),
    };
  }

  [[nodiscard]] size_t size() const noexcept {
    return rs != nullptr ? rs->rows.size() : 0;
  }

  [[nodiscard]] bool empty() const noexcept { return size() == 0; }

  [[nodiscard]] int64_t affected_rows() const noexcept {
    return rs != nullptr ? rs->affected_rows : 0;
  }
};

// Converts an OwnedCell directly into a new PyObject* reference without
// pybind11 wrapper allocation. Returns nullptr with Python error set on OOM.
PyObject* absl_nullable CellToPyObjectRaw(const sql::OwnedCell& cell) {
  switch (cell.kind) {
    case sql::ReadContext::CellKind::kNull:
      return Py_NewRef(Py_None);
    case sql::ReadContext::CellKind::kBool:
      return PyBool_FromLong(cell.bool_val ? 1L : 0L);
    case sql::ReadContext::CellKind::kInt64:
      return PyLong_FromLongLong(cell.int_val);
    case sql::ReadContext::CellKind::kDouble:
      return PyFloat_FromDouble(cell.double_val);
    case sql::ReadContext::CellKind::kText:
    case sql::ReadContext::CellKind::kPgTextWire:
      return PyUnicode_FromStringAndSize(
          cell.bytes.data(), static_cast<Py_ssize_t>(cell.bytes.size()));
    case sql::ReadContext::CellKind::kBlob:
      return PyBytes_FromStringAndSize(
          cell.bytes.data(), static_cast<Py_ssize_t>(cell.bytes.size()));
  }
  return Py_NewRef(Py_None);
}

// Converts an OwnedCell into a natural Python scalar (None, bool, int, float,
// str, bytes).
py::object CellToPython(const sql::OwnedCell& cell) {
  PyObject* obj = CellToPyObjectRaw(cell);
  if (obj == nullptr) {
    throw py::error_already_set();
  }
  return py::reinterpret_steal<py::object>(obj);
}

// Decodes one OwnedCell into a typed PyObject* for fast C++ dataclass
// construction (tags: 0=Any, 1=bool, 2=int, 3=float, 4=str, 5=bytes).
PyObject* absl_nonnull DecodeCellForTagOrThrow(
    const sql::OwnedCell& cell, size_t col_idx,
    const std::vector<std::string>* absl_nullable cols, int tag,
    bool nullable) {
  if (cell.kind == sql::ReadContext::CellKind::kNull) {
    if (nullable || tag == 0) {
      return Py_NewRef(Py_None);
    }
    const std::string_view cname =
        (cols != nullptr && col_idx < cols->size())
            ? std::string_view((*cols)[col_idx])
            : std::string_view{};
    sql::ReadContext ctx(col_idx, cname, cell.AsCell());
    ThrowStatus(ctx.ColumnError(absl::StatusCode::kFailedPrecondition,
                                "unexpected SQL NULL for non-optional type"));
  }

  PyObject* out = nullptr;
  switch (tag) {
    case 0:  // Any / object
      out = CellToPyObjectRaw(cell);
      break;
    case 1: {  // bool
      if (cell.kind == sql::ReadContext::CellKind::kBool) {
        out = PyBool_FromLong(cell.bool_val ? 1L : 0L);
      } else if (cell.kind == sql::ReadContext::CellKind::kInt64 &&
                 (cell.int_val == 0 || cell.int_val == 1)) {
        out = PyBool_FromLong(cell.int_val != 0 ? 1L : 0L);
      } else {
        const std::string_view cname =
            (cols != nullptr && col_idx < cols->size())
                ? std::string_view((*cols)[col_idx])
                : std::string_view{};
        sql::ReadContext ctx(col_idx, cname, cell.AsCell());
        const bool v = ValueOrThrow(ctx.Read<bool>());
        out = PyBool_FromLong(v ? 1L : 0L);
      }
      break;
    }
    case 2: {  // int
      if (cell.kind == sql::ReadContext::CellKind::kInt64) {
        out = PyLong_FromLongLong(cell.int_val);
      } else if (cell.kind == sql::ReadContext::CellKind::kBool) {
        out = PyLong_FromLong(cell.bool_val ? 1L : 0L);
      } else {
        const std::string_view cname =
            (cols != nullptr && col_idx < cols->size())
                ? std::string_view((*cols)[col_idx])
                : std::string_view{};
        sql::ReadContext ctx(col_idx, cname, cell.AsCell());
        const int64_t v = ValueOrThrow(ctx.Read<int64_t>());
        out = PyLong_FromLongLong(v);
      }
      break;
    }
    case 3: {  // float
      if (cell.kind == sql::ReadContext::CellKind::kDouble &&
          !std::isnan(cell.double_val) && !std::isinf(cell.double_val)) {
        out = PyFloat_FromDouble(cell.double_val);
      } else if (cell.kind == sql::ReadContext::CellKind::kInt64) {
        out = PyFloat_FromDouble(static_cast<double>(cell.int_val));
      } else {
        const std::string_view cname =
            (cols != nullptr && col_idx < cols->size())
                ? std::string_view((*cols)[col_idx])
                : std::string_view{};
        sql::ReadContext ctx(col_idx, cname, cell.AsCell());
        const double v = ValueOrThrow(ctx.Read<double>());
        out = PyFloat_FromDouble(v);
      }
      break;
    }
    case 4: {  // str
      if (cell.kind == sql::ReadContext::CellKind::kText ||
          cell.kind == sql::ReadContext::CellKind::kPgTextWire) {
        out = PyUnicode_FromStringAndSize(
            cell.bytes.data(), static_cast<Py_ssize_t>(cell.bytes.size()));
      } else {
        const std::string_view cname =
            (cols != nullptr && col_idx < cols->size())
                ? std::string_view((*cols)[col_idx])
                : std::string_view{};
        sql::ReadContext ctx(col_idx, cname, cell.AsCell());
        const auto v = ValueOrThrow(ctx.Read<sql::BorrowedText>());
        out = PyUnicode_FromStringAndSize(
            v.value.data(), static_cast<Py_ssize_t>(v.value.size()));
      }
      break;
    }
    case 5: {  // bytes
      if (cell.kind == sql::ReadContext::CellKind::kBlob ||
          cell.kind == sql::ReadContext::CellKind::kText) {
        out = PyBytes_FromStringAndSize(
            cell.bytes.data(), static_cast<Py_ssize_t>(cell.bytes.size()));
      } else {
        const std::string_view cname =
            (cols != nullptr && col_idx < cols->size())
                ? std::string_view((*cols)[col_idx])
                : std::string_view{};
        sql::ReadContext ctx(col_idx, cname, cell.AsCell());
        const auto v = ValueOrThrow(ctx.Read<sql::OwnedBlob>());
        out = PyBytes_FromStringAndSize(
            v.bytes.data(), static_cast<Py_ssize_t>(v.bytes.size()));
      }
      break;
    }
    default:
      out = CellToPyObjectRaw(cell);
      break;
  }
  if (out == nullptr) {
    throw py::error_already_set();
  }
  return out;
}

// Exception-safe decref guard for temporary PyObject* vectorcall arguments.
struct PyArgSpanGuard {
  PyObject* absl_nullable* absl_nonnull ptr;
  size_t count = 0;

  ~PyArgSpanGuard() {
    for (size_t i = 0; i < count; ++i) {
      Py_XDECREF(ptr[i]);
    }
  }
};

py::object DecodeOneRowDataclass(
    const sql::Row& row, const std::vector<std::string>* absl_nullable cols,
    PyObject* absl_nonnull cls_ptr, const std::vector<size_t>& col_indices,
    const std::vector<int>& type_tags, const std::vector<bool>& nullables) {
  const size_t nfields = col_indices.size();
  const auto& cells = row.cells();
  PyObject* stack_args[16];
  std::vector<PyObject*> heap_args;
  PyObject** args = stack_args;
  if (nfields > 16) {
    heap_args.resize(nfields, nullptr);
    args = heap_args.data();
  }
  PyArgSpanGuard guard{args, 0};
  for (size_t f = 0; f < nfields; ++f) {
    const size_t cidx = col_indices[f];
    if (cidx >= cells.size()) {
      ThrowStatus(absl::OutOfRangeError("SQL row column index out of bounds"));
    }
    args[f] = DecodeCellForTagOrThrow(cells[cidx], cidx, cols, type_tags[f],
                                      nullables[f]);
    guard.count = f + 1;
  }
  PyObject* inst = PyObject_Vectorcall(cls_ptr, args, nfields, nullptr);
  if (inst == nullptr) {
    throw py::error_already_set();
  }
  return py::reinterpret_steal<py::object>(inst);
}

py::list DecodeAllRowsDataclass(
    const sql::ResultSet& rs, PyObject* absl_nonnull cls_ptr,
    const std::vector<size_t>& col_indices, const std::vector<int>& type_tags,
    const std::vector<bool>& nullables) {
  const size_t nrows = rs.rows.size();
  const size_t nfields = col_indices.size();
  if (type_tags.size() != nfields || nullables.size() != nfields) {
    throw py::value_error(
        "Dataclass decode plan arrays must have identical lengths");
  }
  PyObject* out_list = PyList_New(static_cast<Py_ssize_t>(nrows));
  if (out_list == nullptr) {
    throw py::error_already_set();
  }
  py::list list_owner = py::reinterpret_steal<py::list>(out_list);

  const std::vector<std::string>* cols = rs.columns.get();
  PyObject* stack_args[16];
  std::vector<PyObject*> heap_args;
  PyObject** args = stack_args;
  if (nfields > 16) {
    heap_args.resize(nfields, nullptr);
    args = heap_args.data();
  }

  for (size_t r = 0; r < nrows; ++r) {
    const auto& cells = rs.rows[r].cells();
    PyArgSpanGuard guard{args, 0};
    for (size_t f = 0; f < nfields; ++f) {
      const size_t cidx = col_indices[f];
      if (cidx >= cells.size()) {
        ThrowStatus(
            absl::OutOfRangeError("SQL row column index out of bounds"));
      }
      args[f] = DecodeCellForTagOrThrow(cells[cidx], cidx, cols, type_tags[f],
                                        nullables[f]);
      guard.count = f + 1;
    }
    PyObject* inst = PyObject_Vectorcall(cls_ptr, args, nfields, nullptr);
    if (inst == nullptr) {
      throw py::error_already_set();
    }
    PyList_SET_ITEM(out_list, static_cast<Py_ssize_t>(r), inst);
  }
  return list_owner;
}

// Fast direct CPython C-API conversion of exact built-in Python scalar types
// into a11::sql::SqlValue without creating Python wrapper objects.
// Returns:  1 = converted directly, 0 = needs Python encode_fn fallback,
//          -1 = Python exception already set.
int ConvertExactBuiltinToSqlValue(PyObject* absl_nonnull obj,
                                  sql::SqlValue* absl_nonnull out) {
  if (obj == Py_None) {
    *out = sql::SqlValue::Null();
    return 1;
  }
  if (PyBool_Check(obj)) {
    *out = sql::SqlValue::Bool(obj == Py_True);
    return 1;
  }
  if (PyLong_CheckExact(obj)) {
    int overflow = 0;
    const long long val = PyLong_AsLongLongAndOverflow(obj, &overflow);
    if (overflow != 0) {
      PyErr_SetString(PyExc_OverflowError,
                      "Integer is outside signed 64-bit SQL range "
                      "[-9223372036854775808, 9223372036854775807]");
      return -1;
    }
    if (val == -1 && PyErr_Occurred()) {
      return -1;
    }
    *out = sql::SqlValue::Int64(static_cast<int64_t>(val));
    return 1;
  }
  if (PyFloat_CheckExact(obj)) {
    const double d = PyFloat_AS_DOUBLE(obj);
    if (std::isnan(d) || std::isinf(d)) {
      PyErr_SetString(PyExc_ValueError,
                      "SQL floating-point parameters must be finite (NaN and "
                      "Inf are rejected)");
      return -1;
    }
    *out = sql::SqlValue::Double(d);
    return 1;
  }
  if (PyUnicode_CheckExact(obj)) {
    Py_ssize_t len = 0;
    const char* ptr = PyUnicode_AsUTF8AndSize(obj, &len);
    if (ptr == nullptr) {
      return -1;
    }
    *out = sql::SqlValue::Text(std::string(ptr, static_cast<size_t>(len)));
    return 1;
  }
  if (PyBytes_CheckExact(obj)) {
    const char* ptr = PyBytes_AS_STRING(obj);
    const Py_ssize_t len = PyBytes_GET_SIZE(obj);
    *out = sql::SqlValue::Blob(std::string(ptr, static_cast<size_t>(len)));
    return 1;
  }
  if (PyByteArray_CheckExact(obj)) {
    const char* ptr = PyByteArray_AS_STRING(obj);
    const Py_ssize_t len = PyByteArray_GET_SIZE(obj);
    *out = sql::SqlValue::Blob(std::string(ptr, static_cast<size_t>(len)));
    return 1;
  }
  return 0;
}

sql::SqlValue EncodeScalarPyObject(PyObject* absl_nonnull obj,
                                   const py::object& encode_fn) {
  sql::SqlValue val;
  const int rc = ConvertExactBuiltinToSqlValue(obj, &val);
  if (rc == 1) {
    return val;
  }
  if (rc < 0) {
    throw py::error_already_set();
  }
  py::handle h(obj);
  if (py::isinstance<sql::SqlValue>(h)) {
    return h.cast<sql::SqlValue>();
  }
  py::object encoded = encode_fn(py::reinterpret_borrow<py::object>(obj));
  return encoded.cast<sql::SqlValue>();
}

void AppendPySlotDirect(sql::Query* absl_nonnull q,
                        PyObject* absl_nonnull val_obj, std::string_view spec,
                        const py::object& encode_fn) {
  if (spec.empty()) {
    sql::internal::QueryBuilderAccess::AppendParamValue(
        q, EncodeScalarPyObject(val_obj, encode_fn));
    return;
  }

  py::handle h(val_obj);
  if (spec == "sql") {
    if (!py::isinstance<sql::Query>(h)) {
      throw py::type_error(
          absl::StrCat(":sql slot requires SqlQuery, got '",
                       Py_TYPE(val_obj)->tp_name,
                       "' (plain strings cannot be spliced as SQL syntax)"));
    }
    ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendSubquery(
        q, h.cast<const sql::Query&>()));
    return;
  }

  if (spec == "id") {
    if (py::isinstance<sql::Identifier>(h)) {
      sql::internal::QueryBuilderAccess::AppendIdentifier(
          q, h.cast<sql::Identifier>());
      return;
    }
    if (py::isinstance<sql::QualifiedIdentifier>(h)) {
      sql::internal::QueryBuilderAccess::AppendQualifiedIdentifier(
          q, h.cast<sql::QualifiedIdentifier>());
      return;
    }
    throw py::type_error(absl::StrCat(
        ":id slot requires Identifier or QualifiedIdentifier, got '",
        Py_TYPE(val_obj)->tp_name,
        "' (wrap dynamic names with a11.sql.identifier(...))"));
  }

  if (spec == "list") {
    if (PyUnicode_Check(val_obj) || PyBytes_Check(val_obj) ||
        PyByteArray_Check(val_obj) || PyMemoryView_Check(val_obj) ||
        PyDict_Check(val_obj)) {
      throw py::type_error(absl::StrCat(
          "list_param rejects '", Py_TYPE(val_obj)->tp_name,
          "' so strings and bytes cannot expand element-by-element"));
    }
    py::object seq_obj;
    if (PyObject_HasAttrString(val_obj, "_a11_sql_is_structural") &&
        PyObject_HasAttrString(val_obj, "values")) {
      seq_obj = py::reinterpret_borrow<py::object>(val_obj).attr("values");
    } else {
      seq_obj = py::reinterpret_borrow<py::object>(val_obj);
    }
    PyObject* fast = PySequence_Fast(
        seq_obj.ptr(),
        "list_param / :list slot requires an iterable of scalar values");
    if (fast == nullptr) {
      throw py::error_already_set();
    }
    py::object fast_owner = py::reinterpret_steal<py::object>(fast);
    const Py_ssize_t n = PySequence_Fast_GET_SIZE(fast);
    if (n == 0) {
      throw py::value_error(
          "SQL bound list must not be empty (use a11.sql.false_predicate() "
          "for an explicit empty-set predicate)");
    }
    PyObject** items = PySequence_Fast_ITEMS(fast);
    std::vector<sql::SqlValue> vals;
    vals.reserve(static_cast<size_t>(n));
    for (Py_ssize_t i = 0; i < n; ++i) {
      vals.push_back(EncodeScalarPyObject(items[i], encode_fn));
    }
    ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendListValues(
        q, std::move(vals)));
    return;
  }

  std::string_view sep;
  if (spec == "join" || spec == "join_comma") {
    sep = ", ";
  } else if (spec == "join_and") {
    sep = " AND ";
  } else if (spec == "join_or") {
    sep = " OR ";
  } else {
    throw py::value_error(absl::StrCat(
        "Unsupported SQL template format specifier '", spec,
        "'; allowed specifiers are '', 'sql', 'id', 'list', 'join', "
        "'join_comma', 'join_and', 'join_or'"));
  }

  if (PyUnicode_Check(val_obj) || PyBytes_Check(val_obj) ||
      PyByteArray_Check(val_obj) || PyMemoryView_Check(val_obj) ||
      PyDict_Check(val_obj)) {
    throw py::type_error(absl::StrCat(
        ":", spec, " slot requires a sequence of SqlQuery fragments, got '",
        Py_TYPE(val_obj)->tp_name, "'"));
  }
  PyObject* fast =
      PySequence_Fast(val_obj, ":join slot requires an iterable of SqlQuery");
  if (fast == nullptr) {
    throw py::error_already_set();
  }
  py::object fast_owner = py::reinterpret_steal<py::object>(fast);
  const Py_ssize_t n = PySequence_Fast_GET_SIZE(fast);
  if (n == 0) {
    throw py::value_error(absl::StrCat(
        ":", spec, " slot requires at least one SqlQuery fragment"));
  }
  PyObject** items = PySequence_Fast_ITEMS(fast);
  for (Py_ssize_t i = 0; i < n; ++i) {
    py::handle fh(items[i]);
    if (!py::isinstance<sql::Query>(fh)) {
      throw py::type_error(absl::StrCat(
          ":", spec, " slot fragments must be SqlQuery, got '",
          Py_TYPE(items[i])->tp_name, "' at index ", i));
    }
    if (i > 0) {
      sql::internal::QueryBuilderAccess::AppendTrustedStaticView(q, sep);
    }
    ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendSubquery(
        q, fh.cast<const sql::Query&>()));
  }
}

sql::Query BuildQueryFastImpl(const py::object& strings_obj,
                              const py::object& values_obj,
                              const py::object& specs_obj,
                              const py::object& encode_fn,
                              std::optional<std::string> catalogue_id) {
  PyObject* s_fast = PySequence_Fast(strings_obj.ptr(),
                                     "strings must be a sequence of str");
  if (s_fast == nullptr) {
    throw py::error_already_set();
  }
  py::object s_owner = py::reinterpret_steal<py::object>(s_fast);

  PyObject* v_fast =
      PySequence_Fast(values_obj.ptr(), "values must be a sequence");
  if (v_fast == nullptr) {
    throw py::error_already_set();
  }
  py::object v_owner = py::reinterpret_steal<py::object>(v_fast);

  const Py_ssize_t ns = PySequence_Fast_GET_SIZE(s_fast);
  const Py_ssize_t nv = PySequence_Fast_GET_SIZE(v_fast);
  if (ns != nv + 1) {
    throw py::value_error(
        "Malformed template: strings length must equal values length + 1");
  }

  py::object sp_owner;
  PyObject** sp_items = nullptr;
  if (!specs_obj.is_none()) {
    PyObject* sp_fast =
        PySequence_Fast(specs_obj.ptr(), "specs must be a sequence of str");
    if (sp_fast == nullptr) {
      throw py::error_already_set();
    }
    sp_owner = py::reinterpret_steal<py::object>(sp_fast);
    if (PySequence_Fast_GET_SIZE(sp_fast) != nv) {
      throw py::value_error("specs length must match values length");
    }
    sp_items = PySequence_Fast_ITEMS(sp_fast);
  }

  PyObject** s_items = PySequence_Fast_ITEMS(s_fast);
  PyObject** v_items = PySequence_Fast_ITEMS(v_fast);

  sql::Query q = sql::internal::QueryBuilderAccess::MakeWithProvenance(
      catalogue_id.has_value() ? sql::Provenance::kApprovedCatalogue
                               : sql::Provenance::kPythonTemplate,
      std::move(catalogue_id));
  sql::internal::QueryBuilderAccess::ReserveParts(
      &q, static_cast<size_t>(ns + nv));

  for (Py_ssize_t i = 0; i < nv; ++i) {
    PyObject* seg_obj = s_items[i];
    if (!PyUnicode_Check(seg_obj)) {
      throw py::type_error("Template static segments must be str");
    }
    Py_ssize_t seg_len = 0;
    const char* seg_ptr = PyUnicode_AsUTF8AndSize(seg_obj, &seg_len);
    if (seg_ptr == nullptr) {
      throw py::error_already_set();
    }
    if (seg_len > 0) {
      ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendRawSegment(
          &q, std::string(seg_ptr, static_cast<size_t>(seg_len))));
    }

    std::string_view spec_sv;
    if (sp_items != nullptr) {
      PyObject* sp_obj = sp_items[i];
      if (!PyUnicode_Check(sp_obj)) {
        throw py::type_error("Template format_spec must be str");
      }
      Py_ssize_t sp_len = 0;
      const char* sp_ptr = PyUnicode_AsUTF8AndSize(sp_obj, &sp_len);
      if (sp_ptr == nullptr) {
        throw py::error_already_set();
      }
      spec_sv = std::string_view(sp_ptr, static_cast<size_t>(sp_len));
    }
    AppendPySlotDirect(&q, v_items[i], spec_sv, encode_fn);
  }

  PyObject* tail_obj = s_items[nv];
  if (!PyUnicode_Check(tail_obj)) {
    throw py::type_error("Template static segments must be str");
  }
  Py_ssize_t tail_len = 0;
  const char* tail_ptr = PyUnicode_AsUTF8AndSize(tail_obj, &tail_len);
  if (tail_ptr == nullptr) {
    throw py::error_already_set();
  }
  if (tail_len > 0) {
    ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendRawSegment(
        &q, std::string(tail_ptr, static_cast<size_t>(tail_len))));
  }
  return q;
}

sql::Query BuildFromTemplateImpl(const py::object& tpl_obj,
                                 const py::object& encode_fn,
                                 std::optional<std::string> catalogue_id) {
  static PyObject* const kAttrStrings =
      PyUnicode_InternFromString("strings");
  static PyObject* const kAttrInterpolations =
      PyUnicode_InternFromString("interpolations");
  static PyObject* const kAttrValue = PyUnicode_InternFromString("value");
  static PyObject* const kAttrConversion =
      PyUnicode_InternFromString("conversion");
  static PyObject* const kAttrFormatSpec =
      PyUnicode_InternFromString("format_spec");

  PyObject* strings_raw = PyObject_GetAttr(tpl_obj.ptr(), kAttrStrings);
  if (strings_raw == nullptr) {
    throw py::error_already_set();
  }
  py::object strings_owner = py::reinterpret_steal<py::object>(strings_raw);

  PyObject* interps_raw = PyObject_GetAttr(tpl_obj.ptr(), kAttrInterpolations);
  if (interps_raw == nullptr) {
    throw py::error_already_set();
  }
  py::object interps_owner = py::reinterpret_steal<py::object>(interps_raw);

  PyObject* s_fast =
      PySequence_Fast(strings_raw, "Template.strings must be a sequence");
  if (s_fast == nullptr) {
    throw py::error_already_set();
  }
  py::object s_fast_owner = py::reinterpret_steal<py::object>(s_fast);

  PyObject* i_fast = PySequence_Fast(
      interps_raw, "Template.interpolations must be a sequence");
  if (i_fast == nullptr) {
    throw py::error_already_set();
  }
  py::object i_fast_owner = py::reinterpret_steal<py::object>(i_fast);

  const Py_ssize_t ns = PySequence_Fast_GET_SIZE(s_fast);
  const Py_ssize_t ni = PySequence_Fast_GET_SIZE(i_fast);
  if (ns != ni + 1) {
    throw py::value_error(
        "Malformed Template: strings/interpolations mismatch");
  }

  PyObject** s_items = PySequence_Fast_ITEMS(s_fast);
  PyObject** i_items = PySequence_Fast_ITEMS(i_fast);

  sql::Query q = sql::internal::QueryBuilderAccess::MakeWithProvenance(
      catalogue_id.has_value() ? sql::Provenance::kApprovedCatalogue
                               : sql::Provenance::kPythonTemplate,
      std::move(catalogue_id));
  sql::internal::QueryBuilderAccess::ReserveParts(
      &q, static_cast<size_t>(ns + ni));

  for (Py_ssize_t idx = 0; idx < ni; ++idx) {
    PyObject* seg_obj = s_items[idx];
    if (!PyUnicode_Check(seg_obj)) {
      throw py::type_error("Template static segments must be str");
    }
    Py_ssize_t seg_len = 0;
    const char* seg_ptr = PyUnicode_AsUTF8AndSize(seg_obj, &seg_len);
    if (seg_ptr == nullptr) {
      throw py::error_already_set();
    }
    if (seg_len > 0) {
      ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendRawSegment(
          &q, std::string(seg_ptr, static_cast<size_t>(seg_len))));
    }

    PyObject* interp = i_items[idx];
    PyObject* conv = PyObject_GetAttr(interp, kAttrConversion);
    if (conv == nullptr) {
      throw py::error_already_set();
    }
    py::object conv_owner = py::reinterpret_steal<py::object>(conv);
    if (conv != Py_None) {
      throw py::value_error(absl::StrCat(
          "SQL template interpolations forbid conversions like !",
          py::str(conv_owner).cast<std::string>()));
    }

    PyObject* spec_obj = PyObject_GetAttr(interp, kAttrFormatSpec);
    if (spec_obj == nullptr) {
      throw py::error_already_set();
    }
    py::object spec_owner = py::reinterpret_steal<py::object>(spec_obj);
    std::string_view spec_sv;
    if (spec_obj != Py_None) {
      if (!PyUnicode_Check(spec_obj)) {
        throw py::type_error("Template format_spec must be str");
      }
      Py_ssize_t sp_len = 0;
      const char* sp_ptr = PyUnicode_AsUTF8AndSize(spec_obj, &sp_len);
      if (sp_ptr == nullptr) {
        throw py::error_already_set();
      }
      spec_sv = std::string_view(sp_ptr, static_cast<size_t>(sp_len));
    }

    PyObject* val_obj = PyObject_GetAttr(interp, kAttrValue);
    if (val_obj == nullptr) {
      throw py::error_already_set();
    }
    py::object val_owner = py::reinterpret_steal<py::object>(val_obj);
    AppendPySlotDirect(&q, val_obj, spec_sv, encode_fn);
  }

  PyObject* tail_obj = s_items[ni];
  if (!PyUnicode_Check(tail_obj)) {
    throw py::type_error("Template static segments must be str");
  }
  Py_ssize_t tail_len = 0;
  const char* tail_ptr = PyUnicode_AsUTF8AndSize(tail_obj, &tail_len);
  if (tail_ptr == nullptr) {
    throw py::error_already_set();
  }
  if (tail_len > 0) {
    ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendRawSegment(
        &q, std::string(tail_ptr, static_cast<size_t>(tail_len))));
  }
  return q;
}

std::string CellKindName(sql::ReadContext::CellKind kind) {
  switch (kind) {
    case sql::ReadContext::CellKind::kNull:
      return "null";
    case sql::ReadContext::CellKind::kBool:
      return "bool";
    case sql::ReadContext::CellKind::kInt64:
      return "int64";
    case sql::ReadContext::CellKind::kDouble:
      return "double";
    case sql::ReadContext::CellKind::kText:
      return "text";
    case sql::ReadContext::CellKind::kBlob:
      return "blob";
    case sql::ReadContext::CellKind::kPgTextWire:
      return "pg_text";
  }
  return "null";
}

py::object SqlValueToPython(const sql::SqlValue& val) {
  if (std::holds_alternative<std::monostate>(val.data)) {
    return py::none();
  }
  if (std::holds_alternative<bool>(val.data)) {
    return py::bool_(std::get<bool>(val.data));
  }
  if (std::holds_alternative<int64_t>(val.data)) {
    return py::int_(std::get<int64_t>(val.data));
  }
  if (std::holds_alternative<double>(val.data)) {
    return py::float_(std::get<double>(val.data));
  }
  if (std::holds_alternative<std::string>(val.data)) {
    return py::str(std::get<std::string>(val.data));
  }
  if (std::holds_alternative<sql::BlobData>(val.data)) {
    const auto& blob = std::get<sql::BlobData>(val.data);
    const std::string_view sv = blob.view();
    return py::bytes(sv.data(), sv.size());
  }
  if (std::holds_alternative<sql::UuidData>(val.data)) {
    return py::str(std::get<sql::UuidData>(val.data).canonical);
  }
  if (std::holds_alternative<sql::TimestampMicrosData>(val.data)) {
    return py::int_(std::get<sql::TimestampMicrosData>(val.data).micros);
  }
  if (std::holds_alternative<sql::JsonData>(val.data)) {
    return py::str(std::get<sql::JsonData>(val.data).text);
  }
  if (const auto* be = val.AsBackendEncoded()) {
    if (be->is_null) {
      return py::none();
    }
    return py::bytes(be->payload.data(), be->payload.size());
  }
  return py::none();
}

// Builder for constructing Python-originated sql::Query objects.
// Security invariant: NEVER constructs Provenance::kCompileTime.
class PySqlQueryBuilder final {
 public:
  explicit PySqlQueryBuilder(std::optional<std::string> catalogue_id)
      : query_(sql::internal::QueryBuilderAccess::MakeWithProvenance(
            catalogue_id.has_value() ? sql::Provenance::kApprovedCatalogue
                                     : sql::Provenance::kPythonTemplate,
            std::move(catalogue_id))) {}

  void AppendStatic(std::string segment) {
    ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendRawSegment(
        &query_, std::move(segment)));
  }

  void AppendParam(sql::SqlValue value) {
    sql::internal::QueryBuilderAccess::AppendParamValue(&query_,
                                                        std::move(value));
  }

  void AppendList(std::vector<sql::SqlValue> values) {
    ThrowIfNotOk(sql::internal::QueryBuilderAccess::AppendListValues(
        &query_, std::move(values)));
  }

  void AppendIdentifier(sql::Identifier id) {
    sql::internal::QueryBuilderAccess::AppendIdentifier(&query_, std::move(id));
  }

  void AppendQualifiedIdentifier(sql::QualifiedIdentifier qid) {
    sql::internal::QueryBuilderAccess::AppendQualifiedIdentifier(
        &query_, std::move(qid));
  }

  void AppendSubquery(const sql::Query& sub) {
    ThrowIfNotOk(
        sql::internal::QueryBuilderAccess::AppendSubquery(&query_, sub));
  }

  void RequireFeature(sql::BackendFeature feature) {
    query_.RequireFeature(feature);
  }

  void RequireDialect(sql::Dialect dialect) { query_.RequireDialect(dialect); }

  [[nodiscard]] sql::Query Build() const { return query_; }

 private:
  sql::Query query_;
};

struct PyQueryOptions {
  std::optional<double> timeout_seconds{};
  size_t max_rows = 0;
  size_t max_bytes = 0;

  [[nodiscard]] sql::QueryOptions ToNative() const {
    sql::QueryOptions opts;
    if (timeout_seconds.has_value()) {
      opts.timeout = absl::Seconds(*timeout_seconds);
    }
    opts.max_rows = max_rows;
    opts.max_bytes = max_bytes;
    return opts;
  }
};

sql::QueryOptions ExtractQueryOptions(
    const std::optional<PyQueryOptions>& options) {
  if (!options.has_value()) {
    return {};
  }
  return options->ToNative();
}

// Converts a RowView during streaming into a materialized PySqlRow while the
// callback is invoked with the GIL held.
PySqlRow MaterializeRowView(
    const sql::RowView& view, sql::Dialect dialect,
    std::shared_ptr<const std::vector<std::string>>* absl_nonnull
        columns_cache) {
  if (*columns_cache == nullptr) {
    auto cols = std::make_shared<std::vector<std::string>>(
        view.columns().begin(), view.columns().end());
    *columns_cache = std::move(cols);
  }
  std::vector<sql::OwnedCell> cells;
  cells.reserve(view.size());
  for (size_t i = 0; i < view.size(); ++i) {
    sql::OwnedCell owned;
    if (view.IsNull(i)) {
      owned.kind = sql::ReadContext::CellKind::kNull;
    } else if (dialect == sql::Dialect::kPostgres) {
      if (auto raw = view.RawTextView(i); raw.has_value()) {
        owned.kind = sql::ReadContext::CellKind::kPgTextWire;
        owned.bytes.assign(raw->data(), raw->size());
      }
    } else {
      auto val = view.Get<sql::SqlValue>(i);
      if (val.ok()) {
        if (std::holds_alternative<std::monostate>(val->data)) {
          owned.kind = sql::ReadContext::CellKind::kNull;
        } else if (std::holds_alternative<bool>(val->data)) {
          owned.kind = sql::ReadContext::CellKind::kBool;
          owned.bool_val = std::get<bool>(val->data);
        } else if (std::holds_alternative<int64_t>(val->data)) {
          owned.kind = sql::ReadContext::CellKind::kInt64;
          owned.int_val = std::get<int64_t>(val->data);
        } else if (std::holds_alternative<double>(val->data)) {
          owned.kind = sql::ReadContext::CellKind::kDouble;
          owned.double_val = std::get<double>(val->data);
        } else if (std::holds_alternative<std::string>(val->data)) {
          owned.kind = sql::ReadContext::CellKind::kText;
          owned.bytes = std::get<std::string>(val->data);
        } else if (std::holds_alternative<sql::BlobData>(val->data)) {
          owned.kind = sql::ReadContext::CellKind::kBlob;
          const auto sv = std::get<sql::BlobData>(val->data).view();
          owned.bytes.assign(sv.data(), sv.size());
        }
      }
    }
    cells.push_back(std::move(owned));
  }
  return PySqlRow::FromOwned(sql::Row(*columns_cache, std::move(cells)),
                             *columns_cache);
}

// Runs a native streaming QueryRows with GIL released around C++ execution and
// re-acquired for each Python callback invocation.
absl::Status RunPythonRowStream(
    const std::function<absl::Status(sql::RowCallback)>& runner,
    const py::function& on_row, sql::Dialect dialect) {
  std::shared_ptr<const std::vector<std::string>> cols_cache;
  py::object py_exc_type;
  py::object py_exc_val;
  py::object py_exc_tb;
  bool has_py_exc = false;

  absl::Status status;
  {
    py::gil_scoped_release release;
    status = runner([&](const sql::RowView& view) -> absl::Status {
      py::gil_scoped_acquire acquire;
      PySqlRow row = MaterializeRowView(view, dialect, &cols_cache);
      try {
        py::object res = on_row(std::move(row));
        if (py::isinstance<py::bool_>(res) && !res.cast<bool>()) {
          return sql::StopStreaming();
        }
        return absl::OkStatus();
      } catch (py::error_already_set& err) {
        if (err.matches(PyExc_StopIteration)) {
          err.restore();
          PyErr_Clear();
          return sql::StopStreaming();
        }
        py_exc_type = py::reinterpret_borrow<py::object>(err.type());
        py_exc_val = py::reinterpret_borrow<py::object>(err.value());
        py_exc_tb = py::reinterpret_borrow<py::object>(err.trace());
        has_py_exc = true;
        err.restore();
        PyErr_Clear();
        return absl::CancelledError("Python row callback raised an exception");
      }
    });
  }

  if (has_py_exc) {
    PyErr_Restore(py_exc_type.release().ptr(), py_exc_val.release().ptr(),
                  py_exc_tb.release().ptr());
    throw py::error_already_set();
  }
  return status;
}

absl::StatusOr<PySqlRow> QueryOneFromExecutor(
    sql::Executor& exec, const sql::Query& query,
    const sql::QueryOptions& opts) {
  auto rs = exec.Query(query, opts);
  if (!rs.ok()) {
    return rs.status();
  }
  if (rs->rows.empty()) {
    return absl::NotFoundError("Expected exactly one SQL row, got zero");
  }
  if (rs->rows.size() > 1) {
    return absl::FailedPreconditionError(
        "Expected exactly one SQL row, got multiple");
  }
  return PySqlRow::FromOwned(std::move(rs->rows[0]), rs->columns);
}

absl::StatusOr<std::optional<PySqlRow>> QueryOptionalFromExecutor(
    sql::Executor& exec, const sql::Query& query,
    const sql::QueryOptions& opts) {
  auto rs = exec.Query(query, opts);
  if (!rs.ok()) {
    return rs.status();
  }
  if (rs->rows.empty()) {
    return std::optional<PySqlRow>{std::nullopt};
  }
  if (rs->rows.size() > 1) {
    return absl::FailedPreconditionError(
        "Expected at most one SQL row, got multiple");
  }
  return std::optional<PySqlRow>{
      PySqlRow::FromOwned(std::move(rs->rows[0]), rs->columns)};
}

// Relational wrappers bridging PySqlExpr to native a11::sql specs.
struct PyProjection {
  PySqlExpr expr;
  std::optional<std::string> alias{};

  [[nodiscard]] sql::Projection ToNative() const {
    return sql::Projection{.expr = expr.ptr, .alias = alias};
  }
};

struct PyJoinClause {
  sql::JoinKind kind = sql::JoinKind::kInner;
  std::string table{};
  std::optional<std::string> alias{};
  std::optional<PySqlExpr> on{};

  [[nodiscard]] sql::JoinClause ToNative() const {
    return sql::JoinClause{
        .kind = kind,
        .table = table,
        .alias = alias,
        .on = on.has_value() ? on->ptr : nullptr,
    };
  }
};

struct PyOrderByItem {
  PySqlExpr expr;
  bool desc = false;
  sql::NullsOrder nulls = sql::NullsOrder::kDefault;

  [[nodiscard]] sql::OrderByItem ToNative() const {
    return sql::OrderByItem{.expr = expr.ptr, .desc = desc, .nulls = nulls};
  }
};

struct PySelectSpec {
  std::string table{};
  std::optional<std::string> alias{};
  bool distinct = false;
  std::vector<PyProjection> projections{};
  std::vector<PyJoinClause> joins{};
  std::optional<PySqlExpr> where{};
  std::vector<PySqlExpr> group_by{};
  std::optional<PySqlExpr> having{};
  std::vector<PyOrderByItem> order_by{};
  std::optional<int64_t> limit{};
  std::optional<int64_t> offset{};
  sql::RowLockMode row_lock = sql::RowLockMode::kNone;

  [[nodiscard]] sql::SelectSpec ToNative() const {
    sql::SelectSpec spec;
    spec.table = table;
    spec.alias = alias;
    spec.distinct = distinct;
    spec.projections.reserve(projections.size());
    for (const auto& p : projections) {
      spec.projections.push_back(p.ToNative());
    }
    spec.joins.reserve(joins.size());
    for (const auto& j : joins) {
      spec.joins.push_back(j.ToNative());
    }
    if (where.has_value()) {
      spec.where = where->ptr;
    }
    spec.group_by.reserve(group_by.size());
    for (const auto& g : group_by) {
      spec.group_by.push_back(g.ptr);
    }
    if (having.has_value()) {
      spec.having = having->ptr;
    }
    spec.order_by.reserve(order_by.size());
    for (const auto& o : order_by) {
      spec.order_by.push_back(o.ToNative());
    }
    spec.limit = limit;
    spec.offset = offset;
    spec.row_lock = row_lock;
    return spec;
  }
};

struct PyAssignment {
  std::string column{};
  PySqlExpr value;

  [[nodiscard]] sql::Assignment ToNative() const {
    return sql::Assignment{.column = column, .value = value.ptr};
  }
};

struct PyUpdateSpec {
  std::string table{};
  std::vector<PyAssignment> assignments{};
  std::optional<PySqlExpr> where{};
  std::vector<std::string> returning{};

  [[nodiscard]] sql::UpdateSpec ToNative() const {
    sql::UpdateSpec spec;
    spec.table = table;
    spec.assignments.reserve(assignments.size());
    for (const auto& a : assignments) {
      spec.assignments.push_back(a.ToNative());
    }
    if (where.has_value()) {
      spec.where = where->ptr;
    }
    spec.returning = returning;
    return spec;
  }
};

struct PyDeleteSpec {
  std::string table{};
  std::optional<PySqlExpr> where{};
  std::vector<std::string> returning{};

  [[nodiscard]] sql::DeleteSpec ToNative() const {
    sql::DeleteSpec spec;
    spec.table = table;
    if (where.has_value()) {
      spec.where = where->ptr;
    }
    spec.returning = returning;
    return spec;
  }
};

// Prepared statement wrapper keeping its parent owner alive.
struct PyPreparedStatement {
  std::shared_ptr<void> owner;
  std::shared_ptr<sql::PreparedStatement> stmt;
  sql::Dialect dialect = sql::Dialect::kSqlite;

  PySqlResultSet Query(const std::vector<sql::SqlValue>& params,
                       const std::optional<PyQueryOptions>& options) {
    const sql::QueryOptions opts = ExtractQueryOptions(options);
    auto rs = ValueWithoutGil(
        [&] { return stmt->Query(std::span<const sql::SqlValue>(params), opts); });
    return PySqlResultSet::FromNative(std::move(rs));
  }

  PySqlResultSet QueryFast(const py::object& params_obj,
                           const py::object& encode_fn,
                           const std::optional<PyQueryOptions>& options) {
    PyObject* fast =
        PySequence_Fast(params_obj.ptr(), "params must be a sequence");
    if (fast == nullptr) {
      throw py::error_already_set();
    }
    py::object seq_owner = py::reinterpret_steal<py::object>(fast);
    const Py_ssize_t n = PySequence_Fast_GET_SIZE(fast);
    PyObject** items = PySequence_Fast_ITEMS(fast);
    absl::InlinedVector<sql::SqlValue, 8> encoded;
    encoded.reserve(static_cast<size_t>(n));
    for (Py_ssize_t i = 0; i < n; ++i) {
      encoded.push_back(EncodeScalarPyObject(items[i], encode_fn));
    }
    const sql::QueryOptions opts = ExtractQueryOptions(options);
    auto rs = ValueWithoutGil([&] {
      return stmt->Query(
          std::span<const sql::SqlValue>(encoded.data(), encoded.size()), opts);
    });
    return PySqlResultSet::FromNative(std::move(rs));
  }

  int64_t Execute(const std::vector<sql::SqlValue>& params,
                  const std::optional<PyQueryOptions>& options) {
    const sql::QueryOptions opts = ExtractQueryOptions(options);
    return ValueWithoutGil([&] {
      return stmt->Execute(std::span<const sql::SqlValue>(params), opts);
    });
  }

  int64_t ExecuteFast(const py::object& params_obj, const py::object& encode_fn,
                      const std::optional<PyQueryOptions>& options) {
    PyObject* fast =
        PySequence_Fast(params_obj.ptr(), "params must be a sequence");
    if (fast == nullptr) {
      throw py::error_already_set();
    }
    py::object seq_owner = py::reinterpret_steal<py::object>(fast);
    const Py_ssize_t n = PySequence_Fast_GET_SIZE(fast);
    PyObject** items = PySequence_Fast_ITEMS(fast);
    absl::InlinedVector<sql::SqlValue, 8> encoded;
    encoded.reserve(static_cast<size_t>(n));
    for (Py_ssize_t i = 0; i < n; ++i) {
      encoded.push_back(EncodeScalarPyObject(items[i], encode_fn));
    }
    const sql::QueryOptions opts = ExtractQueryOptions(options);
    return ValueWithoutGil([&] {
      return stmt->Execute(
          std::span<const sql::SqlValue>(encoded.data(), encoded.size()), opts);
    });
  }

  void QueryRows(const std::vector<sql::SqlValue>& params,
                 const py::function& on_row,
                 const std::optional<PyQueryOptions>& options) {
    const sql::QueryOptions opts = ExtractQueryOptions(options);
    absl::Status st = RunPythonRowStream(
        [&](sql::RowCallback cb) {
          return stmt->QueryRows(std::span<const sql::SqlValue>(params),
                                 std::move(cb), opts);
        },
        on_row, dialect);
    ThrowIfNotOk(st);
  }
};

#ifdef A11_BUILD_SQLITE
struct PySqliteOptions {
  std::string path = ":memory:";
  bool read_only = false;
  bool create_if_missing = true;
  bool uri = false;
  bool wal_mode = true;
  sql::SqliteSynchronous synchronous = sql::SqliteSynchronous::kNormal;
  bool foreign_keys = true;
  bool temp_store_memory = false;
  bool auto_vacuum_incremental = false;
  int64_t page_size = 0;
  int64_t cache_size = 0;
  double busy_retry_budget_seconds = 10.0;
  size_t statement_cache_capacity = 128;
  int max_sql_length = 1024 * 1024;
  int max_blob_length = 64 * 1024 * 1024;
  std::string vfs_name{};
  sql::ExecutionPolicy policy = sql::ExecutionPolicy::kCompileTimeOnly;
  std::optional<PyApprovedCatalogue> catalogue{};
  bool allow_explicit_raw_sql = false;

  [[nodiscard]] sql::SqliteOptions ToNative() const {
    sql::SqliteOptions o;
    o.path = path;
    o.read_only = read_only;
    o.create_if_missing = create_if_missing;
    o.uri = uri;
    o.wal_mode = wal_mode;
    o.synchronous = synchronous;
    o.foreign_keys = foreign_keys;
    o.temp_store_memory = temp_store_memory;
    o.auto_vacuum_incremental = auto_vacuum_incremental;
    o.page_size = page_size;
    o.cache_size = cache_size;
    o.busy_retry_budget = absl::Seconds(busy_retry_budget_seconds);
    o.statement_cache_capacity = statement_cache_capacity;
    o.max_sql_length = max_sql_length;
    o.max_blob_length = max_blob_length;
    o.vfs_name = vfs_name;
    o.policy = policy;
    if (catalogue.has_value()) {
      o.catalogue = catalogue->ptr;
    }
    o.allow_explicit_raw_sql = allow_explicit_raw_sql;
    return o;
  }
};

struct PySqliteBlob {
  std::shared_ptr<sql::SqliteConnection> conn;
  sql::SqliteBlob blob;
};

struct PySqliteExtension {
  std::shared_ptr<sql::SqliteConnection> conn;
};

struct PySqlTransaction {
  std::shared_ptr<sql::SqliteConnection> conn;
  std::shared_ptr<sql::SqliteTransaction> tx;
};

struct PySqliteConnection {
  std::shared_ptr<sql::SqliteConnection> conn;
};
#endif

#ifdef A11_BUILD_POSTGRES_SQL
struct PyPostgresOptions {
  std::string host = "127.0.0.1";
  uint16_t port = 5432;
  std::string user = "postgres";
  std::string password{};
  std::string database = "postgres";
  std::string schema{};
  std::string application_name = "a11-sql";
  std::string ssl_mode{};
  int connect_timeout_ms = 10000;
  int io_timeout_ms = 10000;
  size_t pool_size = 6;
  size_t max_pipeline_depth = 16;
  size_t io_loops = 1;
  bool use_shared_uv_loop = true;
  size_t statement_cache_capacity = 256;
  sql::ExecutionPolicy policy = sql::ExecutionPolicy::kCompileTimeOnly;
  std::optional<PyApprovedCatalogue> catalogue{};
  bool allow_explicit_raw_sql = false;

  [[nodiscard]] sql::PostgresOptions ToNative() const {
    sql::PostgresOptions o;
    o.host = host;
    o.port = port;
    o.user = user;
    o.password = password;
    o.database = database;
    o.schema = schema;
    o.application_name = application_name;
    o.ssl_mode = ssl_mode;
    o.connect_timeout_ms = connect_timeout_ms;
    o.io_timeout_ms = io_timeout_ms;
    o.pool_size = pool_size;
    o.max_pipeline_depth = max_pipeline_depth;
    o.io_loops = io_loops;
    o.use_shared_uv_loop = use_shared_uv_loop;
    o.statement_cache_capacity = statement_cache_capacity;
    o.policy = policy;
    if (catalogue.has_value()) {
      o.catalogue = catalogue->ptr;
    }
    o.allow_explicit_raw_sql = allow_explicit_raw_sql;
    return o;
  }
};

struct PyPostgresExtension {
  std::shared_ptr<sql::PostgresPool> pool;
  std::shared_ptr<sql::PostgresTransaction> tx;
};

struct PyPostgresTransaction {
  std::shared_ptr<sql::PostgresPool> pool;
  std::shared_ptr<sql::PostgresTransaction> tx;
};

struct PyPostgresPool {
  std::shared_ptr<sql::PostgresPool> pool;
};
#endif

}  // namespace

void BindSql(py::module_& module) {
  py::module_ m = module.def_submodule(
      "sql", "Native trusted SQL engine, relational compiler, and drivers.");

  // ---- Enums ----
  py::enum_<sql::Provenance>(m, "Provenance",
                             "Origin provenance of SQL syntax.")
      .value("COMPILE_TIME", sql::Provenance::kCompileTime)
      .value("RELATIONAL_COMPILER", sql::Provenance::kRelationalCompiler)
      .value("APPROVED_CATALOGUE", sql::Provenance::kApprovedCatalogue)
      .value("PYTHON_TEMPLATE", sql::Provenance::kPythonTemplate)
      .value("EXPLICIT_RAW", sql::Provenance::kExplicitRaw);

  py::enum_<sql::ExecutionPolicy>(
      m, "ExecutionPolicy",
      "Policy governing which query provenances a connection accepts.")
      .value("COMPILE_TIME_ONLY", sql::ExecutionPolicy::kCompileTimeOnly)
      .value("ALLOW_PYTHON_TEMPLATES",
             sql::ExecutionPolicy::kAllowPythonTemplates)
      .value("STRICT_CATALOGUE", sql::ExecutionPolicy::kStrictCatalogue);

  py::enum_<sql::Dialect>(m, "Dialect", "Target SQL backend dialect.")
      .value("SQLITE", sql::Dialect::kSqlite)
      .value("POSTGRES", sql::Dialect::kPostgres);

  py::enum_<sql::LogicalType>(m, "LogicalType",
                              "Portable logical scalar/column type.")
      .value("NULL", sql::LogicalType::kNull)
      .value("BOOL", sql::LogicalType::kBool)
      .value("INT64", sql::LogicalType::kInt64)
      .value("DOUBLE", sql::LogicalType::kDouble)
      .value("TEXT", sql::LogicalType::kText)
      .value("BLOB", sql::LogicalType::kBlob)
      .value("UUID", sql::LogicalType::kUuid)
      .value("TIMESTAMP_MICROS", sql::LogicalType::kTimestampMicros)
      .value("JSON", sql::LogicalType::kJson);

  py::enum_<sql::SupportLevel>(
      m, "SupportLevel",
      "Whether a backend supports a feature natively, via equivalence, or not.")
      .value("UNSUPPORTED", sql::SupportLevel::kUnsupported)
      .value("EQUIVALENT", sql::SupportLevel::kEquivalent)
      .value("NATIVE", sql::SupportLevel::kNative);

  py::enum_<sql::BackendFeature>(
      m, "BackendFeature", "Capabilities queried on a backend connection.")
      .value("RETURNING", sql::BackendFeature::kReturning)
      .value("ON_CONFLICT_UPSERT", sql::BackendFeature::kOnConflictUpsert)
      .value("SAVEPOINTS", sql::BackendFeature::kSavepoints)
      .value("FOREIGN_KEYS", sql::BackendFeature::kForeignKeys)
      .value("NULLS_ORDERING", sql::BackendFeature::kNullsOrdering)
      .value("IS_DISTINCT_FROM", sql::BackendFeature::kIsDistinctFrom)
      .value("CASE_INSENSITIVE_LIKE", sql::BackendFeature::kCaseInsensitiveLike)
      .value("ROW_LOCK_FOR_UPDATE", sql::BackendFeature::kRowLockForUpdate)
      .value("ROW_LOCK_SKIP_LOCKED", sql::BackendFeature::kRowLockSkipLocked)
      .value("PG_FULL_TEXT_SEARCH", sql::BackendFeature::kPgFullTextSearch)
      .value("PG_JSONB_OPERATORS", sql::BackendFeature::kPgJsonbOperators)
      .value("PG_ARRAYS", sql::BackendFeature::kPgArrays)
      .value("PG_COPY", sql::BackendFeature::kPgCopy)
      .value("PG_ADVISORY_LOCKS", sql::BackendFeature::kPgAdvisoryLocks)
      .value("SQLITE_INCREMENTAL_BLOB_IO",
             sql::BackendFeature::kSqliteIncrementalBlobIo)
      .value("SQLITE_FTS5", sql::BackendFeature::kSqliteFts5)
      .value("SQLITE_PRAGMAS", sql::BackendFeature::kSqlitePragmas)
      .value("SQLITE_CHANGE_HOOKS", sql::BackendFeature::kSqliteChangeHooks)
      .value("PREPARED_STATEMENTS", sql::BackendFeature::kPreparedStatements)
      .value("OUT_OF_BAND_CANCEL", sql::BackendFeature::kOutOfBandCancel);

  py::enum_<sql::TemplateSlotKind>(
      m, "TemplateSlotKind",
      "Slot kind recorded in a TemplateShape for ApprovedCatalogue matching.")
      .value("SCALAR", sql::TemplateSlotKind::kScalar)
      .value("LIST", sql::TemplateSlotKind::kList)
      .value("IDENTIFIER", sql::TemplateSlotKind::kIdentifier)
      .value("QUALIFIED_IDENTIFIER",
             sql::TemplateSlotKind::kQualifiedIdentifier)
      .value("FRAGMENT", sql::TemplateSlotKind::kFragment);

  py::enum_<sql::TxOptions::Isolation>(m, "TxIsolation",
                                       "Transaction isolation level.")
      .value("READ_COMMITTED", sql::TxOptions::Isolation::kReadCommitted)
      .value("REPEATABLE_READ", sql::TxOptions::Isolation::kRepeatableRead)
      .value("SERIALIZABLE", sql::TxOptions::Isolation::kSerializable);

  py::enum_<sql::TxOptions::SqliteMode>(m, "SqliteTxMode",
                                        "SQLite transaction lock mode.")
      .value("DEFERRED", sql::TxOptions::SqliteMode::kDeferred)
      .value("IMMEDIATE", sql::TxOptions::SqliteMode::kImmediate)
      .value("EXCLUSIVE", sql::TxOptions::SqliteMode::kExclusive);

  py::enum_<sql::JoinKind>(m, "JoinKind", "Relational JOIN kind.")
      .value("INNER", sql::JoinKind::kInner)
      .value("LEFT", sql::JoinKind::kLeft)
      .value("RIGHT", sql::JoinKind::kRight);

  py::enum_<sql::NullsOrder>(m, "NullsOrder", "NULLS FIRST/LAST ordering.")
      .value("DEFAULT", sql::NullsOrder::kDefault)
      .value("FIRST", sql::NullsOrder::kFirst)
      .value("LAST", sql::NullsOrder::kLast);

  py::enum_<sql::RowLockMode>(m, "RowLockMode", "SELECT row-locking mode.")
      .value("NONE", sql::RowLockMode::kNone)
      .value("FOR_UPDATE", sql::RowLockMode::kForUpdate)
      .value("FOR_UPDATE_SKIP_LOCKED", sql::RowLockMode::kForUpdateSkipLocked)
      .value("FOR_SHARE", sql::RowLockMode::kForShare);

  py::enum_<sql::ConflictAction>(m, "ConflictAction",
                                 "INSERT ON CONFLICT resolution action.")
      .value("ERROR", sql::ConflictAction::kError)
      .value("DO_NOTHING", sql::ConflictAction::kDoNothing)
      .value("DO_UPDATE", sql::ConflictAction::kDoUpdate);

  py::enum_<sql::ForeignKeyAction>(m, "ForeignKeyAction",
                                   "Foreign key ON DELETE / ON UPDATE action.")
      .value("NO_ACTION", sql::ForeignKeyAction::kNoAction)
      .value("RESTRICT", sql::ForeignKeyAction::kRestrict)
      .value("CASCADE", sql::ForeignKeyAction::kCascade)
      .value("SET_NULL", sql::ForeignKeyAction::kSetNull);

#ifdef A11_BUILD_SQLITE
  py::enum_<sql::SqliteSynchronous>(m, "SqliteSynchronous",
                                    "SQLite PRAGMA synchronous mode.")
      .value("OFF", sql::SqliteSynchronous::kOff)
      .value("NORMAL", sql::SqliteSynchronous::kNormal)
      .value("FULL", sql::SqliteSynchronous::kFull);

  py::enum_<sql::SqliteCheckpointMode>(m, "SqliteCheckpointMode",
                                       "SQLite WAL checkpoint mode.")
      .value("PASSIVE", sql::SqliteCheckpointMode::kPassive)
      .value("FULL", sql::SqliteCheckpointMode::kFull)
      .value("RESTART", sql::SqliteCheckpointMode::kRestart)
      .value("TRUNCATE", sql::SqliteCheckpointMode::kTruncate);
#endif

#ifdef A11_BUILD_POSTGRES_SQL
  py::enum_<sql::PgCopyFormat>(m, "PgCopyFormat",
                               "PostgreSQL COPY FROM STDIN input format.")
      .value("AUTO", sql::PgCopyFormat::kAuto)
      .value("TEXT", sql::PgCopyFormat::kText)
      .value("CSV", sql::PgCopyFormat::kCsv);
#endif

  // ---- BackendCapabilities ----
  py::class_<sql::BackendCapabilities>(
      m, "BackendCapabilities",
      "Runtime capability matrix for a SQL backend connection.")
      .def(py::init<>(), "Construct default backend capabilities.")
      .def_readwrite("dialect", &sql::BackendCapabilities::dialect,
                     "Target dialect.")
      .def_readwrite("engine_version",
                     &sql::BackendCapabilities::engine_version,
                     "Human-readable engine version string.")
      .def_readwrite("version_number",
                     &sql::BackendCapabilities::version_number,
                     "Numeric engine version.")
      .def_readwrite("max_parameters",
                     &sql::BackendCapabilities::max_parameters,
                     "Maximum bound parameters in one query.")
      .def_readwrite("foreign_keys_enforced",
                     &sql::BackendCapabilities::foreign_keys_enforced,
                     "Whether foreign-key constraints are enforced.")
      .def_readwrite("read_only", &sql::BackendCapabilities::read_only,
                     "Whether the connection is read-only.")
      .def_readwrite("returning", &sql::BackendCapabilities::returning,
                     "RETURNING support level.")
      .def_readwrite("on_conflict_upsert",
                     &sql::BackendCapabilities::on_conflict_upsert,
                     "ON CONFLICT upsert support level.")
      .def_readwrite("savepoints", &sql::BackendCapabilities::savepoints,
                     "SAVEPOINT support level.")
      .def_readwrite("foreign_keys", &sql::BackendCapabilities::foreign_keys,
                     "Foreign keys support level.")
      .def_readwrite("nulls_ordering",
                     &sql::BackendCapabilities::nulls_ordering,
                     "NULLS FIRST/LAST ordering support level.")
      .def_readwrite("is_distinct_from",
                     &sql::BackendCapabilities::is_distinct_from,
                     "IS [NOT] DISTINCT FROM support level.")
      .def_readwrite("case_insensitive_like",
                     &sql::BackendCapabilities::case_insensitive_like,
                     "Case-insensitive LIKE / ILIKE support level.")
      .def_readwrite("row_lock_for_update",
                     &sql::BackendCapabilities::row_lock_for_update,
                     "SELECT ... FOR UPDATE support level.")
      .def_readwrite("row_lock_skip_locked",
                     &sql::BackendCapabilities::row_lock_skip_locked,
                     "SELECT ... FOR UPDATE SKIP LOCKED support level.")
      .def_readwrite("pg_full_text_search",
                     &sql::BackendCapabilities::pg_full_text_search,
                     "PostgreSQL full-text search support level.")
      .def_readwrite("pg_jsonb_operators",
                     &sql::BackendCapabilities::pg_jsonb_operators,
                     "PostgreSQL JSONB operators support level.")
      .def_readwrite("pg_arrays", &sql::BackendCapabilities::pg_arrays,
                     "PostgreSQL arrays support level.")
      .def_readwrite("pg_copy", &sql::BackendCapabilities::pg_copy,
                     "PostgreSQL COPY support level.")
      .def_readwrite("pg_advisory_locks",
                     &sql::BackendCapabilities::pg_advisory_locks,
                     "PostgreSQL advisory locks support level.")
      .def_readwrite("sqlite_incremental_blob_io",
                     &sql::BackendCapabilities::sqlite_incremental_blob_io,
                     "SQLite incremental BLOB I/O support level.")
      .def_readwrite("sqlite_fts5", &sql::BackendCapabilities::sqlite_fts5,
                     "SQLite FTS5 support level.")
      .def_readwrite("sqlite_pragmas",
                     &sql::BackendCapabilities::sqlite_pragmas,
                     "SQLite typed PRAGMA support level.")
      .def_readwrite("sqlite_change_hooks",
                     &sql::BackendCapabilities::sqlite_change_hooks,
                     "SQLite change hook support level.")
      .def_readwrite("prepared_statements",
                     &sql::BackendCapabilities::prepared_statements,
                     "Prepared statement support level.")
      .def_readwrite("out_of_band_cancel",
                     &sql::BackendCapabilities::out_of_band_cancel,
                     "Out-of-band query cancellation support level.")
      .def("support_for", &sql::BackendCapabilities::SupportFor,
           "Return the SupportLevel for a BackendFeature.", py::arg("feature"))
      .def("supports", &sql::BackendCapabilities::Supports,
           "Return whether a BackendFeature is supported.", py::arg("feature"))
      .def_static("default_sqlite", &sql::BackendCapabilities::DefaultSqlite,
                  "Return default capabilities for A11's bundled SQLite.")
      .def_static("default_postgres",
                  &sql::BackendCapabilities::DefaultPostgres,
                  "Return default capabilities for PostgreSQL 16+.");

  // ---- SqlValue & NativeSqlCell ----
  py::class_<sql::SqlValue>(
      m, "SqlValue", "Typed logical SQL scalar value bound to a parameter.")
      .def_static("null", &sql::SqlValue::Null, "Create a SQL NULL value.")
      .def_static("bool_", &sql::SqlValue::Bool, "Create a SQL boolean value.",
                  py::arg("value"))
      .def_static("int64", &sql::SqlValue::Int64,
                  "Create a signed 64-bit SQL integer value.", py::arg("value"))
      .def_static(
          "double_",
          [](double v) {
            sql::BindContext ctx;
            absl::Status st = ctx.BindDouble(v);
            return ValueOrThrow(ctx.Finalize(st));
          },
          "Create a finite SQL double value (rejects NaN/Inf).",
          py::arg("value"))
      .def_static("text", &sql::SqlValue::Text, "Create a SQL UTF-8 text value.",
                  py::arg("value"))
      .def_static(
          "blob",
          [](const py::bytes& data) {
            return sql::SqlValue::Blob(data.cast<std::string>());
          },
          "Create a SQL binary BLOB value.", py::arg("value"))
      .def_static(
          "shared_blob",
          [](const py::bytes& data) {
            auto shared = std::make_shared<std::string>(data.cast<std::string>());
            return sql::SqlValue::SharedBlob(std::move(shared));
          },
          "Create a shared immutable SQL binary BLOB value.", py::arg("value"))
      .def_static(
          "uuid",
          [](std::string_view canonical) {
            sql::BindContext ctx;
            absl::Status st = ctx.BindUuid(canonical);
            return ValueOrThrow(ctx.Finalize(st));
          },
          "Create a validated canonical SQL UUID value.", py::arg("value"))
      .def_static("timestamp_micros", &sql::SqlValue::TimestampMicros,
                  "Create a SQL UTC timestamp value in Unix microseconds.",
                  py::arg("micros"))
      .def_static(
          "json",
          [](std::string_view text) {
            sql::BindContext ctx;
            absl::Status st = ctx.BindJson(text);
            return ValueOrThrow(ctx.Finalize(st));
          },
          "Create a SQL JSON text value.", py::arg("value"))
      .def_property_readonly("is_null", &sql::SqlValue::is_null,
                             "Whether this value is SQL NULL.")
      .def_property_readonly("logical_type", &sql::SqlValue::logical_type,
                             "Logical SQL type of this value.")
      .def("to_python", &SqlValueToPython,
           "Convert this value into a plain Python scalar.")
      .def(
          "__eq__",
          [](const sql::SqlValue& a, const sql::SqlValue& b) { return a == b; },
          "Compare two SqlValue instances for equality.", py::arg("other"),
          py::is_operator());

  py::class_<NativeSqlCell>(
      m, "SqlCell", "Owned column cell metadata used by SQL ReadContext.")
      .def_readonly("column_index", &NativeSqlCell::column_index,
                    "Zero-based column index.")
      .def_readonly("column_name", &NativeSqlCell::column_name,
                    "Column name reported by the driver.")
      .def_property_readonly(
          "is_null",
          [](const NativeSqlCell& c) {
            return c.cell.kind == sql::ReadContext::CellKind::kNull;
          },
          "Whether this cell is SQL NULL.")
      .def_property_readonly(
          "kind",
          [](const NativeSqlCell& c) { return CellKindName(c.cell.kind); },
          "Storage kind of this cell.")
      .def(
          "to_python",
          [](const NativeSqlCell& c) { return CellToPython(c.cell); },
          "Convert this cell to a natural Python scalar.")
      .def(
          "read_bool",
          [](const NativeSqlCell& c) {
            sql::ReadContext ctx(c.column_index, c.column_name,
                                 c.cell.AsCell());
            return ValueOrThrow(ctx.Read<bool>());
          },
          "Decode this cell strictly as bool.")
      .def(
          "read_int64",
          [](const NativeSqlCell& c) {
            sql::ReadContext ctx(c.column_index, c.column_name,
                                 c.cell.AsCell());
            return ValueOrThrow(ctx.Read<int64_t>());
          },
          "Decode this cell strictly as int64.")
      .def(
          "read_double",
          [](const NativeSqlCell& c) {
            sql::ReadContext ctx(c.column_index, c.column_name,
                                 c.cell.AsCell());
            return ValueOrThrow(ctx.Read<double>());
          },
          "Decode this cell strictly as finite float.")
      .def(
          "read_text",
          [](const NativeSqlCell& c) {
            sql::ReadContext ctx(c.column_index, c.column_name,
                                 c.cell.AsCell());
            return ValueOrThrow(ctx.Read<std::string>());
          },
          "Decode this cell strictly as str.")
      .def(
          "read_blob",
          [](const NativeSqlCell& c) {
            sql::ReadContext ctx(c.column_index, c.column_name,
                                 c.cell.AsCell());
            auto owned = ValueOrThrow(ctx.Read<sql::OwnedBlob>());
            return py::bytes(owned.bytes.data(), owned.bytes.size());
          },
          "Decode this cell strictly as bytes.")
      .def(
          "read_unix_micros",
          [](const NativeSqlCell& c) {
            sql::ReadContext ctx(c.column_index, c.column_name,
                                 c.cell.AsCell());
            auto um = ValueOrThrow(ctx.Read<sql::UnixMicros>());
            return absl::ToUnixMicros(um.value);
          },
          "Decode this cell as signed Unix epoch microseconds.")
      .def(
          "read_iso8601_utc_micros",
          [](const NativeSqlCell& c) {
            sql::ReadContext ctx(c.column_index, c.column_name,
                                 c.cell.AsCell());
            auto iso = ValueOrThrow(ctx.Read<sql::Iso8601Utc>());
            return absl::ToUnixMicros(iso.value);
          },
          "Decode an ISO-8601 / RFC 3339 UTC text cell as Unix microseconds.");

  // ---- Native C++ Uuid exposed via reusable ExposeNativeSqlType<T> bridge ----
  py::class_<sql::Uuid> uuid_cls(
      m, "Uuid",
      "Native C++ canonical UUID type whose C++ A11SqlBind/A11SqlRead codecs "
      "are exposed directly to Python via ExposeNativeSqlType<T>.");
  uuid_cls
      .def(py::init([](std::string_view text) {
             return ValueOrThrow(sql::Uuid::Parse(text));
           }),
           "Parse and validate a canonical hyphenated UUID string.",
           py::arg("text"))
      .def_static(
          "parse",
          [](std::string_view text) {
            return ValueOrThrow(sql::Uuid::Parse(text));
          },
          "Parse and validate a canonical hyphenated UUID string.",
          py::arg("text"))
      .def_property_readonly("value", &sql::Uuid::str,
                             "Canonical lowercase UUID string.")
      .def("__str__", &sql::Uuid::str, "Return the canonical UUID string.")
      .def(
          "__repr__",
          [](const sql::Uuid& self) { return "Uuid('" + self.str() + "')"; },
          "Return a debug representation.")
      .def(
          "__eq__",
          [](const sql::Uuid& a, const sql::Uuid& b) { return a == b; },
          "Compare two Uuid instances for equality.", py::arg("other"),
          py::is_operator())
      .def(
          "__hash__",
          [](const sql::Uuid& self) {
            return std::hash<std::string>{}(self.str());
          },
          "Return a hash of the canonical UUID string.");
  sql::python::ExposeNativeSqlType<sql::Uuid>(uuid_cls);

  // ---- Identifiers ----
  py::class_<sql::Identifier>(
      m, "Identifier", "Single validated, safely-quotable SQL identifier.")
      .def(py::init([](std::string_view name) {
             return ValueOrThrow(sql::Identifier::Create(name));
           }),
           "Create a validated SQL identifier.", py::arg("name"))
      .def_static(
          "create",
          [](std::string_view name) {
            return ValueOrThrow(sql::Identifier::Create(name));
          },
          "Create a validated SQL identifier.", py::arg("name"))
      .def_property_readonly("name", &sql::Identifier::name,
                             "Unquoted identifier name.")
      .def("quote", &sql::Identifier::Quote,
           "Return the double-quoted SQL identifier.")
      .def("__str__", &sql::Identifier::Quote,
           "Return the double-quoted SQL identifier.")
      .def(
          "__repr__",
          [](const sql::Identifier& self) {
            return "Identifier(" + self.Quote() + ")";
          },
          "Return a debug representation.")
      .def(
          "__eq__",
          [](const sql::Identifier& a, const sql::Identifier& b) {
            return a == b;
          },
          "Compare two identifiers for equality.", py::arg("other"),
          py::is_operator());

  py::class_<sql::QualifiedIdentifier>(
      m, "QualifiedIdentifier",
      "Component-wise validated qualified SQL identifier (e.g. schema.table).")
      .def(py::init([](const std::vector<std::string>& parts) {
             std::vector<sql::Identifier> ids;
             ids.reserve(parts.size());
             for (const auto& p : parts) {
               ids.push_back(ValueOrThrow(sql::Identifier::Create(p)));
             }
             return ValueOrThrow(
                 sql::QualifiedIdentifier::Create(std::move(ids)));
           }),
           "Create a qualified SQL identifier from component names.",
           py::arg("parts"))
      .def_static(
          "create",
          [](std::vector<sql::Identifier> parts) {
            return ValueOrThrow(
                sql::QualifiedIdentifier::Create(std::move(parts)));
          },
          "Create a qualified SQL identifier from Identifier components.",
          py::arg("parts"))
      .def_property_readonly("parts", &sql::QualifiedIdentifier::parts,
                             "Component Identifier list.")
      .def("quote", &sql::QualifiedIdentifier::Quote,
           "Return the component-wise double-quoted qualified SQL identifier.")
      .def("__str__", &sql::QualifiedIdentifier::Quote,
           "Return the component-wise quoted SQL identifier.")
      .def(
          "__repr__",
          [](const sql::QualifiedIdentifier& self) {
            return "QualifiedIdentifier(" + self.Quote() + ")";
          },
          "Return a debug representation.")
      .def(
          "__eq__",
          [](const sql::QualifiedIdentifier& a,
             const sql::QualifiedIdentifier& b) { return a == b; },
          "Compare two qualified identifiers for equality.", py::arg("other"),
          py::is_operator());

  // ---- TemplateShape & ApprovedCatalogue ----
  py::class_<sql::TemplateShape>(
      m, "TemplateShape",
      "Structural template shape verified by ApprovedCatalogue.")
      .def(py::init([](std::vector<std::string> static_segments,
                       std::vector<sql::TemplateSlotKind> slot_kinds) {
             return sql::TemplateShape{
                 .static_segments = std::move(static_segments),
                 .slot_kinds = std::move(slot_kinds),
             };
           }),
           "Construct a TemplateShape from static segments and slot kinds.",
           py::arg("static_segments"), py::arg("slot_kinds"))
      .def_readwrite("static_segments", &sql::TemplateShape::static_segments,
                     "Static SQL text segments separating holes.")
      .def_readwrite("slot_kinds", &sql::TemplateShape::slot_kinds,
                     "Slot kinds for each hole.")
      .def(
          "__eq__",
          [](const sql::TemplateShape& a, const sql::TemplateShape& b) {
            return a == b;
          },
          "Compare two template shapes for structural equality.",
          py::arg("other"), py::is_operator());

  py::class_<PyApprovedCatalogue>(
      m, "ApprovedCatalogue",
      "Host-controlled catalogue of approved Python SQL template shapes.")
      .def(py::init<>(), "Create an empty, unsealed ApprovedCatalogue.")
      .def(
          "register",
          [](PyApprovedCatalogue& self, std::string id,
             sql::TemplateShape shape) {
            ThrowIfNotOk(self.ptr->Register(std::move(id), std::move(shape)));
          },
          "Register a template shape under an id before sealing.",
          py::arg("id"), py::arg("shape"))
      .def(
          "seal", [](PyApprovedCatalogue& self) { self.ptr->Seal(); },
          "Seal the catalogue so no further shapes can be registered.")
      .def_property_readonly(
          "sealed",
          [](const PyApprovedCatalogue& self) { return self.ptr->sealed(); },
          "Whether the catalogue is sealed.")
      .def(
          "is_approved",
          [](const PyApprovedCatalogue& self, const sql::TemplateShape& shape) {
            return self.ptr->IsApproved(shape);
          },
          "Return whether a shape matches any registered entry.",
          py::arg("shape"))
      .def(
          "matches_id",
          [](const PyApprovedCatalogue& self, std::string_view id,
             const sql::TemplateShape& shape) {
            return self.ptr->MatchesId(id, shape);
          },
          "Return whether a shape matches a specific registered id.",
          py::arg("id"), py::arg("shape"));

  // ---- RenderedQuery, ExplicitRawSql, SqlQuery, _SqlQueryBuilder ----
  py::class_<sql::RenderedQuery>(
      m, "RenderedQuery",
      "Dialect-rendered SQL statement text with ordered bound parameters.")
      .def_readonly("dialect", &sql::RenderedQuery::dialect, "Target dialect.")
      .def_readonly("provenance", &sql::RenderedQuery::provenance,
                    "Weakest provenance carried by the query.")
      .def_readonly("sql", &sql::RenderedQuery::sql, "Rendered SQL text.")
      .def_readonly("params", &sql::RenderedQuery::params,
                    "Ordered bound SqlValue parameters.")
      .def_readonly("required_features",
                    &sql::RenderedQuery::required_features,
                    "Backend features required by this query.")
      .def_readonly("required_dialect", &sql::RenderedQuery::required_dialect,
                    "Optional dialect pinned by this query.");

  py::class_<sql::ExplicitRawSql>(
      m, "ExplicitRawSql",
      "Explicit escape hatch for intentional user-authored raw SQL.")
      .def_static(
          "unsafe_from_user_script",
          [](std::string sql_text, std::vector<sql::SqlValue> params) {
            return ValueOrThrow(sql::ExplicitRawSql::UnsafeFromUserScript(
                std::move(sql_text), std::move(params)));
          },
          "Create an ExplicitRawSql from user-authored SQL text.",
          py::arg("sql"), py::arg("params") = std::vector<sql::SqlValue>{})
      .def_property_readonly("sql", &sql::ExplicitRawSql::sql, "Raw SQL text.")
      .def_property_readonly("params", &sql::ExplicitRawSql::params,
                             "Ordered bound parameters.");

  py::class_<sql::Query>(
      m, "SqlQuery",
      "Immutable, structured, provenance-carrying SQL query.")
      .def_property_readonly("provenance", &sql::Query::provenance,
                             "Weakest provenance of this query.")
      .def_property_readonly("empty", &sql::Query::empty,
                             "Whether this query contains no parts.")
      .def_property_readonly(
          "required_features",
          [](const sql::Query& self) {
            const auto feats = self.required_features();
            return std::vector<sql::BackendFeature>(feats.begin(), feats.end());
          },
          "Backend features required by this query.")
      .def_property_readonly("required_dialect", &sql::Query::required_dialect,
                             "Optional dialect required by this query.")
      .def_property_readonly("catalogue_id", &sql::Query::catalogue_id,
                             "Optional ApprovedCatalogue id attached to query.")
      .def("extract_template_shape", &sql::Query::ExtractTemplateShape,
           "Extract the structural TemplateShape for catalogue verification.")
      .def(
          "render",
          [](const sql::Query& self, sql::Dialect dialect,
             const std::optional<sql::BackendCapabilities>& capabilities,
             bool allow_multi_statement) {
            const sql::BackendCapabilities* caps_ptr =
                capabilities.has_value() ? &(*capabilities) : nullptr;
            return ValueOrThrow(
                self.Render(dialect, caps_ptr, allow_multi_statement));
          },
          "Render this query for a target dialect.", py::arg("dialect"),
          py::arg("capabilities") = py::none(),
          py::arg("allow_multi_statement") = false)
      .def(
          "with_feature",
          [](const sql::Query& self, sql::BackendFeature feature) {
            sql::Query copy = self;
            copy.RequireFeature(feature);
            return copy;
          },
          "Return a copy declaring an explicit BackendFeature requirement.",
          py::arg("feature"))
      .def(
          "with_dialect",
          [](const sql::Query& self, sql::Dialect dialect) {
            sql::Query copy = self;
            copy.RequireDialect(dialect);
            return copy;
          },
          "Return a copy pinned to a specific SQL Dialect.",
          py::arg("dialect"));

  py::class_<PySqlQueryBuilder>(
      m, "_SqlQueryBuilder",
      "Internal builder for Python-template SqlQuery instances (never emits "
      "COMPILE_TIME provenance).")
      .def(py::init<std::optional<std::string>>(),
           "Create a builder with PYTHON_TEMPLATE or APPROVED_CATALOGUE "
           "provenance.",
           py::arg("catalogue_id") = py::none())
      .def("append_static", &PySqlQueryBuilder::AppendStatic,
           "Append a static SQL segment.", py::arg("segment"))
      .def("append_param", &PySqlQueryBuilder::AppendParam,
           "Append a bound scalar parameter.", py::arg("value"))
      .def("append_list", &PySqlQueryBuilder::AppendList,
           "Append a non-empty bound list parameter.", py::arg("values"))
      .def("append_identifier", &PySqlQueryBuilder::AppendIdentifier,
           "Append a validated SQL identifier.", py::arg("identifier"))
      .def("append_qualified_identifier",
           &PySqlQueryBuilder::AppendQualifiedIdentifier,
           "Append a validated qualified SQL identifier.",
           py::arg("identifier"))
      .def("append_subquery", &PySqlQueryBuilder::AppendSubquery,
           "Append a structured SqlQuery fragment.", py::arg("subquery"))
      .def("require_feature", &PySqlQueryBuilder::RequireFeature,
           "Require a BackendFeature on the built query.", py::arg("feature"))
      .def("require_dialect", &PySqlQueryBuilder::RequireDialect,
           "Pin the built query to a specific Dialect.", py::arg("dialect"))
      .def("build", &PySqlQueryBuilder::Build,
           "Finalize and return an immutable SqlQuery.");

  m.def(
      "_build_query_fast", &BuildQueryFastImpl,
      "Internal single-call fast SqlQuery builder for compiled Python "
      "templates.",
      py::arg("strings"), py::arg("values"), py::arg("specs"),
      py::arg("encode_fn"), py::arg("catalogue_id") = py::none());

  m.def(
      "_build_from_template", &BuildFromTemplateImpl,
      "Internal single-call fast SqlQuery builder for PEP 750 t-strings.",
      py::arg("template"), py::arg("encode_fn"),
      py::arg("catalogue_id") = py::none());

  m.def(
      "false_predicate", [] { return sql::Query(sql::FalsePredicate()); },
      "Return the compile-time portable false predicate ('1 = 0').");

  m.def(
      "check_execution_policy",
      [](const sql::Query& query, sql::ExecutionPolicy policy,
         const std::optional<PyApprovedCatalogue>& catalogue) {
        const sql::ApprovedCatalogue* cat_ptr =
            catalogue.has_value() ? catalogue->ptr.get() : nullptr;
        ThrowIfNotOk(sql::CheckExecutionPolicy(query, policy, cat_ptr));
      },
      "Validate a SqlQuery against an ExecutionPolicy and optional catalogue.",
      py::arg("query"), py::arg("policy"), py::arg("catalogue") = py::none());

  // ---- Rows, ResultSets, Options ----
  py::class_<PySqlRow>(m, "SqlRow", "Materialized, owned SQL result row.")
      .def("__len__", &PySqlRow::size, "Number of columns in this row.")
      .def_property_readonly("empty", &PySqlRow::empty,
                             "Whether this row has zero columns.")
      .def("columns", &PySqlRow::ColumnNames, "List of column names.")
      .def(
          "is_null",
          [](const PySqlRow& self, size_t index) {
            return self.row_ref().IsNull(index);
          },
          "Return whether the column at `index` is SQL NULL.", py::arg("index"))
      .def(
          "cell",
          [](const PySqlRow& self, size_t index) {
            return ValueOrThrow(self.CellAt(index));
          },
          "Return the owned SqlCell at `index`.", py::arg("index"))
      .def(
          "cell_by_name",
          [](const PySqlRow& self, std::string_view name) {
            const size_t idx = ValueOrThrow(self.ResolveColumnIndex(name));
            return ValueOrThrow(self.CellAt(idx));
          },
          "Return the owned SqlCell for column `name`.", py::arg("name"))
      .def(
          "value_at",
          [](const PySqlRow& self, py::ssize_t index) {
            const auto& cells = self.row_ref().cells();
            const py::ssize_t n = static_cast<py::ssize_t>(cells.size());
            if (index < 0) {
              index += n;
            }
            if (index < 0 || index >= n) {
              throw py::index_error("SQL row column index out of range");
            }
            return CellToPython(cells[static_cast<size_t>(index)]);
          },
          "Return the natural Python value at column `index` without wrapper "
          "allocation.",
          py::arg("index"))
      .def(
          "value_by_name",
          [](const PySqlRow& self, std::string_view name) {
            const size_t idx = ValueOrThrow(self.ResolveColumnIndex(name));
            const auto& cells = self.row_ref().cells();
            if (idx >= cells.size()) {
              ThrowStatus(
                  absl::OutOfRangeError("SQL row column index out of bounds"));
            }
            return CellToPython(cells[idx]);
          },
          "Return the natural Python value for column `name` without wrapper "
          "allocation.",
          py::arg("name"))
      .def(
          "values",
          [](const PySqlRow& self) {
            const auto& cells = self.row_ref().cells();
            PyObject* out = PyList_New(static_cast<Py_ssize_t>(cells.size()));
            if (out == nullptr) {
              throw py::error_already_set();
            }
            py::list owner = py::reinterpret_steal<py::list>(out);
            for (size_t i = 0; i < cells.size(); ++i) {
              PyObject* v = CellToPyObjectRaw(cells[i]);
              if (v == nullptr) {
                throw py::error_already_set();
              }
              PyList_SET_ITEM(out, static_cast<Py_ssize_t>(i), v);
            }
            return owner;
          },
          "Return all column values as natural Python scalars.")
      .def(
          "as_dict",
          [](const PySqlRow& self) {
            py::dict out;
            const auto& cells = self.row_ref().cells();
            const auto& cols = self.columns_ref();
            if (cols == nullptr || cols->size() != cells.size()) {
              ThrowStatus(absl::FailedPreconditionError(
                  "SQL row lacks matching column names for as_dict()"));
            }
            for (size_t i = 0; i < cells.size(); ++i) {
              py::str key((*cols)[i]);
              if (out.contains(key)) {
                ThrowStatus(absl::InvalidArgumentError(
                    "Ambiguous duplicate SQL column name in as_dict()"));
              }
              out[key] = CellToPython(cells[i]);
            }
            return out;
          },
          "Return this row as a dict mapping column names to Python values.")
      .def(
          "_decode_dataclass",
          [](const PySqlRow& self, const py::object& cls,
             const std::vector<size_t>& col_indices,
             const std::vector<int>& type_tags,
             const std::vector<bool>& nullables) {
            return DecodeOneRowDataclass(self.row_ref(),
                                         self.columns_ref().get(), cls.ptr(),
                                         col_indices, type_tags, nullables);
          },
          "Internal fast C++ dataclass decoder for one row.", py::arg("cls"),
          py::arg("col_indices"), py::arg("type_tags"), py::arg("nullables"));

  py::class_<PySqlResultSet>(m, "SqlResultSet",
                             "Materialized SQL query result set.")
      .def_property_readonly(
          "columns",
          [](const PySqlResultSet& self) {
            if (self.rs == nullptr || self.rs->columns == nullptr) {
              return py::list();
            }
            const auto& cols = *self.rs->columns;
            PyObject* out = PyList_New(static_cast<Py_ssize_t>(cols.size()));
            if (out == nullptr) {
              throw py::error_already_set();
            }
            py::list owner = py::reinterpret_steal<py::list>(out);
            for (size_t i = 0; i < cols.size(); ++i) {
              PyObject* s = PyUnicode_FromStringAndSize(
                  cols[i].data(), static_cast<Py_ssize_t>(cols[i].size()));
              if (s == nullptr) {
                throw py::error_already_set();
              }
              PyList_SET_ITEM(out, static_cast<Py_ssize_t>(i), s);
            }
            return owner;
          },
          "Column names in result order.")
      .def(
          "_columns_tuple",
          [](const PySqlResultSet& self) {
            if (self.rs == nullptr || self.rs->columns == nullptr) {
              return py::tuple();
            }
            const auto& cols = *self.rs->columns;
            PyObject* out = PyTuple_New(static_cast<Py_ssize_t>(cols.size()));
            if (out == nullptr) {
              throw py::error_already_set();
            }
            py::tuple owner = py::reinterpret_steal<py::tuple>(out);
            for (size_t i = 0; i < cols.size(); ++i) {
              PyObject* s = PyUnicode_FromStringAndSize(
                  cols[i].data(), static_cast<Py_ssize_t>(cols[i].size()));
              if (s == nullptr) {
                throw py::error_already_set();
              }
              PyTuple_SET_ITEM(out, static_cast<Py_ssize_t>(i), s);
            }
            return owner;
          },
          "Return column names as a tuple without intermediate list copy.")
      .def_property_readonly(
          "rows",
          [](const PySqlResultSet& self) {
            const size_t n = self.size();
            py::list out;
            for (size_t i = 0; i < n; ++i) {
              out.append(PySqlRow::FromResultSet(self.rs, i));
            }
            return out;
          },
          "Materialized SqlRow list (zero-copy views into result set).")
      .def_property_readonly("affected_rows", &PySqlResultSet::affected_rows,
                             "Number of rows affected by a write statement.")
      .def_property_readonly(
          "empty", &PySqlResultSet::empty,
          "Whether the result set contains zero rows.")
      .def("__len__", &PySqlResultSet::size,
           "Number of rows in the result set.")
      .def(
          "__getitem__",
          [](const PySqlResultSet& self, py::ssize_t index) -> PySqlRow {
            const py::ssize_t n = static_cast<py::ssize_t>(self.size());
            if (index < 0) {
              index += n;
            }
            if (index < 0 || index >= n) {
              throw py::index_error("SqlResultSet row index out of range");
            }
            return PySqlRow::FromResultSet(self.rs,
                                           static_cast<size_t>(index));
          },
          "Return the row at `index`.", py::arg("index"))
      .def(
          "to_tuples",
          [](const PySqlResultSet& self) {
            const size_t nrows = self.size();
            PyObject* out = PyList_New(static_cast<Py_ssize_t>(nrows));
            if (out == nullptr) {
              throw py::error_already_set();
            }
            py::list owner = py::reinterpret_steal<py::list>(out);
            for (size_t r = 0; r < nrows; ++r) {
              const auto& cells = self.rs->rows[r].cells();
              PyObject* tup =
                  PyTuple_New(static_cast<Py_ssize_t>(cells.size()));
              if (tup == nullptr) {
                throw py::error_already_set();
              }
              for (size_t c = 0; c < cells.size(); ++c) {
                PyObject* v = CellToPyObjectRaw(cells[c]);
                if (v == nullptr) {
                  Py_DECREF(tup);
                  throw py::error_already_set();
                }
                PyTuple_SET_ITEM(tup, static_cast<Py_ssize_t>(c), v);
              }
              PyList_SET_ITEM(out, static_cast<Py_ssize_t>(r), tup);
            }
            return owner;
          },
          "Return all rows directly as a list of tuples.")
      .def(
          "_decode_dataclass_rows",
          [](const PySqlResultSet& self, const py::object& cls,
             const std::vector<size_t>& col_indices,
             const std::vector<int>& type_tags,
             const std::vector<bool>& nullables) {
            if (self.rs == nullptr) {
              return py::list();
            }
            return DecodeAllRowsDataclass(*self.rs, cls.ptr(), col_indices,
                                          type_tags, nullables);
          },
          "Internal fast C++ batch dataclass decoder for all rows.",
          py::arg("cls"), py::arg("col_indices"), py::arg("type_tags"),
          py::arg("nullables"));

  py::class_<PyQueryOptions>(m, "QueryOptions",
                             "Per-query execution limits and timeout.")
      .def(py::init([](std::optional<double> timeout_seconds, size_t max_rows,
                       size_t max_bytes) {
             return PyQueryOptions{
                 .timeout_seconds = timeout_seconds,
                 .max_rows = max_rows,
                 .max_bytes = max_bytes,
             };
           }),
           "Construct per-query execution options.",
           py::arg("timeout_seconds") = py::none(), py::arg("max_rows") = 0,
           py::arg("max_bytes") = 0)
      .def_readwrite("timeout_seconds", &PyQueryOptions::timeout_seconds,
                     "Optional query timeout in seconds.")
      .def_readwrite("max_rows", &PyQueryOptions::max_rows,
                     "Maximum rows to read (0 = unlimited).")
      .def_readwrite("max_bytes", &PyQueryOptions::max_bytes,
                     "Maximum result bytes to read (0 = unlimited).");

  py::class_<sql::TxOptions>(m, "TxOptions", "Transaction configuration.")
      .def(py::init([](sql::TxOptions::Isolation isolation, bool read_only,
                       sql::TxOptions::SqliteMode sqlite_mode) {
             return sql::TxOptions{
                 .isolation = isolation,
                 .read_only = read_only,
                 .sqlite_mode = sqlite_mode,
             };
           }),
           "Construct transaction options.",
           py::arg("isolation") = sql::TxOptions::Isolation::kReadCommitted,
           py::arg("read_only") = false,
           py::arg("sqlite_mode") = sql::TxOptions::SqliteMode::kImmediate)
      .def_readwrite("isolation", &sql::TxOptions::isolation,
                     "Isolation level.")
      .def_readwrite("read_only", &sql::TxOptions::read_only,
                     "Whether the transaction is read-only.")
      .def_readwrite("sqlite_mode", &sql::TxOptions::sqlite_mode,
                     "SQLite lock acquisition mode.");

  // ---- Portable Relational IR ----
  py::class_<PySqlExpr>(
      m, "Expr", "Portable backend-neutral relational expression AST node.")
      .def_static(
          "col",
          [](std::string column) {
            return PySqlExpr{sql::Expr::Col(std::move(column))};
          },
          "Reference an unqualified column.", py::arg("column"))
      .def_static(
          "qualified_col",
          [](std::string alias, std::string column) {
            return PySqlExpr{
                sql::Expr::QualifiedCol(std::move(alias), std::move(column))};
          },
          "Reference a table-alias-qualified column.", py::arg("alias"),
          py::arg("column"))
      .def_static(
          "val",
          [](sql::SqlValue value) {
            return PySqlExpr{sql::Expr::Val(std::move(value))};
          },
          "Create a bound scalar literal expression.", py::arg("value"))
      .def_static(
          "eq",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Eq(lhs.ptr, rhs.ptr)};
          },
          "Equality comparison (=).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "ne",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Ne(lhs.ptr, rhs.ptr)};
          },
          "Inequality comparison (<>).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "lt",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Lt(lhs.ptr, rhs.ptr)};
          },
          "Less-than comparison (<).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "le",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Le(lhs.ptr, rhs.ptr)};
          },
          "Less-than-or-equal comparison (<=).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "gt",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Gt(lhs.ptr, rhs.ptr)};
          },
          "Greater-than comparison (>).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "ge",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Ge(lhs.ptr, rhs.ptr)};
          },
          "Greater-than-or-equal comparison (>=).", py::arg("lhs"),
          py::arg("rhs"))
      .def_static(
          "is_distinct_from",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::IsDistinctFrom(lhs.ptr, rhs.ptr)};
          },
          "NULL-safe inequality (IS DISTINCT FROM).", py::arg("lhs"),
          py::arg("rhs"))
      .def_static(
          "is_not_distinct_from",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::IsNotDistinctFrom(lhs.ptr, rhs.ptr)};
          },
          "NULL-safe equality (IS NOT DISTINCT FROM).", py::arg("lhs"),
          py::arg("rhs"))
      .def_static(
          "like",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Like(lhs.ptr, rhs.ptr)};
          },
          "LIKE pattern match.", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "ilike",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::ILike(lhs.ptr, rhs.ptr)};
          },
          "Case-insensitive LIKE / ILIKE pattern match.", py::arg("lhs"),
          py::arg("rhs"))
      .def_static(
          "and_",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::And(lhs.ptr, rhs.ptr)};
          },
          "Logical AND.", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "or_",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Or(lhs.ptr, rhs.ptr)};
          },
          "Logical OR.", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "add",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{
                sql::Expr::Bin(sql::Expr::BinaryOp::kAdd, lhs.ptr, rhs.ptr)};
          },
          "Arithmetic addition (+).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "sub",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{
                sql::Expr::Bin(sql::Expr::BinaryOp::kSub, lhs.ptr, rhs.ptr)};
          },
          "Arithmetic subtraction (-).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "concat",
          [](const PySqlExpr& lhs, const PySqlExpr& rhs) {
            return PySqlExpr{sql::Expr::Bin(sql::Expr::BinaryOp::kConcat,
                                            lhs.ptr, rhs.ptr)};
          },
          "String concatenation (||).", py::arg("lhs"), py::arg("rhs"))
      .def_static(
          "not_",
          [](const PySqlExpr& operand) {
            return PySqlExpr{sql::Expr::Not(operand.ptr)};
          },
          "Logical NOT.", py::arg("operand"))
      .def_static(
          "is_null",
          [](const PySqlExpr& operand) {
            return PySqlExpr{sql::Expr::IsNull(operand.ptr)};
          },
          "IS NULL predicate.", py::arg("operand"))
      .def_static(
          "is_not_null",
          [](const PySqlExpr& operand) {
            return PySqlExpr{sql::Expr::IsNotNull(operand.ptr)};
          },
          "IS NOT NULL predicate.", py::arg("operand"))
      .def_static(
          "lower",
          [](const PySqlExpr& operand) {
            return PySqlExpr{
                sql::Expr::Un(sql::Expr::UnaryOp::kLower, operand.ptr)};
          },
          "LOWER(expr) function.", py::arg("operand"))
      .def_static(
          "in_list",
          [](const PySqlExpr& lhs, std::vector<sql::SqlValue> values,
             bool negated) {
            return PySqlExpr{
                sql::Expr::In(lhs.ptr, std::move(values), negated)};
          },
          "IN (...) / NOT IN (...) list predicate.", py::arg("lhs"),
          py::arg("values"), py::arg("negated") = false)
      .def_static(
          "count_all", [] { return PySqlExpr{sql::Expr::CountAll()}; },
          "COUNT(*) aggregate.")
      .def_static(
          "count",
          [](const PySqlExpr& operand, bool distinct) {
            return PySqlExpr{sql::Expr::Count(operand.ptr, distinct)};
          },
          "COUNT([DISTINCT] expr) aggregate.", py::arg("operand"),
          py::arg("distinct") = false)
      .def_static(
          "sum",
          [](const PySqlExpr& operand) {
            return PySqlExpr{sql::Expr::Sum(operand.ptr)};
          },
          "SUM(expr) aggregate.", py::arg("operand"))
      .def_static(
          "min",
          [](const PySqlExpr& operand) {
            return PySqlExpr{std::make_shared<sql::Expr>(sql::Expr{
                sql::Expr::Aggregate{sql::Expr::AggOp::kMin, operand.ptr,
                                     false}})};
          },
          "MIN(expr) aggregate.", py::arg("operand"))
      .def_static(
          "max",
          [](const PySqlExpr& operand) {
            return PySqlExpr{std::make_shared<sql::Expr>(sql::Expr{
                sql::Expr::Aggregate{sql::Expr::AggOp::kMax, operand.ptr,
                                     false}})};
          },
          "MAX(expr) aggregate.", py::arg("operand"))
      .def_static(
          "coalesce",
          [](const std::vector<PySqlExpr>& args) {
            std::vector<std::shared_ptr<const sql::Expr>> ptrs;
            ptrs.reserve(args.size());
            for (const auto& a : args) {
              ptrs.push_back(a.ptr);
            }
            return PySqlExpr{std::make_shared<sql::Expr>(
                sql::Expr{sql::Expr::Coalesce{std::move(ptrs)}})};
          },
          "COALESCE(a, b, ...) expression.", py::arg("args"))
      .def_static(
          "now", [] { return PySqlExpr{sql::Expr::Now()}; },
          "CURRENT_TIMESTAMP expression.")
      .def_static(
          "extension",
          [](std::string kind, const sql::Query& fragment,
             std::vector<sql::BackendFeature> required_features,
             std::optional<sql::Dialect> required_dialect) {
            return PySqlExpr{sql::Expr::TrustedFragment(
                std::move(kind), fragment, std::move(required_features),
                required_dialect)};
          },
          "Open custom/backend-specific trusted relational expression.",
          py::arg("kind"), py::arg("fragment"),
          py::arg("required_features") = std::vector<sql::BackendFeature>{},
          py::arg("required_dialect") = py::none())
      .def_static(
          "pg_fts_match",
          [](std::string ts_config, const std::vector<PySqlExpr>& columns,
             std::string query_text) {
            std::vector<std::shared_ptr<const sql::Expr>> cols;
            cols.reserve(columns.size());
            for (const auto& c : columns) {
              cols.push_back(c.ptr);
            }
            return PySqlExpr{sql::Expr::Extension(
                "pg.fts_match", {sql::BackendFeature::kPgFullTextSearch},
                [cfg = std::move(ts_config), cols = std::move(cols),
                 qtext = std::move(query_text)](
                    sql::ExprEmitContext& ctx) -> absl::Status {
                  using namespace a11::sql::literals;
                  if (cols.empty()) {
                    return absl::InvalidArgumentError(
                        "pg_fts_match requires at least one column");
                  }
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql("(to_tsvector("_sql));
                  ABSL_RETURN_IF_ERROR(ctx.EmitValue(sql::SqlValue::Text(cfg)));
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql(", "_sql));
                  for (size_t i = 0; i < cols.size(); ++i) {
                    if (i > 0) {
                      ABSL_RETURN_IF_ERROR(ctx.EmitSql(" || ' ' || "_sql));
                    }
                    ABSL_RETURN_IF_ERROR(ctx.EmitExpr(cols[i]));
                  }
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql(") @@ to_tsquery("_sql));
                  ABSL_RETURN_IF_ERROR(ctx.EmitValue(sql::SqlValue::Text(cfg)));
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql(", "_sql));
                  ABSL_RETURN_IF_ERROR(
                      ctx.EmitValue(sql::SqlValue::Text(qtext)));
                  return ctx.EmitSql("))"_sql);
                },
                sql::Dialect::kPostgres)};
          },
          "PostgreSQL full-text search extension expression.",
          py::arg("ts_config"), py::arg("columns"), py::arg("query_text"))
      .def_static(
          "pg_jsonb_contains",
          [](const PySqlExpr& lhs, std::string json_text) {
            return PySqlExpr{sql::Expr::Extension(
                "pg.jsonb_contains", {sql::BackendFeature::kPgJsonbOperators},
                [left = lhs.ptr, json = std::move(json_text)](
                    sql::ExprEmitContext& ctx) -> absl::Status {
                  using namespace a11::sql::literals;
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql("("_sql));
                  ABSL_RETURN_IF_ERROR(ctx.EmitExpr(left));
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql(" @> "_sql));
                  ABSL_RETURN_IF_ERROR(ctx.EmitValue(sql::SqlValue::Json(json)));
                  return ctx.EmitSql("::jsonb)"_sql);
                },
                sql::Dialect::kPostgres)};
          },
          "PostgreSQL JSONB @> containment extension expression.",
          py::arg("lhs"), py::arg("json_text"))
      .def_static(
          "sqlite_fts5_match",
          [](std::string table_name, std::string match_query) {
            return PySqlExpr{sql::Expr::Extension(
                "sqlite.fts5_match", {sql::BackendFeature::kSqliteFts5},
                [table = std::move(table_name),
                 query = std::move(match_query)](
                    sql::ExprEmitContext& ctx) -> absl::Status {
                  using namespace a11::sql::literals;
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql("("_sql));
                  ABSL_RETURN_IF_ERROR(ctx.EmitIdentifier(table));
                  ABSL_RETURN_IF_ERROR(ctx.EmitSql(" MATCH "_sql));
                  ABSL_RETURN_IF_ERROR(
                      ctx.EmitValue(sql::SqlValue::Text(query)));
                  return ctx.EmitSql(")"_sql);
                },
                sql::Dialect::kSqlite)};
          },
          "SQLite FTS5 MATCH extension expression.", py::arg("table_name"),
          py::arg("match_query"));

  py::class_<PyProjection>(m, "Projection", "SELECT projection item.")
      .def(py::init([](PySqlExpr expr, std::optional<std::string> alias) {
             return PyProjection{.expr = std::move(expr),
                                 .alias = std::move(alias)};
           }),
           "Create a SELECT projection item.", py::arg("expr"),
           py::arg("alias") = py::none())
      .def_readwrite("expr", &PyProjection::expr, "Projected expression.")
      .def_readwrite("alias", &PyProjection::alias, "Optional column alias.");

  py::class_<PyJoinClause>(m, "JoinClause", "SELECT JOIN clause.")
      .def(py::init([](sql::JoinKind kind, std::string table,
                       std::optional<std::string> alias,
                       std::optional<PySqlExpr> on) {
             return PyJoinClause{
                 .kind = kind,
                 .table = std::move(table),
                 .alias = std::move(alias),
                 .on = std::move(on),
             };
           }),
           "Create a JOIN clause.", py::arg("kind"), py::arg("table"),
           py::arg("alias") = py::none(), py::arg("on") = py::none())
      .def_readwrite("kind", &PyJoinClause::kind, "Join kind.")
      .def_readwrite("table", &PyJoinClause::table, "Target table.")
      .def_readwrite("alias", &PyJoinClause::alias, "Optional table alias.")
      .def_readwrite("on", &PyJoinClause::on, "Join ON predicate.");

  py::class_<PyOrderByItem>(m, "OrderByItem", "SELECT ORDER BY item.")
      .def(py::init([](PySqlExpr expr, bool desc, sql::NullsOrder nulls) {
             return PyOrderByItem{
                 .expr = std::move(expr), .desc = desc, .nulls = nulls};
           }),
           "Create an ORDER BY item.", py::arg("expr"), py::arg("desc") = false,
           py::arg("nulls") = sql::NullsOrder::kDefault)
      .def_readwrite("expr", &PyOrderByItem::expr, "Sort key expression.")
      .def_readwrite("desc", &PyOrderByItem::desc, "Whether to sort DESC.")
      .def_readwrite("nulls", &PyOrderByItem::nulls, "NULLS ordering.");

  py::class_<PySelectSpec>(m, "SelectSpec", "Portable SELECT specification.")
      .def(py::init([](std::string table, std::optional<std::string> alias,
                       bool distinct, std::vector<PyProjection> projections,
                       std::vector<PyJoinClause> joins,
                       std::optional<PySqlExpr> where,
                       std::vector<PySqlExpr> group_by,
                       std::optional<PySqlExpr> having,
                       std::vector<PyOrderByItem> order_by,
                       std::optional<int64_t> limit,
                       std::optional<int64_t> offset,
                       sql::RowLockMode row_lock) {
             return PySelectSpec{
                 .table = std::move(table),
                 .alias = std::move(alias),
                 .distinct = distinct,
                 .projections = std::move(projections),
                 .joins = std::move(joins),
                 .where = std::move(where),
                 .group_by = std::move(group_by),
                 .having = std::move(having),
                 .order_by = std::move(order_by),
                 .limit = limit,
                 .offset = offset,
                 .row_lock = row_lock,
             };
           }),
           "Create a portable SELECT specification.", py::arg("table"),
           py::arg("alias") = py::none(), py::arg("distinct") = false,
           py::arg("projections") = std::vector<PyProjection>{},
           py::arg("joins") = std::vector<PyJoinClause>{},
           py::arg("where") = py::none(),
           py::arg("group_by") = std::vector<PySqlExpr>{},
           py::arg("having") = py::none(),
           py::arg("order_by") = std::vector<PyOrderByItem>{},
           py::arg("limit") = py::none(), py::arg("offset") = py::none(),
           py::arg("row_lock") = sql::RowLockMode::kNone)
      .def_readwrite("table", &PySelectSpec::table, "Primary table.")
      .def_readwrite("alias", &PySelectSpec::alias, "Optional table alias.")
      .def_readwrite("distinct", &PySelectSpec::distinct, "SELECT DISTINCT.")
      .def_readwrite("projections", &PySelectSpec::projections,
                     "Selected projections.")
      .def_readwrite("joins", &PySelectSpec::joins, "JOIN clauses.")
      .def_readwrite("where", &PySelectSpec::where, "Optional WHERE predicate.")
      .def_readwrite("group_by", &PySelectSpec::group_by, "GROUP BY keys.")
      .def_readwrite("having", &PySelectSpec::having,
                     "Optional HAVING predicate.")
      .def_readwrite("order_by", &PySelectSpec::order_by, "ORDER BY items.")
      .def_readwrite("limit", &PySelectSpec::limit, "Optional LIMIT.")
      .def_readwrite("offset", &PySelectSpec::offset, "Optional OFFSET.")
      .def_readwrite("row_lock", &PySelectSpec::row_lock, "Row lock mode.");

  py::class_<sql::InsertSpec>(m, "InsertSpec", "Portable INSERT specification.")
      .def(py::init([](std::string table, std::vector<std::string> columns,
                       std::vector<std::vector<sql::SqlValue>> rows,
                       sql::ConflictAction on_conflict,
                       std::vector<std::string> conflict_columns,
                       std::vector<std::string> update_columns,
                       std::vector<std::string> returning) {
             return sql::InsertSpec{
                 .table = std::move(table),
                 .columns = std::move(columns),
                 .rows = std::move(rows),
                 .on_conflict = on_conflict,
                 .conflict_columns = std::move(conflict_columns),
                 .update_columns = std::move(update_columns),
                 .returning = std::move(returning),
             };
           }),
           "Create a portable INSERT specification.", py::arg("table"),
           py::arg("columns") = std::vector<std::string>{},
           py::arg("rows") = std::vector<std::vector<sql::SqlValue>>{},
           py::arg("on_conflict") = sql::ConflictAction::kError,
           py::arg("conflict_columns") = std::vector<std::string>{},
           py::arg("update_columns") = std::vector<std::string>{},
           py::arg("returning") = std::vector<std::string>{})
      .def_readwrite("table", &sql::InsertSpec::table, "Target table.")
      .def_readwrite("columns", &sql::InsertSpec::columns, "Column names.")
      .def_readwrite("rows", &sql::InsertSpec::rows, "Rows of SqlValues.")
      .def_readwrite("on_conflict", &sql::InsertSpec::on_conflict,
                     "ON CONFLICT resolution.")
      .def_readwrite("conflict_columns", &sql::InsertSpec::conflict_columns,
                     "Conflict target columns.")
      .def_readwrite("update_columns", &sql::InsertSpec::update_columns,
                     "Columns updated on conflict.")
      .def_readwrite("returning", &sql::InsertSpec::returning,
                     "RETURNING column list.");

  py::class_<PyAssignment>(m, "Assignment", "UPDATE column assignment.")
      .def(py::init([](std::string column, PySqlExpr value) {
             return PyAssignment{
                 .column = std::move(column), .value = std::move(value)};
           }),
           "Create an UPDATE column assignment.", py::arg("column"),
           py::arg("value"))
      .def_readwrite("column", &PyAssignment::column, "Target column.")
      .def_readwrite("value", &PyAssignment::value, "Assigned expression.");

  py::class_<PyUpdateSpec>(m, "UpdateSpec", "Portable UPDATE specification.")
      .def(py::init([](std::string table, std::vector<PyAssignment> assignments,
                       std::optional<PySqlExpr> where,
                       std::vector<std::string> returning) {
             return PyUpdateSpec{
                 .table = std::move(table),
                 .assignments = std::move(assignments),
                 .where = std::move(where),
                 .returning = std::move(returning),
             };
           }),
           "Create a portable UPDATE specification.", py::arg("table"),
           py::arg("assignments") = std::vector<PyAssignment>{},
           py::arg("where") = py::none(),
           py::arg("returning") = std::vector<std::string>{})
      .def_readwrite("table", &PyUpdateSpec::table, "Target table.")
      .def_readwrite("assignments", &PyUpdateSpec::assignments,
                     "Column assignments.")
      .def_readwrite("where", &PyUpdateSpec::where, "Optional WHERE predicate.")
      .def_readwrite("returning", &PyUpdateSpec::returning,
                     "RETURNING column list.");

  py::class_<PyDeleteSpec>(m, "DeleteSpec", "Portable DELETE specification.")
      .def(py::init([](std::string table, std::optional<PySqlExpr> where,
                       std::vector<std::string> returning) {
             return PyDeleteSpec{
                 .table = std::move(table),
                 .where = std::move(where),
                 .returning = std::move(returning),
             };
           }),
           "Create a portable DELETE specification.", py::arg("table"),
           py::arg("where") = py::none(),
           py::arg("returning") = std::vector<std::string>{})
      .def_readwrite("table", &PyDeleteSpec::table, "Target table.")
      .def_readwrite("where", &PyDeleteSpec::where, "Optional WHERE predicate.")
      .def_readwrite("returning", &PyDeleteSpec::returning,
                     "RETURNING column list.");

  py::class_<sql::ForeignKeySpec>(m, "ForeignKeySpec",
                                  "Portable foreign key constraint.")
      .def(py::init([](std::vector<std::string> columns, std::string ref_table,
                       std::vector<std::string> ref_columns,
                       sql::ForeignKeyAction on_delete,
                       sql::ForeignKeyAction on_update) {
             return sql::ForeignKeySpec{
                 .columns = std::move(columns),
                 .ref_table = std::move(ref_table),
                 .ref_columns = std::move(ref_columns),
                 .on_delete = on_delete,
                 .on_update = on_update,
             };
           }),
           "Create a foreign key specification.", py::arg("columns"),
           py::arg("ref_table"), py::arg("ref_columns"),
           py::arg("on_delete") = sql::ForeignKeyAction::kRestrict,
           py::arg("on_update") = sql::ForeignKeyAction::kNoAction)
      .def_readwrite("columns", &sql::ForeignKeySpec::columns,
                     "Local column names.")
      .def_readwrite("ref_table", &sql::ForeignKeySpec::ref_table,
                     "Referenced table name.")
      .def_readwrite("ref_columns", &sql::ForeignKeySpec::ref_columns,
                     "Referenced column names.")
      .def_readwrite("on_delete", &sql::ForeignKeySpec::on_delete,
                     "ON DELETE action.")
      .def_readwrite("on_update", &sql::ForeignKeySpec::on_update,
                     "ON UPDATE action.");

  py::class_<sql::ColumnSchema>(m, "ColumnSchema",
                                "Portable table column definition.")
      .def(py::init([](std::string name, sql::LogicalType type, bool nullable,
                       bool primary_key, bool auto_increment, bool unique,
                       std::optional<sql::SqlValue> default_value,
                       bool default_now) {
             return sql::ColumnSchema{
                 .name = std::move(name),
                 .type = type,
                 .nullable = nullable,
                 .primary_key = primary_key,
                 .auto_increment = auto_increment,
                 .unique = unique,
                 .default_value = std::move(default_value),
                 .default_now = default_now,
             };
           }),
           "Create a portable column schema.", py::arg("name"),
           py::arg("type") = sql::LogicalType::kText,
           py::arg("nullable") = false, py::arg("primary_key") = false,
           py::arg("auto_increment") = false, py::arg("unique") = false,
           py::arg("default_value") = py::none(),
           py::arg("default_now") = false)
      .def_readwrite("name", &sql::ColumnSchema::name, "Column name.")
      .def_readwrite("type", &sql::ColumnSchema::type, "Logical column type.")
      .def_readwrite("nullable", &sql::ColumnSchema::nullable,
                     "Whether NULL is allowed.")
      .def_readwrite("primary_key", &sql::ColumnSchema::primary_key,
                     "Whether this column is the primary key.")
      .def_readwrite("auto_increment", &sql::ColumnSchema::auto_increment,
                     "Whether the column auto-increments.")
      .def_readwrite("unique", &sql::ColumnSchema::unique,
                     "Whether values must be unique.")
      .def_readwrite("default_value", &sql::ColumnSchema::default_value,
                     "Optional constant default SqlValue.")
      .def_readwrite("default_now", &sql::ColumnSchema::default_now,
                     "Whether default is CURRENT_TIMESTAMP.");

  py::class_<sql::UniqueConstraintSpec>(m, "UniqueConstraintSpec",
                                        "Portable table UNIQUE constraint.")
      .def(py::init([](std::vector<std::string> columns,
                       std::optional<std::string> name) {
             return sql::UniqueConstraintSpec{
                 .name = std::move(name), .columns = std::move(columns)};
           }),
           "Create a UNIQUE constraint.", py::arg("columns"),
           py::arg("name") = py::none())
      .def_readwrite("name", &sql::UniqueConstraintSpec::name,
                     "Optional constraint name.")
      .def_readwrite("columns", &sql::UniqueConstraintSpec::columns,
                     "Columns covered by the constraint.");

  py::class_<sql::IndexSchema>(m, "IndexSchema", "Portable CREATE INDEX spec.")
      .def(py::init([](std::string name, std::string table,
                       std::vector<std::string> columns, bool unique,
                       bool if_not_exists) {
             return sql::IndexSchema{
                 .name = std::move(name),
                 .table = std::move(table),
                 .columns = std::move(columns),
                 .unique = unique,
                 .if_not_exists = if_not_exists,
             };
           }),
           "Create a portable index schema.", py::arg("name"), py::arg("table"),
           py::arg("columns"), py::arg("unique") = false,
           py::arg("if_not_exists") = true)
      .def_readwrite("name", &sql::IndexSchema::name, "Index name.")
      .def_readwrite("table", &sql::IndexSchema::table, "Target table.")
      .def_readwrite("columns", &sql::IndexSchema::columns, "Indexed columns.")
      .def_readwrite("unique", &sql::IndexSchema::unique,
                     "Whether the index enforces uniqueness.")
      .def_readwrite("if_not_exists", &sql::IndexSchema::if_not_exists,
                     "Emit IF NOT EXISTS.");

  py::class_<sql::TableSchema>(m, "TableSchema", "Portable CREATE TABLE spec.")
      .def(py::init([](std::string name, std::vector<sql::ColumnSchema> columns,
                       bool if_not_exists,
                       std::vector<std::string> composite_primary_key,
                       std::vector<sql::UniqueConstraintSpec>
                           unique_constraints,
                       std::vector<sql::ForeignKeySpec> foreign_keys) {
             return sql::TableSchema{
                 .name = std::move(name),
                 .if_not_exists = if_not_exists,
                 .columns = std::move(columns),
                 .composite_primary_key = std::move(composite_primary_key),
                 .unique_constraints = std::move(unique_constraints),
                 .foreign_keys = std::move(foreign_keys),
             };
           }),
           "Create a portable table schema.", py::arg("name"),
           py::arg("columns") = std::vector<sql::ColumnSchema>{},
           py::arg("if_not_exists") = true,
           py::arg("composite_primary_key") = std::vector<std::string>{},
           py::arg("unique_constraints") =
               std::vector<sql::UniqueConstraintSpec>{},
           py::arg("foreign_keys") = std::vector<sql::ForeignKeySpec>{})
      .def_readwrite("name", &sql::TableSchema::name, "Table name.")
      .def_readwrite("if_not_exists", &sql::TableSchema::if_not_exists,
                     "Emit IF NOT EXISTS.")
      .def_readwrite("columns", &sql::TableSchema::columns, "Column list.")
      .def_readwrite("composite_primary_key",
                     &sql::TableSchema::composite_primary_key,
                     "Optional composite primary key columns.")
      .def_readwrite("unique_constraints",
                     &sql::TableSchema::unique_constraints,
                     "Table-level UNIQUE constraints.")
      .def_readwrite("foreign_keys", &sql::TableSchema::foreign_keys,
                     "Foreign key constraints.");

  py::class_<sql::AddColumnOp>(m, "AddColumnOp",
                               "Portable ALTER TABLE ADD COLUMN migration op.")
      .def(py::init([](std::string table, sql::ColumnSchema column) {
             return sql::AddColumnOp{
                 .table = std::move(table), .column = std::move(column)};
           }),
           "Create an ADD COLUMN migration op.", py::arg("table"),
           py::arg("column"))
      .def_readwrite("table", &sql::AddColumnOp::table, "Target table.")
      .def_readwrite("column", &sql::AddColumnOp::column, "Column to add.");

  py::class_<sql::DropIndexOp>(m, "DropIndexOp",
                               "Portable DROP INDEX migration op.")
      .def(py::init([](std::string name, bool if_exists) {
             return sql::DropIndexOp{
                 .name = std::move(name), .if_exists = if_exists};
           }),
           "Create a DROP INDEX migration op.", py::arg("name"),
           py::arg("if_exists") = true)
      .def_readwrite("name", &sql::DropIndexOp::name, "Index name.")
      .def_readwrite("if_exists", &sql::DropIndexOp::if_exists,
                     "Emit IF EXISTS.");

  py::class_<sql::DropTableOp>(m, "DropTableOp",
                               "Portable DROP TABLE migration op.")
      .def(py::init([](std::string name, bool if_exists, bool cascade) {
             return sql::DropTableOp{.name = std::move(name),
                                     .if_exists = if_exists,
                                     .cascade = cascade};
           }),
           "Create a DROP TABLE migration op.", py::arg("name"),
           py::arg("if_exists") = true, py::arg("cascade") = false)
      .def_readwrite("name", &sql::DropTableOp::name, "Table name.")
      .def_readwrite("if_exists", &sql::DropTableOp::if_exists,
                     "Emit IF EXISTS.")
      .def_readwrite("cascade", &sql::DropTableOp::cascade,
                     "Emit CASCADE when supported.");

  py::class_<sql::CompiledPlan>(
      m, "CompiledPlan",
      "Dialect-compiled relational plan carrying RELATIONAL_COMPILER "
      "provenance.")
      .def_readonly("dialect", &sql::CompiledPlan::dialect, "Target dialect.")
      .def_readonly("statements", &sql::CompiledPlan::statements,
                    "Compiled SqlQuery statements.")
      .def_readonly("result_columns", &sql::CompiledPlan::result_columns,
                    "Result column names.")
      .def_readonly("required_features", &sql::CompiledPlan::required_features,
                    "Backend features required by this plan.");

  m.def(
      "compile_select",
      [](const PySelectSpec& spec, const sql::BackendCapabilities& caps) {
        return ValueOrThrow(sql::CompileSelect(spec.ToNative(), caps));
      },
      "Compile a portable SelectSpec against BackendCapabilities.",
      py::arg("spec"), py::arg("capabilities"));
  m.def(
      "compile_insert",
      [](const sql::InsertSpec& spec, const sql::BackendCapabilities& caps) {
        return ValueOrThrow(sql::CompileInsert(spec, caps));
      },
      "Compile a portable InsertSpec against BackendCapabilities.",
      py::arg("spec"), py::arg("capabilities"));
  m.def(
      "compile_update",
      [](const PyUpdateSpec& spec, const sql::BackendCapabilities& caps) {
        return ValueOrThrow(sql::CompileUpdate(spec.ToNative(), caps));
      },
      "Compile a portable UpdateSpec against BackendCapabilities.",
      py::arg("spec"), py::arg("capabilities"));
  m.def(
      "compile_delete",
      [](const PyDeleteSpec& spec, const sql::BackendCapabilities& caps) {
        return ValueOrThrow(sql::CompileDelete(spec.ToNative(), caps));
      },
      "Compile a portable DeleteSpec against BackendCapabilities.",
      py::arg("spec"), py::arg("capabilities"));
  m.def(
      "compile_migration",
      [](const sql::MigrationOp& op, const sql::BackendCapabilities& caps) {
        return ValueOrThrow(sql::CompileMigration(op, caps));
      },
      "Compile a portable MigrationOp against BackendCapabilities.",
      py::arg("op"), py::arg("capabilities"));

  // ---- PreparedStatement ----
  py::class_<PyPreparedStatement>(
      m, "SqlPreparedStatement",
      "Reusable prepared SQL statement pinned to a connection or transaction.")
      .def("query", &PyPreparedStatement::Query,
           "Execute the prepared query with bound SqlValue parameters.",
           py::arg("params") = std::vector<sql::SqlValue>{},
           py::arg("options") = py::none())
      .def("_query_fast", &PyPreparedStatement::QueryFast,
           "Internal fast prepared query taking raw Python scalar params.",
           py::arg("params"), py::arg("encode_fn"),
           py::arg("options") = py::none())
      .def("execute", &PyPreparedStatement::Execute,
           "Execute the prepared statement and return affected row count.",
           py::arg("params") = std::vector<sql::SqlValue>{},
           py::arg("options") = py::none())
      .def("_execute_fast", &PyPreparedStatement::ExecuteFast,
           "Internal fast prepared execute taking raw Python scalar params.",
           py::arg("params"), py::arg("encode_fn"),
           py::arg("options") = py::none())
      .def("query_rows", &PyPreparedStatement::QueryRows,
           "Stream rows to `on_row` callback; return False or raise "
           "StopIteration to stop early.",
           py::arg("params"), py::arg("on_row"),
           py::arg("options") = py::none());

#ifdef A11_BUILD_SQLITE
  // ---- SQLite Driver & Extensions ----
  py::class_<sql::SqliteCheckpointResult>(
      m, "SqliteCheckpointResult", "Outcome of a SQLite WAL checkpoint.")
      .def_readonly("log_frames", &sql::SqliteCheckpointResult::log_frames,
                    "Total WAL log frames.")
      .def_readonly("checkpointed_frames",
                    &sql::SqliteCheckpointResult::checkpointed_frames,
                    "WAL frames checkpointed to the database file.");

  py::class_<PySqliteOptions>(m, "SqliteOptions",
                              "Configuration for opening a SqliteConnection.")
      .def(py::init([](std::string path, bool read_only, bool create_if_missing,
                       bool uri, bool wal_mode,
                       sql::SqliteSynchronous synchronous, bool foreign_keys,
                       bool temp_store_memory, bool auto_vacuum_incremental,
                       int64_t page_size, int64_t cache_size,
                       double busy_retry_budget_seconds,
                       size_t statement_cache_capacity, int max_sql_length,
                       int max_blob_length, std::string vfs_name,
                       sql::ExecutionPolicy policy,
                       std::optional<PyApprovedCatalogue> catalogue,
                       bool allow_explicit_raw_sql) {
             return PySqliteOptions{
                 .path = std::move(path),
                 .read_only = read_only,
                 .create_if_missing = create_if_missing,
                 .uri = uri,
                 .wal_mode = wal_mode,
                 .synchronous = synchronous,
                 .foreign_keys = foreign_keys,
                 .temp_store_memory = temp_store_memory,
                 .auto_vacuum_incremental = auto_vacuum_incremental,
                 .page_size = page_size,
                 .cache_size = cache_size,
                 .busy_retry_budget_seconds = busy_retry_budget_seconds,
                 .statement_cache_capacity = statement_cache_capacity,
                 .max_sql_length = max_sql_length,
                 .max_blob_length = max_blob_length,
                 .vfs_name = std::move(vfs_name),
                 .policy = policy,
                 .catalogue = std::move(catalogue),
                 .allow_explicit_raw_sql = allow_explicit_raw_sql,
             };
           }),
           "Create SQLite connection options.", py::arg("path") = ":memory:",
           py::arg("read_only") = false, py::arg("create_if_missing") = true,
           py::arg("uri") = false, py::arg("wal_mode") = true,
           py::arg("synchronous") = sql::SqliteSynchronous::kNormal,
           py::arg("foreign_keys") = true, py::arg("temp_store_memory") = false,
           py::arg("auto_vacuum_incremental") = false, py::arg("page_size") = 0,
           py::arg("cache_size") = 0,
           py::arg("busy_retry_budget_seconds") = 10.0,
           py::arg("statement_cache_capacity") = 128,
           py::arg("max_sql_length") = 1024 * 1024,
           py::arg("max_blob_length") = 64 * 1024 * 1024,
           py::arg("vfs_name") = "",
           py::arg("policy") = sql::ExecutionPolicy::kCompileTimeOnly,
           py::arg("catalogue") = py::none(),
           py::arg("allow_explicit_raw_sql") = false)
      .def_readwrite("path", &PySqliteOptions::path,
                     "Database file path, ':memory:', or URI.")
      .def_readwrite("read_only", &PySqliteOptions::read_only,
                     "Open database read-only.")
      .def_readwrite("create_if_missing", &PySqliteOptions::create_if_missing,
                     "Create database file if missing.")
      .def_readwrite("uri", &PySqliteOptions::uri,
                     "Interpret `path` as a SQLite URI.")
      .def_readwrite("wal_mode", &PySqliteOptions::wal_mode,
                     "Enable WAL journal mode.")
      .def_readwrite("synchronous", &PySqliteOptions::synchronous,
                     "PRAGMA synchronous setting.")
      .def_readwrite("foreign_keys", &PySqliteOptions::foreign_keys,
                     "Enforce foreign key constraints.")
      .def_readwrite("temp_store_memory", &PySqliteOptions::temp_store_memory,
                     "Store temporary tables in memory.")
      .def_readwrite("auto_vacuum_incremental",
                     &PySqliteOptions::auto_vacuum_incremental,
                     "Enable incremental auto_vacuum.")
      .def_readwrite("page_size", &PySqliteOptions::page_size,
                     "Optional SQLite page size.")
      .def_readwrite("cache_size", &PySqliteOptions::cache_size,
                     "Optional SQLite cache size.")
      .def_readwrite("busy_retry_budget_seconds",
                     &PySqliteOptions::busy_retry_budget_seconds,
                     "Busy/locked retry budget in seconds.")
      .def_readwrite("statement_cache_capacity",
                     &PySqliteOptions::statement_cache_capacity,
                     "Prepared statement LRU cache capacity.")
      .def_readwrite("max_sql_length", &PySqliteOptions::max_sql_length,
                     "Maximum SQL statement length.")
      .def_readwrite("max_blob_length", &PySqliteOptions::max_blob_length,
                     "Maximum BLOB size in bytes.")
      .def_readwrite("vfs_name", &PySqliteOptions::vfs_name,
                     "Optional SQLite VFS name.")
      .def_readwrite("policy", &PySqliteOptions::policy,
                     "Query provenance execution policy.")
      .def_readwrite("catalogue", &PySqliteOptions::catalogue,
                     "Optional ApprovedCatalogue for STRICT_CATALOGUE policy.")
      .def_readwrite("allow_explicit_raw_sql",
                     &PySqliteOptions::allow_explicit_raw_sql,
                     "Allow ExplicitRawSql escape hatch on this connection.");

  py::class_<PySqliteBlob>(
      m, "SqliteBlob", "Checked SQLite incremental BLOB I/O handle.")
      .def_property_readonly(
          "is_open", [](const PySqliteBlob& self) { return self.blob.is_open(); },
          "Whether the BLOB handle is open.")
      .def_property_readonly(
          "size", [](const PySqliteBlob& self) { return self.blob.size(); },
          "Total byte length of the BLOB.")
      .def(
          "read_bytes",
          [](PySqliteBlob& self, int64_t offset, size_t length) {
            std::string data = ValueWithoutGil(
                [&] { return self.blob.ReadBytes(offset, length); });
            return py::bytes(data.data(), data.size());
          },
          "Read `length` bytes starting at `offset`.", py::arg("offset"),
          py::arg("length"))
      .def(
          "write_bytes",
          [](PySqliteBlob& self, int64_t offset, const py::bytes& data) {
            const std::string buf = data.cast<std::string>();
            CallWithoutGil([&] { return self.blob.WriteBytes(offset, buf); });
          },
          "Write `data` bytes starting at `offset`.", py::arg("offset"),
          py::arg("data"))
      .def(
          "reopen",
          [](PySqliteBlob& self, int64_t rowid) {
            CallWithoutGil([&] { return self.blob.Reopen(rowid); });
          },
          "Rebind this BLOB handle to another rowid.", py::arg("rowid"))
      .def(
          "close",
          [](PySqliteBlob& self) {
            CallWithoutGil([&] { return self.blob.Close(); });
          },
          "Close the BLOB handle.");

  py::class_<PySqliteExtension>(
      m, "SqliteExtension",
      "Typed SQLite-only extension view over a live SqliteConnection.")
      .def(
          "open_blob",
          [](PySqliteExtension& self, std::string table_name,
             std::string column_name, int64_t rowid, bool read_write,
             std::string db_name) {
            sql::SqliteBlob blob = ValueWithoutGil([&] {
              return self.conn->Extension().OpenBlob(table_name, column_name,
                                                     rowid, read_write,
                                                     db_name);
            });
            return PySqliteBlob{.conn = self.conn, .blob = std::move(blob)};
          },
          "Open an incremental BLOB handle for `table.column` at `rowid`.",
          py::arg("table_name"), py::arg("column_name"), py::arg("rowid"),
          py::arg("read_write") = false, py::arg("db_name") = "main")
      .def(
          "set_user_version",
          [](PySqliteExtension& self, int64_t version) {
            CallWithoutGil(
                [&] { return self.conn->Extension().SetUserVersion(version); });
          },
          "Set PRAGMA user_version.", py::arg("version"))
      .def(
          "query_user_version",
          [](PySqliteExtension& self) {
            return ValueWithoutGil(
                [&] { return self.conn->Extension().QueryUserVersion(); });
          },
          "Read PRAGMA user_version.")
      .def(
          "query_data_version",
          [](PySqliteExtension& self) {
            return ValueWithoutGil(
                [&] { return self.conn->Extension().QueryDataVersion(); });
          },
          "Read PRAGMA data_version.")
      .def(
          "set_cache_size",
          [](PySqliteExtension& self, int64_t cache_size) {
            CallWithoutGil([&] {
              return self.conn->Extension().SetCacheSize(cache_size);
            });
          },
          "Set PRAGMA cache_size.", py::arg("cache_size"))
      .def(
          "set_synchronous",
          [](PySqliteExtension& self, sql::SqliteSynchronous mode) {
            CallWithoutGil(
                [&] { return self.conn->Extension().SetSynchronous(mode); });
          },
          "Set PRAGMA synchronous.", py::arg("mode"))
      .def(
          "query_journal_mode",
          [](PySqliteExtension& self) {
            return ValueWithoutGil(
                [&] { return self.conn->Extension().QueryJournalMode(); });
          },
          "Read PRAGMA journal_mode.")
      .def(
          "wal_checkpoint",
          [](PySqliteExtension& self, sql::SqliteCheckpointMode mode) {
            return ValueWithoutGil(
                [&] { return self.conn->Extension().WalCheckpoint(mode); });
          },
          "Run a SQLite WAL checkpoint.",
          py::arg("mode") = sql::SqliteCheckpointMode::kTruncate)
      .def(
          "incremental_vacuum",
          [](PySqliteExtension& self, int64_t pages) {
            CallWithoutGil([&] {
              return self.conn->Extension().IncrementalVacuum(pages);
            });
          },
          "Run PRAGMA incremental_vacuum(pages).", py::arg("pages") = 64)
      .def(
          "quick_check",
          [](PySqliteExtension& self, int64_t max_errors) {
            return ValueWithoutGil([&] {
              return self.conn->Extension().QuickCheck(max_errors);
            });
          },
          "Run PRAGMA quick_check.", py::arg("max_errors") = 1)
      .def(
          "create_fts5_table",
          [](PySqliteExtension& self, std::string table_name,
             const std::vector<std::string>& columns, bool if_not_exists) {
            std::vector<std::string_view> views;
            views.reserve(columns.size());
            for (const auto& c : columns) {
              views.push_back(c);
            }
            CallWithoutGil([&] {
              return self.conn->Extension().CreateFts5Table(table_name, views,
                                                            if_not_exists);
            });
          },
          "Create an FTS5 virtual table with validated identifiers.",
          py::arg("table_name"), py::arg("columns"),
          py::arg("if_not_exists") = true)
      .def(
          "interrupt",
          [](PySqliteExtension& self) { self.conn->Extension().Interrupt(); },
          "Interrupt any in-flight statement on this connection.")
      .def(
          "reset_all_cached_statements",
          [](PySqliteExtension& self) {
            WithoutGil(
                [&] { self.conn->Extension().ResetAllCachedStatements(); });
          },
          "Reset all cached statements to release WAL read snapshots.")
      .def(
          "last_insert_row_id",
          [](const PySqliteExtension& self) {
            return self.conn->Extension().LastInsertRowId();
          },
          "Return the last inserted rowid on this connection.");

  py::class_<PySqlTransaction>(
      m, "SqlTransaction",
      "Pinned RAII SQL transaction supporting Commit, Rollback, and Savepoints.")
      .def_property_readonly(
          "dialect",
          [](const PySqlTransaction& self) { return self.tx->GetDialect(); },
          "Target SQL dialect.")
      .def_property_readonly(
          "capabilities",
          [](const PySqlTransaction& self) { return self.tx->Capabilities(); },
          "Backend capabilities.")
      .def_property_readonly(
          "policy",
          [](const PySqlTransaction& self) { return self.tx->Policy(); },
          "Execution policy.")
      .def_property_readonly(
          "active",
          [](const PySqlTransaction& self) { return self.tx->active(); },
          "Whether the transaction is still active.")
      .def(
          "query",
          [](PySqlTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil([&] { return self.tx->Query(query, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a structured SqlQuery and materialize its rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "execute",
          [](PySqlTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] { return self.tx->Execute(query, opts); });
          },
          "Execute a structured SqlQuery and return affected rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "query_one",
          [](PySqlTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOneFromExecutor(*self.tx, query, opts);
            });
          },
          "Execute a SqlQuery expecting exactly one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_optional",
          [](PySqlTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOptionalFromExecutor(*self.tx, query, opts);
            });
          },
          "Execute a SqlQuery expecting zero or one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_rows",
          [](PySqlTransaction& self, const sql::Query& query,
             const py::function& on_row,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            absl::Status st = RunPythonRowStream(
                [&](sql::RowCallback cb) {
                  return self.tx->QueryRows(query, std::move(cb), opts);
                },
                on_row, sql::Dialect::kSqlite);
            ThrowIfNotOk(st);
          },
          "Stream rows from a SqlQuery to `on_row`.", py::arg("query"),
          py::arg("on_row"), py::arg("options") = py::none())
      .def(
          "prepare",
          [](PySqlTransaction& self, const sql::Query& template_query) {
            auto stmt = ValueWithoutGil(
                [&] { return self.tx->Prepare(template_query); });
            return PyPreparedStatement{
                .owner = self.tx,
                .stmt = std::shared_ptr<sql::PreparedStatement>(std::move(stmt)),
                .dialect = sql::Dialect::kSqlite,
            };
          },
          "Prepare a reusable statement inside this transaction.",
          py::arg("template_query"))
      .def(
          "select",
          [](PySqlTransaction& self, const PySelectSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::SelectSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Select(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable SelectSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "insert",
          [](PySqlTransaction& self, const sql::InsertSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Insert(spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable InsertSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "update",
          [](PySqlTransaction& self, const PyUpdateSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::UpdateSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Update(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable UpdateSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "delete",
          [](PySqlTransaction& self, const PyDeleteSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::DeleteSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Delete(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable DeleteSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "apply_migration",
          [](PySqlTransaction& self, const sql::MigrationOp& op,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            CallWithoutGil([&] { return self.tx->ApplyMigration(op, opts); });
          },
          "Apply a portable MigrationOp.", py::arg("op"),
          py::arg("options") = py::none())
      .def(
          "query_raw",
          [](PySqlTransaction& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs =
                ValueWithoutGil([&] { return self.tx->QueryRaw(raw, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute an ExplicitRawSql query (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "execute_raw",
          [](PySqlTransaction& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil(
                [&] { return self.tx->ExecuteRaw(raw, opts); });
          },
          "Execute an ExplicitRawSql statement (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "commit",
          [](PySqlTransaction& self) {
            CallWithoutGil([&] { return self.tx->Commit(); });
          },
          "Commit the transaction.")
      .def(
          "rollback",
          [](PySqlTransaction& self) {
            CallWithoutGil([&] { return self.tx->Rollback(); });
          },
          "Roll back the transaction.")
      .def(
          "savepoint",
          [](PySqlTransaction& self, std::string name) {
            CallWithoutGil([&] { return self.tx->Savepoint(name); });
          },
          "Create a named savepoint.", py::arg("name"))
      .def(
          "release_savepoint",
          [](PySqlTransaction& self, std::string name) {
            CallWithoutGil([&] { return self.tx->ReleaseSavepoint(name); });
          },
          "Release a named savepoint.", py::arg("name"))
      .def(
          "rollback_to_savepoint",
          [](PySqlTransaction& self, std::string name) {
            CallWithoutGil([&] { return self.tx->RollbackToSavepoint(name); });
          },
          "Roll back to a named savepoint.", py::arg("name"))
      .def(
          "extension",
          [](const PySqlTransaction& self) {
            return PySqliteExtension{.conn = self.conn};
          },
          "Access SQLite-exclusive extensions on this transaction's connection.");

  py::class_<PySqliteConnection>(
      m, "SqliteConnection",
      "Single-connection SQLite database backed by A11's vendored SQLite.")
      .def_static(
          "open",
          [](const PySqliteOptions& options) {
            sql::SqliteOptions native_opts = options.ToNative();
            auto conn = ValueWithoutGil([&] {
              return sql::SqliteConnection::Factory::CreateShared(
                  std::move(native_opts));
            });
            return PySqliteConnection{.conn = std::move(conn)};
          },
          "Open a SQLite database connection with the given SqliteOptions.",
          py::arg("options") = PySqliteOptions{})
      .def_property_readonly(
          "dialect",
          [](const PySqliteConnection& self) { return self.conn->GetDialect(); },
          "Target SQL dialect (SQLITE).")
      .def_property_readonly(
          "capabilities",
          [](const PySqliteConnection& self) {
            return self.conn->Capabilities();
          },
          "Backend capabilities for this connection.")
      .def_property_readonly(
          "policy",
          [](const PySqliteConnection& self) { return self.conn->Policy(); },
          "Active query provenance ExecutionPolicy.")
      .def_property_readonly(
          "is_open",
          [](const PySqliteConnection& self) { return self.conn->is_open(); },
          "Whether the SQLite connection is open.")
      .def_property_readonly(
          "in_transaction",
          [](const PySqliteConnection& self) {
            return self.conn->in_transaction();
          },
          "Whether a transaction is currently active on this connection.")
      .def(
          "query",
          [](PySqliteConnection& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs =
                ValueWithoutGil([&] { return self.conn->Query(query, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a structured SqlQuery and materialize its rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "execute",
          [](PySqliteConnection& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil(
                [&] { return self.conn->Execute(query, opts); });
          },
          "Execute a structured SqlQuery and return affected rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "query_one",
          [](PySqliteConnection& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOneFromExecutor(*self.conn, query, opts);
            });
          },
          "Execute a SqlQuery expecting exactly one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_optional",
          [](PySqliteConnection& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOptionalFromExecutor(*self.conn, query, opts);
            });
          },
          "Execute a SqlQuery expecting zero or one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_rows",
          [](PySqliteConnection& self, const sql::Query& query,
             const py::function& on_row,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            absl::Status st = RunPythonRowStream(
                [&](sql::RowCallback cb) {
                  return self.conn->QueryRows(query, std::move(cb), opts);
                },
                on_row, sql::Dialect::kSqlite);
            ThrowIfNotOk(st);
          },
          "Stream rows from a SqlQuery to `on_row`.", py::arg("query"),
          py::arg("on_row"), py::arg("options") = py::none())
      .def(
          "prepare",
          [](PySqliteConnection& self, const sql::Query& template_query) {
            auto stmt = ValueWithoutGil(
                [&] { return self.conn->Prepare(template_query); });
            return PyPreparedStatement{
                .owner = self.conn,
                .stmt = std::shared_ptr<sql::PreparedStatement>(std::move(stmt)),
                .dialect = sql::Dialect::kSqlite,
            };
          },
          "Prepare a reusable statement pinned to this connection.",
          py::arg("template_query"))
      .def(
          "select",
          [](PySqliteConnection& self, const PySelectSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::SelectSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.conn->Select(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable SelectSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "insert",
          [](PySqliteConnection& self, const sql::InsertSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.conn->Insert(spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable InsertSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "update",
          [](PySqliteConnection& self, const PyUpdateSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::UpdateSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.conn->Update(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable UpdateSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "delete",
          [](PySqliteConnection& self, const PyDeleteSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::DeleteSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.conn->Delete(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable DeleteSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "apply_migration",
          [](PySqliteConnection& self, const sql::MigrationOp& op,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            CallWithoutGil([&] { return self.conn->ApplyMigration(op, opts); });
          },
          "Apply a portable MigrationOp.", py::arg("op"),
          py::arg("options") = py::none())
      .def(
          "query_raw",
          [](PySqliteConnection& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs =
                ValueWithoutGil([&] { return self.conn->QueryRaw(raw, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute an ExplicitRawSql query (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "execute_raw",
          [](PySqliteConnection& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil(
                [&] { return self.conn->ExecuteRaw(raw, opts); });
          },
          "Execute an ExplicitRawSql statement (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "begin",
          [](PySqliteConnection& self, const sql::TxOptions& options) {
            auto tx = ValueWithoutGil(
                [&] { return self.conn->BeginSqlite(options); });
            return PySqlTransaction{
                .conn = self.conn,
                .tx = std::shared_ptr<sql::SqliteTransaction>(std::move(tx)),
            };
          },
          "Begin a pinned SQLite transaction.",
          py::arg("options") = sql::TxOptions{})
      .def(
          "ping",
          [](PySqliteConnection& self) {
            CallWithoutGil([&] { return self.conn->Ping(); });
          },
          "Verify the connection is alive.")
      .def(
          "close",
          [](PySqliteConnection& self) {
            WithoutGil([&] { self.conn->Close(); });
          },
          "Close the SQLite connection.")
      .def(
          "extension",
          [](const PySqliteConnection& self) {
            return PySqliteExtension{.conn = self.conn};
          },
          "Access SQLite-exclusive typed extensions on this connection.");
#endif

#ifdef A11_BUILD_POSTGRES_SQL
  // ---- PostgreSQL Driver, Array Codec & Extensions ----
  py::class_<sql::PgTextArray> pg_text_array_cls(
      m, "PgTextArray",
      "PostgreSQL text[] array carrier using C++ BackendEncoder<PostgresTag, "
      "PgTextArray> and Reader<PgTextArray>.");
  pg_text_array_cls
      .def(py::init<>(), "Construct an empty PostgreSQL text[] value.")
      .def(py::init<std::vector<std::string>>(),
           "Construct a PostgreSQL text[] value from a list of strings.",
           py::arg("elements"))
      .def_readwrite("elements", &sql::PgTextArray::elements,
                     "String elements of the PostgreSQL text[] array.")
      .def(
          "__len__",
          [](const sql::PgTextArray& self) { return self.elements.size(); },
          "Number of elements in the array.")
      .def(
          "__eq__",
          [](const sql::PgTextArray& a, const sql::PgTextArray& b) {
            return a == b;
          },
          "Compare two PgTextArray instances for equality.", py::arg("other"),
          py::is_operator())
      .def(
          "__repr__",
          [](const sql::PgTextArray& self) {
            py::list elems = py::cast(self.elements);
            return "PgTextArray(" + py::repr(elems).cast<std::string>() + ")";
          },
          "Return a debug representation.")
      .def(
          "to_sql_value",
          [](const sql::PgTextArray& self) {
            return ValueOrThrow(
                sql::BindToValue(sql::EncodeFor<sql::PostgresTag>(self)));
          },
          "Encode this text[] value as a PostgreSQL backend-encoded SqlValue.")
      .def(
          "a11_sql_bind",
          [](const sql::PgTextArray& self, const py::object& ctx) {
            sql::SqlValue value = ValueOrThrow(
                sql::BindToValue(sql::EncodeFor<sql::PostgresTag>(self)));
            ctx.attr("_bind_native")(std::move(value));
          },
          "Bind this PgTextArray using C++ BackendEncoder<PostgresTag, "
          "PgTextArray>.",
          py::arg("ctx"));
  sql::python::ExposeNativeSqlType<sql::PgTextArray>(pg_text_array_cls);

  py::class_<PyPostgresOptions>(
      m, "PostgresOptions",
      "Configuration for opening a fiber-safe native PostgresPool.")
      .def(py::init([](std::string host, uint16_t port, std::string user,
                       std::string password, std::string database,
                       std::string schema, std::string application_name,
                       std::string ssl_mode, int connect_timeout_ms,
                       int io_timeout_ms, size_t pool_size,
                       size_t max_pipeline_depth, size_t io_loops,
                       bool use_shared_uv_loop, size_t statement_cache_capacity,
                       sql::ExecutionPolicy policy,
                       std::optional<PyApprovedCatalogue> catalogue,
                       bool allow_explicit_raw_sql) {
             return PyPostgresOptions{
                 .host = std::move(host),
                 .port = port,
                 .user = std::move(user),
                 .password = std::move(password),
                 .database = std::move(database),
                 .schema = std::move(schema),
                 .application_name = std::move(application_name),
                 .ssl_mode = std::move(ssl_mode),
                 .connect_timeout_ms = connect_timeout_ms,
                 .io_timeout_ms = io_timeout_ms,
                 .pool_size = pool_size,
                 .max_pipeline_depth = max_pipeline_depth,
                 .io_loops = io_loops,
                 .use_shared_uv_loop = use_shared_uv_loop,
                 .statement_cache_capacity = statement_cache_capacity,
                 .policy = policy,
                 .catalogue = std::move(catalogue),
                 .allow_explicit_raw_sql = allow_explicit_raw_sql,
             };
           }),
           "Create PostgreSQL pool options.", py::arg("host") = "127.0.0.1",
           py::arg("port") = static_cast<uint16_t>(5432),
           py::arg("user") = "postgres", py::arg("password") = "",
           py::arg("database") = "postgres", py::arg("schema") = "",
           py::arg("application_name") = "a11-sql", py::arg("ssl_mode") = "",
           py::arg("connect_timeout_ms") = 10000,
           py::arg("io_timeout_ms") = 10000,
           py::arg("pool_size") = static_cast<size_t>(6),
           py::arg("max_pipeline_depth") = static_cast<size_t>(16),
           py::arg("io_loops") = static_cast<size_t>(1),
           py::arg("use_shared_uv_loop") = true,
           py::arg("statement_cache_capacity") = static_cast<size_t>(256),
           py::arg("policy") = sql::ExecutionPolicy::kCompileTimeOnly,
           py::arg("catalogue") = py::none(),
           py::arg("allow_explicit_raw_sql") = false)
      .def_readwrite("host", &PyPostgresOptions::host,
                     "PostgreSQL server hostname or IP address.")
      .def_readwrite("port", &PyPostgresOptions::port,
                     "PostgreSQL server TCP port.")
      .def_readwrite("user", &PyPostgresOptions::user,
                     "PostgreSQL authentication username.")
      .def_readwrite("password", &PyPostgresOptions::password,
                     "PostgreSQL authentication password.")
      .def_readwrite("database", &PyPostgresOptions::database,
                     "Target PostgreSQL database name.")
      .def_readwrite("schema", &PyPostgresOptions::schema,
                     "Optional initial search_path schema.")
      .def_readwrite("application_name", &PyPostgresOptions::application_name,
                     "Client application_name startup parameter.")
      .def_readwrite("ssl_mode", &PyPostgresOptions::ssl_mode,
                     "TLS mode ('', 'disable', 'prefer', 'require', "
                     "'verify-ca', 'verify-full').")
      .def_readwrite("connect_timeout_ms",
                     &PyPostgresOptions::connect_timeout_ms,
                     "TCP/TLS/auth connect timeout in milliseconds.")
      .def_readwrite("io_timeout_ms", &PyPostgresOptions::io_timeout_ms,
                     "Default I/O timeout in milliseconds.")
      .def_readwrite("pool_size", &PyPostgresOptions::pool_size,
                     "Maximum pooled PostgreSQL connections.")
      .def_readwrite("max_pipeline_depth",
                     &PyPostgresOptions::max_pipeline_depth,
                     "Maximum pipelined Extended Query requests per socket.")
      .def_readwrite("io_loops", &PyPostgresOptions::io_loops,
                     "Number of dedicated libuv I/O shards when not using the "
                     "shared loop.")
      .def_readwrite("use_shared_uv_loop",
                     &PyPostgresOptions::use_shared_uv_loop,
                     "Whether to share A11's global libuv executor loop.")
      .def_readwrite("statement_cache_capacity",
                     &PyPostgresOptions::statement_cache_capacity,
                     "Per-connection prepared statement LRU cache capacity.")
      .def_readwrite("policy", &PyPostgresOptions::policy,
                     "Query provenance execution policy.")
      .def_readwrite("catalogue", &PyPostgresOptions::catalogue,
                     "Optional ApprovedCatalogue for STRICT_CATALOGUE policy.")
      .def_readwrite("allow_explicit_raw_sql",
                     &PyPostgresOptions::allow_explicit_raw_sql,
                     "Allow ExplicitRawSql escape hatch on this pool.");

  py::class_<PyPostgresExtension>(
      m, "PostgresExtension",
      "Typed PostgreSQL-only extension view over a PostgresPool or active "
      "PostgresTransaction.")
      .def(
          "advisory_lock",
          [](PyPostgresExtension& self, int64_t key,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            CallWithoutGil([&] {
              return self.tx != nullptr
                         ? self.tx->Extension().AdvisoryLock(key, opts)
                         : self.pool->Extension().AdvisoryLock(key, opts);
            });
          },
          "Acquire a session-level PostgreSQL advisory lock.", py::arg("key"),
          py::arg("options") = py::none())
      .def(
          "try_advisory_lock",
          [](PyPostgresExtension& self, int64_t key,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return self.tx != nullptr
                         ? self.tx->Extension().TryAdvisoryLock(key, opts)
                         : self.pool->Extension().TryAdvisoryLock(key, opts);
            });
          },
          "Try to acquire a session-level PostgreSQL advisory lock without "
          "blocking.",
          py::arg("key"), py::arg("options") = py::none())
      .def(
          "advisory_unlock",
          [](PyPostgresExtension& self, int64_t key,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return self.tx != nullptr
                         ? self.tx->Extension().AdvisoryUnlock(key, opts)
                         : self.pool->Extension().AdvisoryUnlock(key, opts);
            });
          },
          "Release a session-level PostgreSQL advisory lock.", py::arg("key"),
          py::arg("options") = py::none())
      .def(
          "advisory_xact_lock",
          [](PyPostgresExtension& self, int64_t key,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            CallWithoutGil([&] {
              return self.tx != nullptr
                         ? self.tx->Extension().AdvisoryXactLock(key, opts)
                         : self.pool->Extension().AdvisoryXactLock(key, opts);
            });
          },
          "Acquire a transaction-scoped PostgreSQL advisory lock.",
          py::arg("key"), py::arg("options") = py::none())
      .def(
          "try_advisory_xact_lock",
          [](PyPostgresExtension& self, int64_t key,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return self.tx != nullptr
                         ? self.tx->Extension().TryAdvisoryXactLock(key, opts)
                         : self.pool->Extension().TryAdvisoryXactLock(key,
                                                                      opts);
            });
          },
          "Try to acquire a transaction-scoped PostgreSQL advisory lock "
          "without blocking.",
          py::arg("key"), py::arg("options") = py::none())
      .def(
          "copy_from_stdin",
          [](PyPostgresExtension& self, std::string table_name,
             const std::vector<std::string>& columns, std::string payload,
             sql::PgCopyFormat format,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            std::vector<std::string_view> col_views;
            col_views.reserve(columns.size());
            for (const auto& c : columns) {
              col_views.push_back(c);
            }
            return ValueWithoutGil([&] {
              return self.tx != nullptr
                         ? self.tx->Extension().CopyFromStdin(
                               table_name, col_views, payload, format, opts)
                         : self.pool->Extension().CopyFromStdin(
                               table_name, col_views, payload, format, opts);
            });
          },
          "Bulk-load rows via PGWire v3 COPY FROM STDIN.",
          py::arg("table_name"), py::arg("columns"), py::arg("payload"),
          py::arg("format") = sql::PgCopyFormat::kAuto,
          py::arg("options") = py::none());

  py::class_<PyPostgresTransaction>(
      m, "PostgresTransaction",
      "Pinned RAII PostgreSQL transaction supporting Commit, Rollback, "
      "Savepoints, and PostgreSQL extensions.")
      .def_property_readonly(
          "dialect",
          [](const PyPostgresTransaction& self) {
            return self.tx->GetDialect();
          },
          "Target SQL dialect (POSTGRES).")
      .def_property_readonly(
          "capabilities",
          [](const PyPostgresTransaction& self) {
            return self.tx->Capabilities();
          },
          "Backend capabilities.")
      .def_property_readonly(
          "policy",
          [](const PyPostgresTransaction& self) { return self.tx->Policy(); },
          "Execution policy.")
      .def_property_readonly(
          "active",
          [](const PyPostgresTransaction& self) { return self.tx->active(); },
          "Whether the transaction is still active.")
      .def(
          "query",
          [](PyPostgresTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs =
                ValueWithoutGil([&] { return self.tx->Query(query, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a structured SqlQuery and materialize its rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "execute",
          [](PyPostgresTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil(
                [&] { return self.tx->Execute(query, opts); });
          },
          "Execute a structured SqlQuery and return affected rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "query_one",
          [](PyPostgresTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOneFromExecutor(*self.tx, query, opts);
            });
          },
          "Execute a SqlQuery expecting exactly one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_optional",
          [](PyPostgresTransaction& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOptionalFromExecutor(*self.tx, query, opts);
            });
          },
          "Execute a SqlQuery expecting zero or one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_rows",
          [](PyPostgresTransaction& self, const sql::Query& query,
             const py::function& on_row,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            absl::Status st = RunPythonRowStream(
                [&](sql::RowCallback cb) {
                  return self.tx->QueryRows(query, std::move(cb), opts);
                },
                on_row, sql::Dialect::kPostgres);
            ThrowIfNotOk(st);
          },
          "Stream rows from a SqlQuery to `on_row`.", py::arg("query"),
          py::arg("on_row"), py::arg("options") = py::none())
      .def(
          "prepare",
          [](PyPostgresTransaction& self, const sql::Query& template_query) {
            auto stmt = ValueWithoutGil(
                [&] { return self.tx->Prepare(template_query); });
            return PyPreparedStatement{
                .owner = self.tx,
                .stmt = std::shared_ptr<sql::PreparedStatement>(std::move(stmt)),
                .dialect = sql::Dialect::kPostgres,
            };
          },
          "Prepare a reusable statement inside this transaction.",
          py::arg("template_query"))
      .def(
          "select",
          [](PyPostgresTransaction& self, const PySelectSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::SelectSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Select(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable SelectSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "insert",
          [](PyPostgresTransaction& self, const sql::InsertSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Insert(spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable InsertSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "update",
          [](PyPostgresTransaction& self, const PyUpdateSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::UpdateSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Update(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable UpdateSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "delete",
          [](PyPostgresTransaction& self, const PyDeleteSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::DeleteSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.tx->Delete(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable DeleteSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "apply_migration",
          [](PyPostgresTransaction& self, const sql::MigrationOp& op,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            CallWithoutGil([&] { return self.tx->ApplyMigration(op, opts); });
          },
          "Apply a portable MigrationOp.", py::arg("op"),
          py::arg("options") = py::none())
      .def(
          "query_raw",
          [](PyPostgresTransaction& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs =
                ValueWithoutGil([&] { return self.tx->QueryRaw(raw, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute an ExplicitRawSql query (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "execute_raw",
          [](PyPostgresTransaction& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil(
                [&] { return self.tx->ExecuteRaw(raw, opts); });
          },
          "Execute an ExplicitRawSql statement (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "commit",
          [](PyPostgresTransaction& self) {
            CallWithoutGil([&] { return self.tx->Commit(); });
          },
          "Commit the transaction.")
      .def(
          "rollback",
          [](PyPostgresTransaction& self) {
            CallWithoutGil([&] { return self.tx->Rollback(); });
          },
          "Roll back the transaction.")
      .def(
          "savepoint",
          [](PyPostgresTransaction& self, std::string name) {
            CallWithoutGil([&] { return self.tx->Savepoint(name); });
          },
          "Create a named savepoint.", py::arg("name"))
      .def(
          "release_savepoint",
          [](PyPostgresTransaction& self, std::string name) {
            CallWithoutGil([&] { return self.tx->ReleaseSavepoint(name); });
          },
          "Release a named savepoint.", py::arg("name"))
      .def(
          "rollback_to_savepoint",
          [](PyPostgresTransaction& self, std::string name) {
            CallWithoutGil([&] { return self.tx->RollbackToSavepoint(name); });
          },
          "Roll back to a named savepoint.", py::arg("name"))
      .def(
          "extension",
          [](const PyPostgresTransaction& self) {
            return PyPostgresExtension{.pool = self.pool, .tx = self.tx};
          },
          "Access PostgreSQL-exclusive extensions pinned to this transaction.");

  py::class_<PyPostgresPool>(
      m, "PostgresPool",
      "Fiber-safe, event-driven, pipelined native PostgreSQL connection pool.")
      .def_static(
          "open",
          [](const PyPostgresOptions& options) {
            sql::PostgresOptions native_opts = options.ToNative();
            auto pool = WithoutGil([&] {
              return std::make_shared<sql::PostgresPool>(
                  std::move(native_opts));
            });
            return PyPostgresPool{.pool = std::move(pool)};
          },
          "Create a PostgreSQL connection pool with the given PostgresOptions.",
          py::arg("options") = PyPostgresOptions{})
      .def_property_readonly(
          "dialect",
          [](const PyPostgresPool& self) { return self.pool->GetDialect(); },
          "Target SQL dialect (POSTGRES).")
      .def_property_readonly(
          "capabilities",
          [](const PyPostgresPool& self) { return self.pool->Capabilities(); },
          "Backend capabilities for this pool.")
      .def_property_readonly(
          "policy",
          [](const PyPostgresPool& self) { return self.pool->Policy(); },
          "Active query provenance ExecutionPolicy.")
      .def(
          "query",
          [](PyPostgresPool& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs =
                ValueWithoutGil([&] { return self.pool->Query(query, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a structured SqlQuery and materialize its rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "execute",
          [](PyPostgresPool& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil(
                [&] { return self.pool->Execute(query, opts); });
          },
          "Execute a structured SqlQuery and return affected rows.",
          py::arg("query"), py::arg("options") = py::none())
      .def(
          "query_one",
          [](PyPostgresPool& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOneFromExecutor(*self.pool, query, opts);
            });
          },
          "Execute a SqlQuery expecting exactly one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_optional",
          [](PyPostgresPool& self, const sql::Query& query,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil([&] {
              return QueryOptionalFromExecutor(*self.pool, query, opts);
            });
          },
          "Execute a SqlQuery expecting zero or one row.", py::arg("query"),
          py::arg("options") = py::none())
      .def(
          "query_rows",
          [](PyPostgresPool& self, const sql::Query& query,
             const py::function& on_row,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            absl::Status st = RunPythonRowStream(
                [&](sql::RowCallback cb) {
                  return self.pool->QueryRows(query, std::move(cb), opts);
                },
                on_row, sql::Dialect::kPostgres);
            ThrowIfNotOk(st);
          },
          "Stream rows from a SqlQuery to `on_row`.", py::arg("query"),
          py::arg("on_row"), py::arg("options") = py::none())
      .def(
          "prepare",
          [](PyPostgresPool& self, const sql::Query& template_query) {
            auto stmt = ValueWithoutGil(
                [&] { return self.pool->Prepare(template_query); });
            return PyPreparedStatement{
                .owner = self.pool,
                .stmt = std::shared_ptr<sql::PreparedStatement>(std::move(stmt)),
                .dialect = sql::Dialect::kPostgres,
            };
          },
          "Prepare a reusable statement bound to this pool.",
          py::arg("template_query"))
      .def(
          "select",
          [](PyPostgresPool& self, const PySelectSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::SelectSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.pool->Select(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable SelectSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "insert",
          [](PyPostgresPool& self, const sql::InsertSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.pool->Insert(spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable InsertSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "update",
          [](PyPostgresPool& self, const PyUpdateSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::UpdateSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.pool->Update(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable UpdateSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "delete",
          [](PyPostgresPool& self, const PyDeleteSpec& spec,
             const std::optional<PyQueryOptions>& options) {
            const sql::DeleteSpec native_spec = spec.ToNative();
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.pool->Delete(native_spec, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute a portable DeleteSpec.", py::arg("spec"),
          py::arg("options") = py::none())
      .def(
          "apply_migration",
          [](PyPostgresPool& self, const sql::MigrationOp& op,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            CallWithoutGil(
                [&] { return self.pool->ApplyMigration(op, opts); });
          },
          "Apply a portable MigrationOp.", py::arg("op"),
          py::arg("options") = py::none())
      .def(
          "query_raw",
          [](PyPostgresPool& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            auto rs = ValueWithoutGil(
                [&] { return self.pool->QueryRaw(raw, opts); });
            return PySqlResultSet::FromNative(std::move(rs));
          },
          "Execute an ExplicitRawSql query (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "execute_raw",
          [](PyPostgresPool& self, const sql::ExplicitRawSql& raw,
             const std::optional<PyQueryOptions>& options) {
            const sql::QueryOptions opts = ExtractQueryOptions(options);
            return ValueWithoutGil(
                [&] { return self.pool->ExecuteRaw(raw, opts); });
          },
          "Execute an ExplicitRawSql statement (only when explicitly enabled).",
          py::arg("raw"), py::arg("options") = py::none())
      .def(
          "begin",
          [](PyPostgresPool& self, const sql::TxOptions& options) {
            auto tx = ValueWithoutGil(
                [&] { return self.pool->BeginPostgres(options); });
            return PyPostgresTransaction{
                .pool = self.pool,
                .tx = std::shared_ptr<sql::PostgresTransaction>(std::move(tx)),
            };
          },
          "Begin a pinned PostgreSQL transaction.",
          py::arg("options") = sql::TxOptions{})
      .def(
          "ping",
          [](PyPostgresPool& self) {
            CallWithoutGil([&] { return self.pool->Ping(); });
          },
          "Verify connectivity to PostgreSQL.")
      .def(
          "close",
          [](PyPostgresPool& self) {
            WithoutGil([&] { self.pool->Close(); });
          },
          "Close all pooled PostgreSQL connections.")
      .def(
          "prewarm",
          [](PyPostgresPool& self, size_t count) {
            WithoutGil([&] { self.pool->Prewarm(count); });
          },
          "Asynchronously pre-warm up to `count` pooled connections.",
          py::arg("count") = static_cast<size_t>(4))
      .def(
          "extension",
          [](const PyPostgresPool& self) {
            return PyPostgresExtension{.pool = self.pool, .tx = nullptr};
          },
          "Access PostgreSQL-exclusive typed extensions on this pool.");
#endif
}

}  // namespace a11::python
