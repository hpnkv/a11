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

#include "python/interop.h"

#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include <Python.h>
#include <absl/base/no_destructor.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/synchronization/mutex.h>
#include <absl/time/time.h>
#include <nlohmann/json.hpp>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11_abseil/absl_casters.h>
#include <pybind11_abseil/compat/status_from_py_exc.h>
#include <pybind11_abseil/status_casters.h>
#include <pythread.h>

#include "a11/status.h"
#include "python/native_types.h"

namespace a11::python {
namespace {

// (GilForDestructor was here.

// The last event loop A11 was seen running on, for an owner that could not
// capture one when it was created.
absl::Mutex& RememberedLoopMutex() {
  static absl::NoDestructor<absl::Mutex> mutex;
  return *mutex;
}

std::shared_ptr<PythonLoop>& RememberedLoop() {
  static absl::NoDestructor<std::shared_ptr<PythonLoop>> loop;
  return *loop;
}

struct CachedAsyncio {
  PyObject* absl_nullable get_running_loop = nullptr;
  PyObject* absl_nullable create_native_future = nullptr;
  PyObject* absl_nullable complete_future = nullptr;
  PyObject* absl_nullable schedule_awaitable_threadsafe = nullptr;
  PyObject* absl_nullable invoke_async = nullptr;
  bool atexit_registered = false;
  bool shutdown = false;

  void ClearWithGilHeld() {
    shutdown = true;
    Py_CLEAR(get_running_loop);
    Py_CLEAR(create_native_future);
    Py_CLEAR(complete_future);
    Py_CLEAR(schedule_awaitable_threadsafe);
    Py_CLEAR(invoke_async);
  }
};

CachedAsyncio& AsyncioCache() {
  static absl::NoDestructor<CachedAsyncio> cache;
  return *cache;
}

void EnsureAsyncioAtexit(CachedAsyncio* absl_nonnull cache) {
  if (cache->atexit_registered) {
    return;
  }
  cache->atexit_registered = true;
  try {
    py::module_::import("atexit").attr("register")(
        py::cpp_function([cache] { cache->ClearWithGilHeld(); }));
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  }
}

py::object CachedAttr(PyObject* absl_nullable* absl_nonnull slot,
                      const char* absl_nonnull module_name,
                      const char* absl_nonnull attr_name) {
  CachedAsyncio& cache = AsyncioCache();
  if (!InterpreterIsGoingAway() && !cache.shutdown) {
    if (*slot != nullptr) {
      return py::reinterpret_borrow<py::object>(*slot);
    }
    py::object loaded = py::module_::import(module_name).attr(attr_name);
    EnsureAsyncioAtexit(&cache);
    if (!cache.shutdown && *slot == nullptr) {
      *slot = loaded.inc_ref().ptr();
    }
    return loaded;
  }
  return py::module_::import(module_name).attr(attr_name);
}

absl::StatusCode CanonicalStatusCode(int value) {
  if (value < static_cast<int>(absl::StatusCode::kOk) ||
      value > static_cast<int>(absl::StatusCode::kUnauthenticated)) {
    return absl::StatusCode::kUnknown;
  }
  return static_cast<absl::StatusCode>(value);
}

}  // namespace

std::shared_ptr<PythonLoop> PythonLoop::Adopt(py::object loop) {
  struct MakeSharedEnabler final : PythonLoop {
    explicit MakeSharedEnabler(PyObject* loop) : PythonLoop(loop) {}
  };

  return std::make_shared<MakeSharedEnabler>(loop.release().ptr());
}

void PythonLoop::Remember(const std::shared_ptr<PythonLoop>& loop) {
  if (loop == nullptr) {
    return;
  }
  // Callers hold the GIL, so nothing inside this section may reach for it: the
  // assignment copies a shared_ptr and, at most, retires the previous loop's
  // reference, which only queues.
  absl::MutexLock lock(RememberedLoopMutex());
  RememberedLoop() = loop;
}

std::shared_ptr<PythonLoop> PythonLoop::Remembered() {
  absl::MutexLock lock(RememberedLoopMutex());
  return RememberedLoop();
}

std::shared_ptr<PythonLoop> PythonLoop::CaptureRunning() {
  py::gil_scoped_acquire acquire;
  py::object running;
  try {
    running = GetRunningLoop();
  } catch (const py::error_already_set&) {
    PyErr_Clear();
    return nullptr;
  } catch (...) {
    return nullptr;
  }
  std::shared_ptr<PythonLoop> loop = Adopt(std::move(running));
  Remember(loop);
  return loop;
}

void PythonLoop::NoteRunningLoop() {
  (void)CaptureRunning();
}

absl::StatusOr<std::shared_ptr<PythonLoop>> PythonLoop::Capture() {
  if (std::shared_ptr<PythonLoop> running = CaptureRunning();
      running != nullptr) {
    return running;
  }
  py::gil_scoped_acquire acquire;
  try {
    return Adopt(
        py::module_::import("asyncio").attr("get_event_loop_policy")().attr(
            "get_event_loop")());
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::FailedPreconditionError(error.what());
  } catch (...) {
    return absl::FailedPreconditionError(
        "Unable to capture a Python asyncio event loop");
  }
}

absl::StatusOr<std::shared_ptr<PythonLoop>> PythonLoop::Resolve() {
  if (std::shared_ptr<PythonLoop> running = CaptureRunning();
      running != nullptr) {
    return running;
  }
  if (std::shared_ptr<PythonLoop> remembered = Remembered();
      remembered != nullptr && !remembered->IsClosed()) {
    return remembered;
  }
  py::gil_scoped_acquire acquire;
  try {
    py::object probed =
        py::module_::import("a11._asyncio").attr("_resolve_event_loop")();
    if (probed.is_none()) {
      return absl::FailedPreconditionError(
          "No asyncio event loop to run this Python callback on. A11 posts a "
          "handler to the loop it is used from, so one has to be running (or "
          "set with asyncio.set_event_loop) by the time the handler is "
          "invoked.");
    }
    std::shared_ptr<PythonLoop> loop = Adopt(std::move(probed));
    Remember(loop);
    return loop;
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::FailedPreconditionError(error.what());
  } catch (...) {
    return absl::FailedPreconditionError(
        "Unable to resolve a Python asyncio event loop");
  }
}

bool PythonLoop::IsClosed() const {
  py::gil_scoped_acquire acquire;
  try {
    return py::reinterpret_borrow<py::object>(loop_)
        .attr("is_closed")()
        .cast<bool>();
  } catch (const py::error_already_set&) {
    PyErr_Clear();
    return true;
  } catch (...) {
    return true;
  }
}

PythonLoop::~PythonLoop() {
  // Deferred, not released here.
  DeferredPythonRefs::Retire(std::exchange(loop_, nullptr));
}

absl::StatusOr<std::shared_ptr<PythonLoop::Cancellation>> PythonLoop::Schedule(
    const py::object& awaitable, const py::object& completion) const {
  try {
    auto loop = py::reinterpret_borrow<py::object>(loop_);
    py::object cancellation = CachedAttr(
        &AsyncioCache().schedule_awaitable_threadsafe, "a11._asyncio",
        "_schedule_awaitable_threadsafe")(loop, awaitable, completion);
    return std::make_shared<Cancellation>(cancellation);
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::UnknownError(error.what());
  } catch (...) {
    return absl::UnknownError(
        "Scheduling work on the Python event loop raised an exception");
  }
}

PythonLoop::Cancellation::Cancellation(py::handle callback)
    : callback_(callback.inc_ref().ptr()) {}

PythonLoop::Cancellation::~Cancellation() {
  DeferredPythonRefs::Retire(std::exchange(callback_, nullptr));
}

void PythonLoop::Cancellation::Cancel() const {
  py::gil_scoped_acquire acquire;
  try {
    py::reinterpret_borrow<py::function>(callback_)();
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  }
}

absl::StatusOr<std::shared_ptr<AsyncPythonCallback>>
AsyncPythonCallback::Create(const py::object& callable) {
  if (!PyCallable_Check(callable.ptr())) {
    return absl::InvalidArgumentError("callback must be callable");
  }
  absl::StatusOr<std::shared_ptr<PythonLoop>> loop = PythonLoop::Capture();
  if (!loop.ok()) {
    return loop.status();
  }

  struct MakeSharedEnabler final : AsyncPythonCallback {
    MakeSharedEnabler(PyObject* callable, std::shared_ptr<PythonLoop> loop)
        : AsyncPythonCallback(callable, std::move(loop)) {}
  };

  return std::make_shared<MakeSharedEnabler>(callable.inc_ref().ptr(),
                                             std::move(*loop));
}

AsyncPythonCallback::~AsyncPythonCallback() {
  DeferredPythonRefs::Retire(std::exchange(callable_, nullptr));
}

absl::Status StatusFromPython(const py::handle& value) {
  try {
    if (py::isinstance<NativeStatus>(value)) {
      return value.cast<const NativeStatus&>().value();
    }
    py::object ground_status = py::module_::import("a11.status").attr("Status");
    if (py::isinstance(value, ground_status)) {
      const int code = value.attr("code").cast<int>();
      const auto message = value.attr("message").cast<std::string>();
      py::object details_object = value.attr("details");
      auto details_json = py::module_::import("json")
                              .attr("dumps")(details_object)
                              .cast<std::string>();
      nlohmann::json details = nlohmann::json::parse(details_json);
      return MakeStatus(CanonicalStatusCode(code), message, details);
    }
    return value.cast<absl::Status>();
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  } catch (...) {
    return absl::InvalidArgumentError(
        "Converting a Python status raised an exception");
  }
}

py::object StatusToPython(const absl::Status& status) {
  py::gil_scoped_acquire acquire;
  return py::cast(NativeStatus(status));
}

absl::Status StatusFromPythonException(py::error_already_set& error) {
  try {
    py::object exception = error.value();
    py::object cancelled_error =
        py::module_::import("asyncio").attr("CancelledError");
    if (py::isinstance(exception, cancelled_error)) {
      error.restore();
      PyErr_Clear();
      return absl::CancelledError("Python awaitable was cancelled");
    }
    py::object status_exception =
        py::module_::import("a11.status").attr("StatusException");
    if (py::isinstance(exception, status_exception)) {
      absl::Status status = StatusFromPython(exception.attr("status"));
      // Consume the fetched exception without reporting it as unraisable: it
      // is an expected, recoverable status crossing the language boundary.
      error.restore();
      PyErr_Clear();
      return status;
    }
    const auto message = py::str(exception).cast<std::string>();
    error.restore();
    PyErr_Clear();
    return absl::UnknownError(message);
  } catch (const py::error_already_set&) {
    PyErr_Clear();
  } catch (...) {
    PyErr_Clear();
  }
  error.restore();
  return pybind11_abseil::compat::StatusFromPyExcGivenErrOccurred();
}

absl::StatusOr<absl::Time> TimeFromPython(const py::handle& value,
                                          bool none_is_infinite) {
  if (value.is_none()) {
    if (none_is_infinite) {
      return absl::InfiniteFuture();
    }
    return absl::InvalidArgumentError("time must not be None");
  }
  try {
    if (py::isinstance<NativeTime>(value)) {
      return value.cast<const NativeTime&>().value();
    }
    py::module_ timing = py::module_::import("a11.timing");
    if (py::isinstance(value, timing.attr("Time"))) {
      if (value.equal(timing.attr("infinite_future")())) {
        return absl::InfiniteFuture();
      }
      if (value.equal(timing.attr("infinite_past")())) {
        return absl::InfinitePast();
      }
      return absl::FromUnixNanos(
          value.attr("nanoseconds_since_epoch").cast<std::int64_t>());
    }
    return value.cast<absl::Time>();
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  } catch (...) {
    return absl::InvalidArgumentError("Invalid Python time value");
  }
}

py::object TimeToPython(absl::Time value) {
  py::gil_scoped_acquire acquire;
  return py::cast(NativeTime(value));
}

absl::StatusOr<absl::Duration> DurationFromPython(const py::handle& value,
                                                  bool none_is_infinite) {
  if (value.is_none()) {
    if (none_is_infinite) {
      return absl::InfiniteDuration();
    }
    return absl::InvalidArgumentError("duration must not be None");
  }
  try {
    if (py::isinstance<NativeDuration>(value)) {
      return value.cast<const NativeDuration&>().value();
    }
    py::module_ timing = py::module_::import("a11.timing");
    if (py::isinstance(value, timing.attr("Duration"))) {
      if (value.equal(timing.attr("infinite_duration")())) {
        return absl::InfiniteDuration();
      }
      if (value.equal(-timing.attr("infinite_duration")())) {
        return -absl::InfiniteDuration();
      }
      return absl::Nanoseconds(
          value.attr("nanoseconds_value").cast<std::int64_t>());
    }
    return value.cast<absl::Duration>();
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  } catch (...) {
    return absl::InvalidArgumentError("Invalid Python duration value");
  }
}

py::object DurationToPython(absl::Duration value) {
  py::gil_scoped_acquire acquire;
  return py::cast(NativeDuration(value));
}

absl::StatusOr<data::ByteMap> ByteMapFromPython(const py::handle& value,
                                                bool none_is_empty) {
  if (value.is_none()) {
    if (none_is_empty) {
      return data::ByteMap{};
    }
    return absl::InvalidArgumentError("mapping must not be None");
  }
  try {
    py::object items;
    if (py::isinstance<py::dict>(value)) {
      items = py::reinterpret_borrow<py::dict>(value).attr("items")();
    } else if (py::hasattr(value, "items")) {
      items = value.attr("items")();
    } else {
      return absl::InvalidArgumentError("expected a mapping of str to bytes");
    }
    data::ByteMap result;
    for (const py::handle raw_item : items) {
      const auto item = py::cast<py::tuple>(raw_item);
      if (item.size() != 2 || !py::isinstance<py::str>(item[0]) ||
          !py::isinstance<py::bytes>(item[1])) {
        return absl::InvalidArgumentError(
            "mapping keys must be str and values must be bytes");
      }
      result.emplace(item[0].cast<std::string>(), item[1].cast<std::string>());
    }
    return result;
  } catch (py::error_already_set& error) {
    return StatusFromPythonException(error);
  } catch (const std::exception& error) {
    return absl::InvalidArgumentError(error.what());
  }
}

PyByteMap ByteMapToPython(const data::ByteMap& value) {
  py::gil_scoped_acquire acquire;
  py::dict result;
  for (const auto& [key, bytes] : value) {
    result[py::str(key)] = py::bytes(bytes);
  }
  return result;
}

py::object StatusException(const absl::Status& status) {
  py::gil_scoped_acquire acquire;
  return py::module_::import("a11.status")
      .attr("StatusException")(StatusToPython(status));
}

[[noreturn]] void ThrowStatus(const absl::Status& status) {
  py::object exception = StatusException(status);
  PyErr_SetObject(reinterpret_cast<PyObject*>(Py_TYPE(exception.ptr())),
                  exception.ptr());
  throw py::error_already_set();
}

PythonReferences::PythonReferences(py::handle loop, py::handle future,
                                   py::handle completion)
    : loop_(loop.inc_ref().ptr()),
      future_(future.inc_ref().ptr()),
      completion_(completion.inc_ref().ptr()),
      // Recorded here rather than asked of the loop later: this runs on the
      // thread that is awaiting, which is the loop's thread by construction
      // (FutureToPythonConverted() got the loop from get_running_loop()).
      loop_thread_(PyThread_get_thread_ident()) {}

PythonReferences::~PythonReferences() {
  // Deferred; see DeferredPythonRefs. ClearWithGilHeld() remains for the
  // callers
  // that genuinely hold the GIL and want the references gone now.
  DeferredPythonRefs::Retire(std::exchange(loop_, nullptr));
  DeferredPythonRefs::Retire(std::exchange(future_, nullptr));
  DeferredPythonRefs::Retire(std::exchange(completion_, nullptr));
}

py::object PythonReferences::loop() const {
  return py::reinterpret_borrow<py::object>(loop_);
}

py::object PythonReferences::future() const {
  return py::reinterpret_borrow<py::object>(future_);
}

py::object PythonReferences::completion() const {
  return py::reinterpret_borrow<py::object>(completion_);
}

bool PythonReferences::OnLoopThread() const {
  return PyThread_get_thread_ident() == loop_thread_;
}

py::object GetRunningLoop() {
  return CachedAttr(&AsyncioCache().get_running_loop, "asyncio",
                    "get_running_loop")();
}

namespace future_internal {

py::object CreateNativeFutureFn() {
  return CachedAttr(&AsyncioCache().create_native_future, "a11._asyncio",
                    "_create_native_future");
}

py::object CompleteFutureFn() {
  return CachedAttr(&AsyncioCache().complete_future, "a11._asyncio",
                    "_complete_future");
}

py::object InvokeAsyncFn() {
  return CachedAttr(&AsyncioCache().invoke_async, "a11._asyncio",
                    "_invoke_async");
}

}  // namespace future_internal

void PythonReferences::ClearWithGilHeld() {
  Py_CLEAR(loop_);
  Py_CLEAR(future_);
  Py_CLEAR(completion_);
}

}  // namespace a11::python
