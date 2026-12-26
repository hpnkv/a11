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

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>
#include <cmath>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/typing.h>

#include "a11/data/json.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "python/bindings.h"
#include "python/interop.h"
#include "python/local_chunk_object.h"
#include "python/native_types.h"

namespace pybind11::detail {
template <typename T>
struct type_caster<a11::data::BoxedOptional<T>>
    : public optional_caster<a11::data::BoxedOptional<T>> {};
}  // namespace pybind11::detail

namespace a11::python {
namespace {

class ByteMapView {
 public:
  ByteMapView(data::ByteMap* values, py::object owner)
      : values_(values), owner_(std::move(owner)) {}

  [[nodiscard]] data::ByteMap& values() const { return *values_; }

 private:
  data::ByteMap* values_;
  py::object owner_;
};

template <typename T>
class VectorView {
 public:
  VectorView(std::vector<T>* values, py::object owner,
             std::function<void()> validate)
      : values_(values),
        owner_(std::move(owner)),
        validate_(std::move(validate)) {}

  [[nodiscard]] std::vector<T>& values() const { return *values_; }

  template <typename F>
  void Mutate(F&& mutation) {
    std::vector<T> previous = *values_;
    try {
      std::forward<F>(mutation)();
      validate_();
    } catch (...) {
      *values_ = std::move(previous);
      throw;
    }
  }

 private:
  std::vector<T>* values_;
  py::object owner_;
  std::function<void()> validate_;
};

size_t VectorIndex(py::ssize_t index, size_t size, bool allow_end = false) {
  const auto signed_size = static_cast<py::ssize_t>(size);
  if (index < 0) {
    index += signed_size;
  }
  const py::ssize_t maximum = allow_end ? signed_size : signed_size - 1;
  if (index < 0 || index > maximum) {
    throw py::index_error("vector index out of range");
  }
  return static_cast<size_t>(index);
}

struct SliceIndices {
  py::ssize_t start = 0;
  py::ssize_t stop = 0;
  py::ssize_t step = 1;
  py::ssize_t length = 0;
};

SliceIndices ComputeSlice(const py::slice& slice, size_t size) {
  SliceIndices result;
  if (PySlice_GetIndicesEx(slice.ptr(), static_cast<Py_ssize_t>(size),
                           &result.start, &result.stop, &result.step,
                           &result.length) < 0) {
    throw py::error_already_set();
  }
  return result;
}

std::string BytesFromPython(const py::handle& value, std::string_view field) {
  try {
    if (py::isinstance<py::bytes>(value)) {
      return value.cast<std::string>();
    }
    if (py::isinstance<py::bytearray>(value) ||
        py::isinstance<py::memoryview>(value)) {
      static PyObject* builtins_bytes = nullptr;
      return CachedImportAttr(&builtins_bytes, "builtins", "bytes")(value)
          .cast<std::string>();
    }
  } catch (py::error_already_set& error) {
    ThrowStatus(StatusFromPythonException(error));
  } catch (const std::exception& error) {
    ThrowStatus(absl::InvalidArgumentError(error.what()));
  }
  ThrowStatus(
      absl::InvalidArgumentError(std::string(field) + " must be bytes-like"));
}

std::string ChunkDataFromPython(const py::handle& value,
                                std::string_view mimetype) {
  if (py::isinstance<py::str>(value)) {
    if (!mimetype.empty() && !mimetype.starts_with("text/")) {
      ThrowStatus(absl::InvalidArgumentError(
          "data must be bytes when the MIME type is not text"));
    }
    return value.cast<std::string>();
  }
  return BytesFromPython(value, "data");
}

std::string BufferBytes(const py::handle& value) {
  return BytesFromPython(value, "serialized data");
}

data::ByteMap ByteMapValue(const py::handle& value) {
  if (py::isinstance<ByteMapView>(value)) {
    return value.cast<const ByteMapView&>().values();
  }
  return ValueOrThrow(ByteMapFromPython(value));
}

template <typename T>
std::vector<T> VectorFromPython(const py::handle& value,
                                std::string_view field) {
  if (py::isinstance<py::str>(value) || py::isinstance<py::bytes>(value) ||
      !py::isinstance<py::iterable>(value)) {
    ThrowStatus(absl::InvalidArgumentError(std::string(field) +
                                           " must be an iterable"));
  }
  try {
    std::vector<T> result;
    for (const py::handle item : py::reinterpret_borrow<py::iterable>(value)) {
      result.push_back(py::cast<T>(item));
    }
    return result;
  } catch (py::error_already_set& error) {
    ThrowStatus(StatusFromPythonException(error));
  } catch (const py::cast_error& error) {
    ThrowStatus(absl::InvalidArgumentError(error.what()));
  } catch (const std::exception& error) {
    ThrowStatus(absl::InvalidArgumentError(error.what()));
  }
}

template <typename T>
py::list VectorToPython(std::vector<T>& values, const py::handle& parent) {
  py::list result;
  for (T& value : values) {
    result.append(
        py::cast(&value, py::return_value_policy::reference_internal, parent));
  }
  return result;
}

std::uint64_t UnsignedValue(const py::handle& value, std::uint64_t maximum,
                            std::string_view field) {
  try {
    if (!py::isinstance<py::int_>(value)) {
      ThrowStatus(absl::InvalidArgumentError(std::string(field) +
                                             " must be an integer"));
    }
    const auto integer = py::reinterpret_borrow<py::int_>(value);
    if (py::cast<bool>(integer.attr("__lt__")(0))) {
      ThrowStatus(
          absl::OutOfRangeError(std::string(field) + " must not be negative"));
    }
    const auto result = integer.cast<std::uint64_t>();
    if (result > maximum) {
      ThrowStatus(absl::OutOfRangeError(std::string(field) +
                                        " exceeds its supported range"));
    }
    return result;
  } catch (py::error_already_set& error) {
    ThrowStatus(StatusFromPythonException(error));
  } catch (const std::exception& error) {
    ThrowStatus(absl::OutOfRangeError(error.what()));
  }
}

std::optional<std::uint32_t> OptionalUint32(const py::handle& value,
                                            std::string_view field) {
  if (value.is_none()) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(
      UnsignedValue(value, std::numeric_limits<std::uint32_t>::max(), field));
}

std::optional<std::uint64_t> OptionalLength(const py::handle& value) {
  if (value.is_none()) {
    return std::nullopt;
  }
  constexpr std::uint64_t kMaximum =
      static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1;
  return UnsignedValue(value, kMaximum, "length");
}

std::optional<absl::Time> TimestampFromPython(const py::handle& value) {
  if (value.is_none()) {
    return std::nullopt;
  }
  if (py::isinstance<NativeTime>(value)) {
    return value.cast<const NativeTime&>().value();
  }
  try {
    static PyObject* datetime_cls = nullptr;
    py::object datetime =
        CachedImportAttr(&datetime_cls, "datetime", "datetime");
    if (!py::isinstance(value, datetime)) {
      ThrowStatus(absl::InvalidArgumentError(
          "timestamp must be a datetime, timing.Time, or None"));
    }
    const auto seconds = value.attr("timestamp")().cast<double>();
    if (!std::isfinite(seconds)) {
      ThrowStatus(absl::OutOfRangeError("timestamp must be finite"));
    }
    const double micros = seconds * 1e6;
    if (micros > static_cast<double>(INT64_MAX) ||
        micros < static_cast<double>(INT64_MIN)) {
      ThrowStatus(absl::OutOfRangeError("timestamp is outside int64 range"));
    }
    return absl::FromUnixMicros(static_cast<std::int64_t>(micros));
  } catch (py::error_already_set& error) {
    ThrowStatus(StatusFromPythonException(error));
  } catch (const std::exception& error) {
    ThrowStatus(absl::InvalidArgumentError(error.what()));
  }
}

py::object TimestampToPython(const std::optional<absl::Time>& value) {
  if (!value.has_value()) {
    return py::none();
  }
  static PyObject* utc_epoch = nullptr;
  static PyObject* timedelta_cls = nullptr;
  py::object epoch;
  if (!InterpreterIsGoingAway() && utc_epoch != nullptr) {
    epoch = py::reinterpret_borrow<py::object>(utc_epoch);
  } else {
    static PyObject* datetime_mod = nullptr;
    py::object datetime = CachedImportModule(&datetime_mod, "datetime");
    epoch = datetime.attr("datetime")(
        1970, 1, 1, 0, 0, 0,
        py::arg("tzinfo") = datetime.attr("timezone").attr("utc"));
    if (!InterpreterIsGoingAway() && utc_epoch == nullptr) {
      utc_epoch = epoch.inc_ref().ptr();
      RegisterAtexitCacheSlot(&utc_epoch);
    }
  }
  py::object timedelta =
      CachedImportAttr(&timedelta_cls, "datetime", "timedelta");
  return epoch +
         timedelta(py::arg("microseconds") = absl::ToUnixMicros(*value));
}

template <typename T>
void ValidateOrThrow(const T& value) {
  const absl::Status status = value.Validate();
  if (!status.ok()) {
    ThrowStatus(status);
  }
}

template <typename T, typename Parent>
VectorView<T> MakeVectorView(std::vector<T>* values, Parent* parent) {
  py::object owner = py::cast(parent, py::return_value_policy::reference);
  return VectorView<T>(values, std::move(owner),
                       [parent] { ValidateOrThrow(*parent); });
}

template <typename T>
void BindVectorView(py::class_<VectorView<T>>& cls) {
  cls.def(
         "__len__",
         [](const VectorView<T>& view) { return view.values().size(); },
         "Return the number of elements in the vector.")
      .def(
          "__bool__",
          [](const VectorView<T>& view) { return !view.values().empty(); },
          "Return whether the vector contains any elements.")
      .def(
          "__iter__",
          [](VectorView<T>& view) {
            return py::make_iterator<
                py::return_value_policy::reference_internal>(
                view.values().begin(), view.values().end());
          },
          "Return an iterator over the elements.", py::keep_alive<0, 1>())
      .def(
          "__getitem__",
          [](VectorView<T>& view, py::ssize_t index) -> T& {
            return view.values()[VectorIndex(index, view.values().size())];
          },
          "Return the element at the given index.", py::arg("index"),
          py::return_value_policy::reference_internal)
      .def(
          "__getitem__",
          [](VectorView<T>& view, const py::slice& slice) {
            const SliceIndices indices =
                ComputeSlice(slice, view.values().size());
            py::list result;
            py::ssize_t index = indices.start;
            for (py::ssize_t count = 0; count < indices.length; ++count) {
              result.append(py::cast(
                  &view.values()[static_cast<size_t>(index)],
                  py::return_value_policy::reference_internal,
                  py::cast(&view, py::return_value_policy::reference)));
              index += indices.step;
            }
            return result;
          },
          "Return a list of the elements selected by the slice.",
          py::arg("slice"))
      .def(
          "__setitem__",
          [](VectorView<T>& view, py::ssize_t index, T value) {
            const size_t converted = VectorIndex(index, view.values().size());
            view.Mutate([&] { view.values()[converted] = std::move(value); });
          },
          "Assign a value to the element at the given index.", py::arg("index"),
          py::arg("value"))
      .def(
          "__setitem__",
          [](VectorView<T>& view, const py::slice& slice,
             const py::handle& replacements) {
            const SliceIndices indices =
                ComputeSlice(slice, view.values().size());
            std::vector<T> converted =
                VectorFromPython<T>(replacements, "slice assignment");
            if (indices.step != 1 &&
                converted.size() != static_cast<size_t>(indices.length)) {
              throw py::value_error(
                  "attempt to assign sequence of different size to extended "
                  "slice");
            }
            view.Mutate([&] {
              if (indices.step == 1) {
                auto first = view.values().begin() + indices.start;
                auto last = first + indices.length;
                first = view.values().erase(first, last);
                view.values().insert(first,
                                     std::make_move_iterator(converted.begin()),
                                     std::make_move_iterator(converted.end()));
                return;
              }
              py::ssize_t index = indices.start;
              for (T& value : converted) {
                view.values()[static_cast<size_t>(index)] = std::move(value);
                index += indices.step;
              }
            });
          },
          "Assign a sequence of values to the elements selected by the slice.",
          py::arg("slice"), py::arg("replacements"))
      .def(
          "__delitem__",
          [](VectorView<T>& view, py::ssize_t index) {
            const size_t converted = VectorIndex(index, view.values().size());
            view.Mutate([&] {
              view.values().erase(view.values().begin() +
                                  static_cast<std::ptrdiff_t>(converted));
            });
          },
          "Delete the element at the given index.", py::arg("index"))
      .def(
          "__delitem__",
          [](VectorView<T>& view, const py::slice& slice) {
            const SliceIndices indices =
                ComputeSlice(slice, view.values().size());
            view.Mutate([&] {
              if (indices.step == 1) {
                auto first = view.values().begin() + indices.start;
                view.values().erase(first, first + indices.length);
                return;
              }
              std::vector<size_t> erased;
              erased.reserve(static_cast<size_t>(indices.length));
              py::ssize_t index = indices.start;
              for (py::ssize_t count = 0; count < indices.length; ++count) {
                erased.push_back(static_cast<size_t>(index));
                index += indices.step;
              }
              std::sort(erased.rbegin(), erased.rend());
              for (const size_t item : erased) {
                view.values().erase(view.values().begin() +
                                    static_cast<std::ptrdiff_t>(item));
              }
            });
          },
          "Delete the elements selected by the slice.", py::arg("slice"))
      .def(
          "insert",
          [](VectorView<T>& view, py::ssize_t index, T value) {
            const auto size = static_cast<py::ssize_t>(view.values().size());
            if (index < 0) {
              index = std::max<py::ssize_t>(0, index + size);
            }
            if (index > size) {
              index = size;
            }
            view.Mutate([&] {
              view.values().insert(view.values().begin() + index,
                                   std::move(value));
            });
          },
          "Insert a value before the given index.", py::arg("index"),
          py::arg("value"))
      .def(
          "append",
          [](VectorView<T>& view, T value) {
            view.Mutate([&] { view.values().push_back(std::move(value)); });
          },
          "Append a value to the end of the vector.", py::arg("value"))
      .def(
          "extend",
          [](VectorView<T>& view, const py::handle& values) {
            std::vector<T> converted = VectorFromPython<T>(values, "values");
            view.Mutate([&] {
              view.values().insert(view.values().end(),
                                   std::make_move_iterator(converted.begin()),
                                   std::make_move_iterator(converted.end()));
            });
          },
          "Append every value from the iterable to the vector.",
          py::arg("values"))
      .def(
          "clear",
          [](VectorView<T>& view) {
            view.Mutate([&] { view.values().clear(); });
          },
          "Remove all elements from the vector.")
      .def(
          "pop",
          [](VectorView<T>& view, py::ssize_t index) {
            const size_t converted = VectorIndex(index, view.values().size());
            T result = view.values()[converted];
            view.Mutate([&] {
              view.values().erase(view.values().begin() +
                                  static_cast<std::ptrdiff_t>(converted));
            });
            return result;
          },
          "Remove and return the element at the given index (default last).",
          py::arg("index") = -1)
      .def(
          "remove",
          [](VectorView<T>& view, const T& value) {
            const auto found =
                std::find(view.values().begin(), view.values().end(), value);
            if (found == view.values().end()) {
              throw py::value_error("value is not in vector");
            }
            const auto index =
                static_cast<size_t>(found - view.values().begin());
            view.Mutate([&] {
              view.values().erase(view.values().begin() +
                                  static_cast<std::ptrdiff_t>(index));
            });
          },
          "Remove the first element equal to the given value.",
          py::arg("value"))
      .def(
          "count",
          [](const VectorView<T>& view, const T& value) {
            return std::count(view.values().begin(), view.values().end(),
                              value);
          },
          "Return the number of elements equal to the given value.",
          py::arg("value"))
      .def(
          "index",
          [](const VectorView<T>& view, const T& value) {
            const auto found =
                std::find(view.values().begin(), view.values().end(), value);
            if (found == view.values().end()) {
              throw py::value_error("value is not in vector");
            }
            return static_cast<size_t>(found - view.values().begin());
          },
          "Return the index of the first element equal to the given value.",
          py::arg("value"))
      .def(
          "reverse",
          [](VectorView<T>& view) {
            view.Mutate([&] {
              std::reverse(view.values().begin(), view.values().end());
            });
          },
          "Reverse the elements of the vector in place.")
      .def(
          "copy",
          [](VectorView<T>& view) {
            return VectorToPython(
                view.values(),
                py::cast(&view, py::return_value_policy::reference));
          },
          "Return a shallow copy of the elements as a list.")
      .def(
          "__contains__",
          [](const VectorView<T>& view, const T& value) {
            return std::find(view.values().begin(), view.values().end(),
                             value) != view.values().end();
          },
          "Return whether the vector contains the given value.",
          py::arg("value"))
      .def(
          "__eq__",
          [](VectorView<T>& view, const py::object& other) {
            return VectorToPython(
                       view.values(),
                       py::cast(&view, py::return_value_policy::reference))
                .equal(other);
          },
          "Return whether the vector equals the given object.",
          py::arg("other"))
      .def(
          "__repr__",
          [](VectorView<T>& view) {
            return py::repr(VectorToPython(
                view.values(),
                py::cast(&view, py::return_value_policy::reference)));
          },
          "Return the repr of the vector as a list.");
}

template <typename T>
py::bytes ToMsgpack(const T& value) {
  return py::bytes(ValueOrThrow(value.ToMsgpack()));
}

template <typename T>
T FromMsgpack(const py::handle& value) {
  return ValueOrThrow(T::FromMsgpack(BufferBytes(value)));
}

template <typename T>
void BindValueProtocol(py::class_<T>& cls) {
  cls.def(
         "validate", [](const T& value) { ValidateOrThrow(value); },
         "Raise if the value fails structural validation.")
      .def("to_msgpack", &ToMsgpack<T>,
           "Serialize the value to MessagePack bytes.")
      .def_static("from_msgpack", &FromMsgpack<T>,
                  "Deserialize a value from MessagePack bytes.",
                  py::arg("data"))
      .def(
          "__copy__", [](const T& value) { return value; },
          "Return a shallow copy of the value.")
      .def(
          "__deepcopy__", [](const T& value, const py::dict&) { return value; },
          "Return a deep copy of the value.", py::arg("memo"))
      .def(
          "__eq__", [](const T& left, const T& right) { return left == right; },
          "Return whether two values are equal.", py::arg("other"),
          py::is_operator());
}

}  // namespace

void BindData(py::module_& module) {
  module.attr("JSON_MIMETYPE") = std::string(data::kJsonMimetype);
  module.attr("MSGPACK_MIMETYPE") = std::string(data::kMsgpackMimetype);
  module.attr("TEXT_MIMETYPE") = std::string(data::kTextMimetype);
  module.attr("BYTES_MIMETYPE") = std::string(data::kBytesMimetype);
  module.attr("WIRE_MESSAGE_VERSION") = data::WireMessage::kVersion;
  module.def(
      "validate_name_string",
      [](std::string_view name) {
        const absl::Status status = data::ValidateName(name);
        if (!status.ok()) {
          ThrowStatus(status);
        }
        return std::string(name);
      },
      "Validate a name string and return it, raising if it is invalid.",
      py::arg("name"));

  py::class_<ByteMapView>(module, "_ByteMapView",
                          "Mutable mapping view over a byte-string map field.")
      .def(
          "__len__",
          [](const ByteMapView& value) { return value.values().size(); },
          "Return the number of entries in the mapping.")
      .def(
          "__iter__",
          [](const ByteMapView& value) -> py::typing::Iterator<py::str> {
            return ByteMapToPython(value.values()).attr("__iter__")();
          },
          "Return an iterator over the keys.")
      .def(
          "__contains__",
          [](const ByteMapView& value, std::string_view key) {
            return value.values().find(key) != value.values().end();
          },
          "Return whether the mapping contains the given key.", py::arg("key"))
      .def(
          "__getitem__",
          [](const ByteMapView& value, std::string_view key) {
            const auto found = value.values().find(key);
            if (found == value.values().end()) {
              throw py::key_error(std::string(key));
            }
            return py::bytes(found->second);
          },
          "Return the bytes stored under the given key.", py::arg("key"))
      .def(
          "__setitem__",
          [](ByteMapView& value, std::string key, const py::handle& item) {
            const absl::Status validation = data::ValidateName(key);
            if (!validation.ok()) {
              ThrowStatus(validation);
            }
            value.values().insert_or_assign(
                std::move(key), BytesFromPython(item, "mapping value"));
          },
          "Store bytes under the given key.", py::arg("key"), py::arg("item"))
      .def(
          "__delitem__",
          [](ByteMapView& value, std::string_view key) {
            if (value.values().erase(key) == 0) {
              throw py::key_error(std::string(key));
            }
          },
          "Delete the entry with the given key.", py::arg("key"))
      .def(
          "keys",
          [](const ByteMapView& value) -> py::typing::Iterable<py::str> {
            return ByteMapToPython(value.values()).attr("keys")();
          },
          "Return a view of the mapping's keys.")
      .def(
          "values",
          [](const ByteMapView& value) -> py::typing::Iterable<py::bytes> {
            return ByteMapToPython(value.values()).attr("values")();
          },
          "Return a view of the mapping's values.")
      .def(
          "items",
          [](const ByteMapView& value)
              -> py::typing::Iterable<py::typing::Tuple<py::str, py::bytes>> {
            return ByteMapToPython(value.values()).attr("items")();
          },
          "Return a view of the mapping's key/value pairs.")
      .def(
          "get",
          [](const ByteMapView& value, std::string_view key,
             const py::typing::Optional<py::bytes>& default_value)
              -> py::typing::Optional<py::bytes> {
            const auto found = value.values().find(key);
            if (found == value.values().end()) {
              return default_value;
            }
            return py::typing::Optional<py::bytes>(py::bytes(found->second));
          },
          "Return the bytes for a key, or the default if it is absent.",
          py::arg("key"), py::arg("default") = py::none())
      .def(
          "update",
          [](ByteMapView& value, const py::handle& updates) {
            data::ByteMap converted = ByteMapValue(updates);
            for (auto& [key, item] : converted) {
              value.values().insert_or_assign(key, std::move(item));
            }
          },
          "Merge entries from another mapping into this one.",
          py::arg("updates"))
      .def(
          "clear", [](ByteMapView& value) { value.values().clear(); },
          "Remove all entries from the mapping.")
      .def(
          "copy",
          [](const ByteMapView& value) {
            return ByteMapToPython(value.values());
          },
          "Return a plain dict copy of the mapping.")
      .def(
          "__eq__",
          [](const ByteMapView& value, const py::object& other) {
            return ByteMapToPython(value.values()).equal(other);
          },
          "Return whether the mapping equals the given object.",
          py::arg("other"))
      .def(
          "__repr__",
          [](const ByteMapView& value) {
            return py::repr(ByteMapToPython(value.values()));
          },
          "Return the repr of the mapping as a dict.");

  py::class_<VectorView<data::Port>> port_vector_view(
      module, "_PortVectorView", "Mutable list view over a Port vector field.");
  py::class_<VectorView<data::NodeFragment>> fragment_vector_view(
      module, "_NodeFragmentVectorView",
      "Mutable list view over a NodeFragment vector field.");
  py::class_<VectorView<data::ActionMessage>> action_vector_view(
      module, "_ActionMessageVectorView",
      "Mutable list view over an ActionMessage vector field.");

  py::class_<data::ChunkMetadata> metadata(
      module, "ChunkMetadata", "Metadata describing a chunk of node data.",
      py::dynamic_attr());
  metadata
      .def(py::init([](std::string mimetype, const py::object& timestamp,
                       const py::object& attributes) {
             data::ChunkMetadata result{
                 .mimetype = std::move(mimetype),
                 .timestamp = TimestampFromPython(timestamp),
                 .attributes = ByteMapValue(attributes)};
             ValidateOrThrow(result);
             return result;
           }),
           "Create chunk metadata from a MIME type, timestamp, and attributes.",
           py::arg("mimetype"), py::arg("timestamp") = py::none(),
           py::arg("attributes") = py::dict())
      .def_readwrite("mimetype", &data::ChunkMetadata::mimetype,
                     "MIME type describing the chunk payload.")
      .def_property(
          "timestamp",
          [](const data::ChunkMetadata& value)
              -> py::typing::Optional<NativeTime> {
            return TimestampToPython(value.timestamp);
          },
          [](data::ChunkMetadata& value, const py::object& timestamp) {
            value.timestamp = TimestampFromPython(timestamp);
          },
          "Optional timestamp associated with the chunk.")
      .def_property(
          "attributes",
          [](data::ChunkMetadata& value) {
            return ByteMapView(
                &value.attributes,
                py::cast(&value, py::return_value_policy::reference));
          },
          [](data::ChunkMetadata& value, const py::object& attributes) {
            value.attributes = ByteMapValue(attributes);
            ValidateOrThrow(value);
          },
          "Byte-string attribute map attached to the chunk.")
      .def_property_readonly("approx_bytes", &data::ChunkMetadata::ApproxBytes,
                             "Approximate in-memory size of the metadata in "
                             "bytes.")
      .def(
          "get_attribute",
          [](const data::ChunkMetadata& value, std::string_view key) {
            return py::bytes(ValueOrThrow(value.GetAttribute(key)));
          },
          "Return the attribute bytes for a key, raising if it is absent.",
          py::arg("key"))
      .def(
          "set_attribute",
          [](data::ChunkMetadata& value, std::string key,
             const py::handle& bytes) {
            const absl::Status status = value.SetAttribute(
                std::move(key), BytesFromPython(bytes, "value"));
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Set the attribute bytes for a key.", py::arg("key"),
          py::arg("bytes"))
      .def("debug_string", &data::ChunkMetadata::DebugString,
           "Return a human-readable debug string.")
      .def("__repr__", &data::ChunkMetadata::DebugString,
           "Return a human-readable debug string.");
  BindValueProtocol(metadata);

  py::class_<data::Chunk> chunk(
      module, "Chunk", "A unit of node data with optional metadata and ref.",
      py::dynamic_attr());
  chunk
      .def(
          py::init([](const py::object& metadata, std::string ref,
                      const py::typing::Union<py::str, py::bytes, py::bytearray,
                                              py::memoryview>& raw_data) {
            std::optional<data::ChunkMetadata> converted_metadata;
            if (!metadata.is_none()) {
              converted_metadata = metadata.cast<data::ChunkMetadata>();
            }
            const std::string mimetype = converted_metadata.has_value()
                                             ? converted_metadata->mimetype
                                             : std::string();
            data::Chunk result{.metadata = std::move(converted_metadata),
                               .ref = std::move(ref),
                               .data = ChunkDataFromPython(raw_data, mimetype)};
            ValidateOrThrow(result);
            return result;
          }),
          "Create a chunk from optional metadata, a ref, and payload data.",
          py::arg("metadata") = py::none(), py::arg("ref") = "",
          py::arg("data") = py::bytes())
      .def_property(
          "metadata",
          [](data::Chunk& value) -> py::typing::Optional<data::ChunkMetadata> {
            if (!value.metadata.has_value()) {
              return py::none();
            }
            return py::cast(
                &*value.metadata, py::return_value_policy::reference_internal,
                py::cast(&value, py::return_value_policy::reference));
          },
          [](data::Chunk& value, const py::object& metadata_value) {
            if (metadata_value.is_none()) {
              value.metadata = std::nullopt;
            } else {
              value.metadata = metadata_value.cast<data::ChunkMetadata>();
            }
            ValidateOrThrow(value);
          },
          "Optional metadata describing the chunk.")
      .def_readwrite("ref", &data::Chunk::ref,
                     "Reference identifying the chunk's stored payload.")
      .def_property(
          "data",
          [](const data::Chunk& value) -> py::bytes {
            return py::bytes(value.data);
          },
          [](data::Chunk& value,
             const py::typing::Union<py::str, py::bytes, py::bytearray,
                                     py::memoryview>& raw_data) {
            value.data = ChunkDataFromPython(raw_data, value.GetMimetype());
            ValidateOrThrow(value);
          },
          "Raw payload bytes of the chunk.")
      .def_property_readonly(
          "approx_bytes", &data::Chunk::ApproxBytes,
          "Approximate in-memory size of the chunk in bytes.")
      .def("get_mimetype", &data::Chunk::GetMimetype,
           "Return the chunk's MIME type, or empty if it has no metadata.")
      .def(
          "materialize",
          [](data::Chunk& value) {
            const absl::Status status = value.Materialize();
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          "Encode an attached local object into this chunk's payload bytes.")
      .def("is_empty", &data::Chunk::IsEmpty,
           "Return whether the chunk has no payload data.")
      .def("is_null", &data::Chunk::IsNull,
           "Return whether the chunk is null (no metadata and no data).")
      .def("debug_string", &data::Chunk::DebugString,
           "Return a human-readable debug string.")
      .def("__repr__", &data::Chunk::DebugString,
           "Return a human-readable debug string.");
  BindValueProtocol(chunk);

  py::class_<data::StorageCredentials>(
      module, "StorageCredentials",
      "Scheme-labelled credential fields for a host storage resolver.")
      .def(py::init([](std::string scheme, py::dict fields) {
             data::StorageCredentials value{.scheme = std::move(scheme),
                                            .fields = {}};
             for (const auto item : fields) {
               value.fields.emplace(py::cast<std::string>(item.first),
                                    py::cast<std::string>(item.second));
             }
             ValidateOrThrow(value);
             return value;
           }),
           "Create scheme-labelled credentials.", py::arg("scheme"),
           py::arg("fields") = py::dict())
      .def(
          "__copy__", [](const data::StorageCredentials& self) { return self; },
          "Copy this native value.")
      .def(
          "__deepcopy__",
          [](const data::StorageCredentials& self, py::dict) { return self; },
          "Copy this native value and its owned fields.", py::arg("memo"))
      .def(
          "__eq__",
          [](const data::StorageCredentials& a,
             const data::StorageCredentials& b) { return a == b; },
          "Compare credential values.", py::arg("other"))
      .def_readwrite("scheme", &data::StorageCredentials::scheme,
                     "Authentication scheme interpreted by the host.")
      .def_property(
          "fields",
          [](const data::StorageCredentials& self) {
            py::dict result;
            for (const auto& [key, value] : self.fields) {
              result[py::str(key)] = py::str(value);
            }
            return result;
          },
          [](data::StorageCredentials& self, py::dict fields) {
            data::StorageCredentials updated{.scheme = self.scheme,
                                             .fields = {}};
            for (const auto item : fields) {
              updated.fields.emplace(py::cast<std::string>(item.first),
                                     py::cast<std::string>(item.second));
            }
            ValidateOrThrow(updated);
            self = std::move(updated);
          },
          "Scheme-specific string fields.")
      .def(
          "__repr__",
          [](const data::StorageCredentials&) {
            return "StorageCredentials(<redacted>)";
          },
          "Describe credentials without exposing their fields.");
  py::class_<data::StorageService>(
      module, "StorageService",
      "One named service participating in a storage backend.")
      .def(py::init([](std::string role, std::string endpoint,
                       std::optional<data::StorageCredentials> credentials) {
             data::StorageService value{.role = std::move(role),
                                        .endpoint = std::move(endpoint),
                                        .credentials = std::move(credentials)};
             ValidateOrThrow(value);
             return value;
           }),
           "Create service access information.", py::arg("role"),
           py::arg("endpoint") = "", py::arg("credentials") = std::nullopt)
      .def(
          "__copy__", [](const data::StorageService& self) { return self; },
          "Copy this native value.")
      .def(
          "__deepcopy__",
          [](const data::StorageService& self, py::dict) { return self; },
          "Copy this native value and its owned fields.", py::arg("memo"))
      .def(
          "__eq__",
          [](const data::StorageService& a, const data::StorageService& b) {
            return a == b;
          },
          "Compare service access information.", py::arg("other"))
      .def_readwrite("role", &data::StorageService::role,
                     "Service role within the backend.")
      .def_readwrite("endpoint", &data::StorageService::endpoint,
                     "Host-interpreted service endpoint.")
      .def_readwrite("credentials", &data::StorageService::credentials,
                     "Optional authentication fields.");
  py::class_<data::StorageIdentity>(
      module, "StorageIdentity",
      "Logical storage namespace with optional service access information.")
      .def(py::init([](std::string id,
                       std::vector<data::StorageService> services,
                       std::optional<data::StorageCredentials> credentials) {
             data::StorageIdentity value{.id = std::move(id),
                                         .credentials = std::move(credentials),
                                         .services = std::move(services)};
             ValidateOrThrow(value);
             return value;
           }),
           "Create a storage identity.", py::arg("id"),
           py::arg("services") = std::vector<data::StorageService>{},
           py::arg("credentials") = std::nullopt)
      .def(
          "__copy__", [](const data::StorageIdentity& self) { return self; },
          "Copy this native value.")
      .def(
          "__deepcopy__",
          [](const data::StorageIdentity& self, py::dict) { return self; },
          "Copy this native value and its owned fields.", py::arg("memo"))
      .def(
          "__eq__",
          [](const data::StorageIdentity& a, const data::StorageIdentity& b) {
            return a == b;
          },
          "Compare storage access information.", py::arg("other"))
      .def_readwrite("id", &data::StorageIdentity::id,
                     "Logical namespace interpreted by the host resolver.")
      .def_readwrite("credentials", &data::StorageIdentity::credentials,
                     "Optional namespace-level access information.")
      .def_readwrite("services", &data::StorageIdentity::services,
                     "Optional service access information.")
      .def("__repr__", &data::StorageIdentity::DebugString,
           "Describe the namespace without credential values.");

  py::class_<data::NodeRef> node_ref(
      module, "NodeRef",
      "Reference to a fragment range of another logical node.",
      py::dynamic_attr());
  node_ref
      .def(py::init([](std::string id,
                       const py::typing::Optional<py::int_>& offset,
                       const py::handle& length,
                       std::optional<data::StorageIdentity> storage) {
             data::NodeRef result{
                 .id = std::move(id),
                 .offset = static_cast<std::uint32_t>(UnsignedValue(
                     offset, std::numeric_limits<std::uint32_t>::max(),
                     "offset")),
                 .length = OptionalLength(length),
                 .storage = std::move(storage)};
             ValidateOrThrow(result);
             return result;
           }),
           "Create a storage-qualified reference to a fragment range.",
           py::arg("id"), py::arg("offset") = 0, py::arg("length") = py::none(),
           py::arg("storage") = std::nullopt)
      .def_readwrite("id", &data::NodeRef::id,
                     "Identifier of the referenced node.")
      .def_readwrite("offset", &data::NodeRef::offset,
                     "First referenced fragment sequence.")
      .def_readwrite("length", &data::NodeRef::length,
                     "Optional number of referenced fragments.")
      .def_readwrite("storage", &data::NodeRef::storage,
                     "Optional host-resolved storage namespace.")
      .def_property_readonly("approx_bytes", &data::NodeRef::ApproxBytes,
                             "Approximate in-memory size of the ref in bytes.")
      .def("debug_string", &data::NodeRef::DebugString,
           "Return a human-readable debug string.")
      .def(
          "with_credentials",
          [](const data::NodeRef& self, data::StorageCredentials selected,
             const std::optional<std::string>& service) {
            return ValueOrThrow(
                self.WithCredentials(std::move(selected), service));
          },
          "Return a qualified copy with selected access fields.",
          py::arg("credentials"), py::arg("service") = std::nullopt)
      .def("__repr__", &data::NodeRef::DebugString,
           "Return a human-readable debug string.");
  BindValueProtocol(node_ref);

  py::class_<data::NodeFragment> fragment(
      module, "NodeFragment",
      "A fragment of a logical node carrying a Chunk or NodeRef.",
      py::dynamic_attr());
  fragment
      .def(py::init([](const py::object& value, std::string id,
                       const py::typing::Optional<py::int_>& seq,
                       bool continued) {
             std::variant<data::Chunk, data::NodeRef> converted;
             if (py::isinstance<data::Chunk>(value)) {
               converted = value.cast<data::Chunk>();
             } else if (py::isinstance<data::NodeRef>(value)) {
               converted = value.cast<data::NodeRef>();
             } else {
               ThrowStatus(absl::InvalidArgumentError(
                   "data must be a Chunk or NodeRef"));
             }
             data::NodeFragment result{.id = std::move(id),
                                       .data = std::move(converted),
                                       .seq = OptionalUint32(seq, "seq"),
                                       .continued = continued};
             ValidateOrThrow(result);
             return result;
           }),
           "Create a node fragment from Chunk/NodeRef data and framing fields.",
           py::arg("data"), py::arg("id") = "", py::arg("seq") = py::none(),
           py::arg("continued") = false)
      .def_readwrite("id", &data::NodeFragment::id,
                     "Identifier of the logical node this fragment belongs to.")
      .def_property(
          "data",
          [](data::NodeFragment& value)
              -> py::typing::Union<data::Chunk, data::NodeRef> {
            if (auto* inner = std::get_if<data::Chunk>(&value.data)) {
              return py::cast(
                  inner, py::return_value_policy::reference_internal,
                  py::cast(&value, py::return_value_policy::reference));
            }
            return py::cast(
                &std::get<data::NodeRef>(value.data),
                py::return_value_policy::reference_internal,
                py::cast(&value, py::return_value_policy::reference));
          },
          [](data::NodeFragment& value, const py::object& inner) {
            if (py::isinstance<data::Chunk>(inner)) {
              value.data = inner.cast<data::Chunk>();
            } else if (py::isinstance<data::NodeRef>(inner)) {
              value.data = inner.cast<data::NodeRef>();
            } else {
              ThrowStatus(absl::InvalidArgumentError(
                  "data must be a Chunk or NodeRef"));
            }
            ValidateOrThrow(value);
          },
          "Payload of the fragment as either a Chunk or a NodeRef.")
      .def_readwrite("seq", &data::NodeFragment::seq,
                     "Optional sequence number of the fragment.")
      .def_readwrite("continued", &data::NodeFragment::continued,
                     "Whether more fragments follow for this node.")
      .def_property_readonly("approx_bytes", &data::NodeFragment::ApproxBytes,
                             "Approximate in-memory size of the fragment in "
                             "bytes.")
      .def(
          "get_chunk",
          [](data::NodeFragment& value) -> data::Chunk& {
            return *ValueOrThrow(value.GetChunk());
          },
          "Return the fragment's Chunk, raising if it holds a NodeRef.",
          py::return_value_policy::reference_internal)
      .def(
          "get_node_ref",
          [](data::NodeFragment& value) -> data::NodeRef& {
            return *ValueOrThrow(value.GetNodeRef());
          },
          "Return the fragment's NodeRef, raising if it holds a Chunk.",
          py::return_value_policy::reference_internal)
      .def("debug_string", &data::NodeFragment::DebugString,
           "Return a human-readable debug string.")
      .def("__repr__", &data::NodeFragment::DebugString,
           "Return a human-readable debug string.");
  BindValueProtocol(fragment);

  py::class_<data::Port> port(module, "Port",
                              "A named input or output port of an action.",
                              py::dynamic_attr());
  port.def(py::init([](std::string name, std::string id) {
             data::Port result{.name = std::move(name), .id = std::move(id)};
             ValidateOrThrow(result);
             return result;
           }),
           "Create a port from a name and node id.", py::arg("name") = "",
           py::arg("id") = "")
      .def_readwrite("name", &data::Port::name, "Name of the port.")
      .def_readwrite("id", &data::Port::id,
                     "Identifier of the node bound to the port.")
      .def_property_readonly("approx_bytes", &data::Port::ApproxBytes,
                             "Approximate in-memory size of the port in bytes.")
      .def("debug_string", &data::Port::DebugString,
           "Return a human-readable debug string.")
      .def("__repr__", &data::Port::DebugString,
           "Return a human-readable debug string.");
  BindValueProtocol(port);

  py::class_<data::ActionMessage> action(
      module, "ActionMessage",
      "A message invoking a named action with input and output ports.",
      py::dynamic_attr());
  action
      .def(
          py::init([](std::string id, std::string name,
                      const py::object& inputs, const py::object& outputs,
                      const py::typing::Optional<PyMapping<py::str, py::bytes>>&
                          headers) {
            data::ActionMessage result{
                .id = std::move(id),
                .name = std::move(name),
                .inputs = VectorFromPython<data::Port>(inputs, "inputs"),
                .outputs = VectorFromPython<data::Port>(outputs, "outputs"),
                .headers = ByteMapValue(headers)};
            ValidateOrThrow(result);
            return result;
          }),
          "Create an action message from id, name, ports, and headers.",
          py::arg("id") = "", py::arg("name") = "",
          py::arg("inputs") = py::list(), py::arg("outputs") = py::list(),
          py::arg("headers") = py::dict())
      .def_readwrite("id", &data::ActionMessage::id,
                     "Identifier of the action invocation.")
      .def_readwrite("name", &data::ActionMessage::name,
                     "Name of the action being invoked.")
      .def_property(
          "inputs",
          [](data::ActionMessage& value) {
            return MakeVectorView(&value.inputs, &value);
          },
          [](data::ActionMessage& value, const py::object& inputs) {
            value.inputs = VectorFromPython<data::Port>(inputs, "inputs");
            ValidateOrThrow(value);
          },
          "Input ports of the action.")
      .def_property(
          "outputs",
          [](data::ActionMessage& value) {
            return MakeVectorView(&value.outputs, &value);
          },
          [](data::ActionMessage& value, const py::object& outputs) {
            value.outputs = VectorFromPython<data::Port>(outputs, "outputs");
            ValidateOrThrow(value);
          },
          "Output ports of the action.")
      .def_property(
          "headers",
          [](data::ActionMessage& value) {
            return ByteMapView(
                &value.headers,
                py::cast(&value, py::return_value_policy::reference));
          },
          [](data::ActionMessage& value,
             const py::typing::Optional<PyMapping<py::str, py::bytes>>&
                 headers) {
            value.headers = ByteMapValue(headers);
            ValidateOrThrow(value);
          },
          "Byte-string header map attached to the action.")
      .def_property_readonly("approx_bytes", &data::ActionMessage::ApproxBytes,
                             "Approximate in-memory size of the message in "
                             "bytes.")
      .def("debug_string", &data::ActionMessage::DebugString,
           "Return a human-readable debug string.")
      .def("__repr__", &data::ActionMessage::DebugString,
           "Return a human-readable debug string.");
  BindValueProtocol(action);

  py::class_<data::WireMessage> wire(
      module, "WireMessage",
      "A wire-format message bundling node fragments and actions.",
      py::dynamic_attr());
  wire.def(py::init(
               [](const py::object& node_fragments, const py::object& actions,
                  const py::typing::Optional<PyMapping<py::str, py::bytes>>&
                      headers) {
                 data::WireMessage result{
                     .node_fragments = VectorFromPython<data::NodeFragment>(
                         node_fragments, "node_fragments"),
                     .actions = VectorFromPython<data::ActionMessage>(
                         actions, "actions"),
                     .headers = ByteMapValue(headers)};
                 ValidateOrThrow(result);
                 return result;
               }),
           "Create a wire message from node fragments, actions, and headers.",
           py::arg("node_fragments") = py::list(),
           py::arg("actions") = py::list(), py::arg("headers") = py::dict())
      .def_property(
          "node_fragments",
          [](data::WireMessage& value) {
            return MakeVectorView(&value.node_fragments, &value);
          },
          [](data::WireMessage& value, const py::object& fragments) {
            value.node_fragments = VectorFromPython<data::NodeFragment>(
                fragments, "node_fragments");
            ValidateOrThrow(value);
          },
          "Node fragments carried by the message.")
      .def_property(
          "actions",
          [](data::WireMessage& value) {
            return MakeVectorView(&value.actions, &value);
          },
          [](data::WireMessage& value, const py::object& actions) {
            value.actions =
                VectorFromPython<data::ActionMessage>(actions, "actions");
            ValidateOrThrow(value);
          },
          "Action messages carried by the message.")
      .def_property(
          "headers",
          [](data::WireMessage& value) {
            return ByteMapView(
                &value.headers,
                py::cast(&value, py::return_value_policy::reference));
          },
          [](data::WireMessage& value,
             const py::typing::Optional<PyMapping<py::str, py::bytes>>&
                 headers) {
            value.headers = ByteMapValue(headers);
            ValidateOrThrow(value);
          },
          "Byte-string header map attached to the message.")
      .def_property_readonly("approx_bytes", &data::WireMessage::ApproxBytes,
                             "Approximate in-memory size of the message in "
                             "bytes.")
      .def("debug_string", &data::WireMessage::DebugString,
           "Return a human-readable debug string.")
      .def(
          "to_json",
          [](const data::WireMessage& value) {
            return ValueOrThrow(data::WireMessageToJson(value));
          },
          "Serialize the message to its JSON wire encoding.")
      .def_static(
          "from_json",
          [](std::string_view value) {
            return ValueOrThrow(data::WireMessageFromJson(value));
          },
          "Deserialize a message from its JSON wire encoding.",
          py::arg("value"))
      .def("__repr__", &data::WireMessage::DebugString,
           "Return a human-readable debug string.");
  BindValueProtocol(wire);
  wire.attr("VERSION") = data::WireMessage::kVersion;

  BindVectorView(port_vector_view);
  BindVectorView(fragment_vector_view);
  BindVectorView(action_vector_view);

  module.def("is_half_close_message", &data::IsHalfCloseMessage,
             "Return whether the message is a half-close signal.",
             py::arg("message"));
  module.def(
      "make_half_close_message",
      [](const py::typing::Optional<PyMapping<py::str, py::bytes>>& trailers) {
        return data::MakeHalfCloseMessage(ByteMapValue(trailers));
      },
      "Build a half-close wire message carrying the given trailers.",
      py::arg("trailers") = py::dict());
  module.def(
      "_fast_make_chunk",
      [](std::string mimetype, const py::bytes& data) {
        char* buf = nullptr;
        Py_ssize_t len = 0;
        if (PyBytes_AsStringAndSize(data.ptr(), &buf, &len) < 0) {
          throw py::error_already_set();
        }
        data::Chunk chunk;
        chunk.metadata.emplace();
        chunk.metadata->mimetype = std::move(mimetype);
        chunk.data.assign(buf, static_cast<size_t>(len));
        return chunk;
      },
      "Internal helper: construct a validated Chunk from exact mimetype and "
      "bytes.",
      py::arg("mimetype"), py::arg("data"));
  module.def(
      "_fast_make_text_chunk",
      [](const py::str& text) {
        Py_ssize_t len = 0;
        const char* utf8 = PyUnicode_AsUTF8AndSize(text.ptr(), &len);
        if (utf8 == nullptr) {
          throw py::error_already_set();
        }
        data::Chunk chunk;
        chunk.metadata.emplace();
        chunk.metadata->mimetype = "text/plain";
        chunk.data.assign(utf8, static_cast<size_t>(len));
        return chunk;
      },
      "Internal helper: construct a text/plain Chunk directly from a str.",
      py::arg("text"));
  module.def(
      "_fast_chunk_decode_info",
      [](data::Chunk& chunk)
          -> py::typing::Optional<py::typing::Tuple<py::str, py::bytes>> {
        if (!chunk.ref.empty() || data::IsStatusChunk(chunk) ||
            PythonObjectIn(chunk) != nullptr) {
          return py::none();
        }
        if (chunk.HasObject()) {
          const absl::Status status = chunk.Materialize();
          if (!status.ok()) {
            ThrowStatus(status);
          }
        }
        const std::string mimetype = chunk.GetMimetype();
        if (mimetype.empty()) {
          return py::none();
        }
        return py::make_tuple(py::str(mimetype),
                              py::bytes(chunk.data.data(), chunk.data.size()));
      },
      "Internal helper: return (mimetype, data_bytes) for a plain chunk, or "
      "None when slow-path decoding is required.",
      py::arg("chunk"));
}

}  // namespace a11::python
