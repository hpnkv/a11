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

#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>

#include <absl/debugging/failure_signal_handler.h>
#include <absl/debugging/symbolize.h>
#include <absl/status/status.h>
#include <pybind11/pybind11.h>
#include <pybind11_abseil/status_casters.h>

#include "a11/concurrency/callback_scheduler.h"
#include "a11/data/types.h"
#include "a11/status.h"
#include "absl/log/globals.h"
#include "absl/log/initialize.h"
#include "python/bindings.h"
#include "python/casters.h"
#include "python/interop.h"
#include "thread/executor.h"

// Exact-build embedding hosts may compose additional bindings into this same
// module, sharing A11's runtime globals and pybind type registrations. The
// default build has no host dependency and no additional initialization.
#ifdef A11_PYTHON_HOST_BINDINGS_HEADER
#include A11_PYTHON_HOST_BINDINGS_HEADER
#endif

namespace py = pybind11;

namespace {

// Installs Abseil's failure signal handler so fatal signals (SIGSEGV, SIGABRT,
// ...) print a symbolized stack trace instead of a bare crash.
void InstallFailureSignalHandler() {
  if (std::getenv("A11_DISABLE_FAILURE_SIGNAL_HANDLER") != nullptr) {
    return;
  }
  std::string program;
  try {
    program = py::module_::import("sys").attr("executable").cast<std::string>();
  } catch (...) {
    program.clear();
  }
  absl::InitializeSymbolizer(program.c_str());
  absl::InstallFailureSignalHandler(absl::FailureSignalHandlerOptions{});
}

// Installs CPython's release and acquire operations around scheduler parks.
// See thread/executor.h's SchedulerParkGuard.
void InstallSchedulerParkGuard() {
  thread::SetSchedulerParkGuard(thread::SchedulerParkGuard{
      .release = []() -> void* {
        // Save only an active interpreter thread state.
        if (PyGILState_Check() == 0 || a11::python::InterpreterIsGoingAway()) {
          return nullptr;
        }
        return PyEval_SaveThread();
      },
      .acquire =
          [](void* held) {
            if (held != nullptr && !a11::python::InterpreterIsGoingAway()) {
              PyEval_RestoreThread(static_cast<PyThreadState*>(held));
            }
          },
  });
}

}  // namespace

PYBIND11_MODULE(_native, module) {
  InstallFailureSignalHandler();
  InstallSchedulerParkGuard();
  absl::InitializeLog();
  // Nothing is emitted until a11.logging resolves a level from the importing
  // process's logging configuration. FATAL still reaches stderr, since it
  // precedes process death and has nowhere else to go.
  absl::SetStderrThreshold(absl::LogSeverity::kFatal);
  py::google::ImportStatusModule();

  module.doc() = "Native C++ backend for A11";
  module.attr("__version__") = A11_VERSION;
  module.attr("EMPTY_WIRE_MESSAGE_SIZE") = a11::data::EmptyWireMessageSize();
  module.def("_callback_scheduler_defaults", [] {
    py::dict defaults;
    defaults["max_callbacks_per_turn"] =
        a11::internal::CallbackScheduler::kDefaultMaxCallbacksPerTurn;
    defaults["max_concurrent_turns"] =
        a11::internal::CallbackScheduler::kDefaultMaxConcurrentTurns;
    return defaults;
  });
  module.def(
      "_fast_coro_value",
      [](const a11::python::PyAnyObject& value)
          -> a11::python::PyAwaitable<a11::python::PyAnyObject> {
        return a11::python::PyAwaitable<a11::python::PyAnyObject>(
            a11::python::MakeFastCoroutineValue(value));
      },
      "Internal helper: wrap an already-ready value in a pooled C coroutine.",
      py::arg("value"));
  module.def(
      "_fast_coro_stop_async_iter",
      []() -> a11::python::PyAwaitable<py::none> {
        return a11::python::PyAwaitable<py::none>(
            a11::python::MakeFastCoroutineStopAsyncIteration());
      },
      "Internal helper: pooled C coroutine that raises StopAsyncIteration.");
  module.def(
      "_fast_coro_pending",
      [](const a11::python::PyAnyObject& future)
          -> a11::python::PyAwaitable<a11::python::PyAnyObject> {
        return a11::python::PyAwaitable<a11::python::PyAnyObject>(
            a11::python::MakeFastCoroutinePending(future));
      },
      "Internal helper: wrap a pending Future in a pooled C coroutine.",
      py::arg("future"));
  module.def(
      "_set_global_registry_builtin_only",
      [](bool builtin_only) {
        a11::python::SetGlobalRegistryBuiltinOnly(builtin_only);
      },
      "Internal helper: record whether the global SerializationRegistry uses "
      "built-in codecs only.",
      py::arg("builtin_only"));

  module.def("status_code_from_http", [](int code) {
    return static_cast<int>(a11::StatusCodeFromHttp(code));
  });
  module.def("status_code_to_http", [](int code) {
    return a11::StatusCodeToHttp(static_cast<absl::StatusCode>(code));
  });
  module.def("status_code_from_websocket", [](int code) {
    if (code < 0 ||
        code > static_cast<int>(std::numeric_limits<std::uint16_t>::max())) {
      return static_cast<int>(absl::StatusCode::kUnknown);
    }
    return static_cast<int>(
        a11::StatusCodeFromWebSocket(static_cast<std::uint16_t>(code)));
  });
  module.def("status_code_to_websocket", [](int code) {
    return a11::StatusCodeToWebSocket(static_cast<absl::StatusCode>(code));
  });

  a11::python::BindLogging(module);
  a11::python::BindFiles(module);
  a11::python::BindDebug(module);

  // Value types must be registered before any API uses them in a signature.
  a11::python::BindCore(module);
  a11::python::BindProcess(module);
  a11::python::BindLlmContext(module);
  a11::python::BindData(module);
#ifdef A11_BUILD_REDIS
  a11::python::BindRedis(module);
#endif
#ifdef A11_BUILD_AUDIO
  a11::python::BindAudio(module);
#endif

  // Net is registered first because store writers and later runtime classes
  // accept WireStream base pointers in their signatures.
  a11::python::BindNet(module);
  a11::python::BindHttp(module);
#ifdef A11_BUILD_WEBRTC
  a11::python::BindWebRtc(module);
#endif
  a11::python::BindStores(module);
  a11::python::BindSql(module);
  a11::python::BindNodes(module);
  // Session is registered before Action because Action accepts a Session in
  // its constructor. ActionRegistry is registered by BindActions below; all
  // conversions happen after module initialization has completed.
  a11::python::BindService(module);
  a11::python::BindActions(module);
  a11::python::BindObs(module);
  // Flow signatures refer to the registered action, node, and transport types.
  a11::python::BindFlow(module);
#ifdef A11_PYTHON_HOST_BINDINGS
  A11_PYTHON_HOST_BINDINGS(module);
#endif
}
