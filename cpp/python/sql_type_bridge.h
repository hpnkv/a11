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

#ifndef A11_PYTHON_SQL_TYPE_BRIDGE_H_
#define A11_PYTHON_SQL_TYPE_BRIDGE_H_

#include <cstddef>
#include <string>
#include <utility>

#include <pybind11/pybind11.h>

#include "a11/sql/bind.h"
#include "a11/sql/database.h"
#include "a11/sql/read.h"
#include "python/interop.h"

namespace a11::sql::python {

// Owned column cell metadata passed across the Python ReadContext boundary so
// native C++ Reader<T> / A11SqlRead hooks decode directly from the exact
// native cell representation without duplicating decoding logic in Python.
struct NativeSqlCell {
  size_t column_index = 0;
  std::string column_name{};
  a11::sql::OwnedCell cell{};
};

// Exposes an existing C++ a11::sql::Bindable<T> and/or a11::sql::Readable<T>
// type's native C++ binder and reader directly onto its pybind11 class
// (works with both py::class_<T> and py::classh<T>) without reimplementing the
// codec in Python.
//
// Bound hooks:
//   - a11_sql_bind(self, ctx): encodes via a11::sql::BindToValue<T>(self) and
//     writes the resulting SqlValue through Python BindContext._bind_native.
//   - a11_sql_read(ctx): fetches the NativeSqlCell via Python
//     ReadContext._read_native_cell() (enforcing context lifetime) and decodes
//     via a11::sql::ReadContext::Read<T>().
template <typename T, typename ClassT>
ClassT& ExposeNativeSqlType(ClassT& cls) {
  if constexpr (a11::sql::Bindable<T>) {
    cls.def(
        "a11_sql_bind",
        [](const T& self, const pybind11::object& ctx) {
          a11::sql::SqlValue value =
              a11::python::ValueOrThrow(a11::sql::BindToValue(self));
          ctx.attr("_bind_native")(std::move(value));
        },
        "Bind this native C++ value using its C++ a11::sql Binder/ADL hook.",
        pybind11::arg("ctx"));
  }
  if constexpr (a11::sql::Readable<T>) {
    cls.def_static(
        "a11_sql_read",
        [](const pybind11::object& ctx) -> T {
          const auto cell =
              ctx.attr("_read_native_cell")().template cast<NativeSqlCell>();
          a11::sql::ReadContext read_ctx(cell.column_index, cell.column_name,
                                         cell.cell.AsCell());
          return a11::python::ValueOrThrow(read_ctx.Read<T>());
        },
        "Decode this native C++ type using its C++ a11::sql Reader/ADL hook.",
        pybind11::arg("ctx"));
  }
  return cls;
}

template <typename T, typename ClassT>
ClassT& BindNativeSqlCodec(ClassT& cls) {
  return ExposeNativeSqlType<T>(cls);
}

}  // namespace a11::sql::python

#endif  // A11_PYTHON_SQL_TYPE_BRIDGE_H_
