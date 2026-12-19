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

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <Python.h>
#include <absl/base/log_severity.h>
#include <absl/log/globals.h>
#include <absl/log/log.h>
#include <absl/log/log_entry.h>
#include <absl/log/log_sink.h>
#include <absl/log/log_sink_registry.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <pybind11/pybind11.h>

#include "a11/actions/log.h"
#include "a11/process/process.h"
#include "a11/process/terminal.h"
#include "python/bindings.h"
#include "python/interop.h"

namespace a11::python {
namespace {

namespace py = pybind11;

absl::LogSeverityAtLeast SeverityAtLeast(int value) {
  if (value <= static_cast<int>(absl::LogSeverity::kInfo)) {
    return absl::LogSeverityAtLeast::kInfo;
  }
  if (value == static_cast<int>(absl::LogSeverity::kWarning)) {
    return absl::LogSeverityAtLeast::kWarning;
  }
  if (value == static_cast<int>(absl::LogSeverity::kError)) {
    return absl::LogSeverityAtLeast::kError;
  }
  return absl::LogSeverityAtLeast::kFatal;
}

// Forwards each Abseil log entry to a Python callable, which turns it into a
// LogRecord on an ordinary `logging.Logger` (see a11/logging.py).
class PythonLogSink final : public absl::LogSink {
 public:
  explicit PythonLogSink(py::object callback)
      : callback_(std::move(callback)) {}

  // Called from whichever thread wrote the entry: libuv, a fiber worker, or the
  // interpreter itself.
  void Send(const absl::LogEntry& entry) override {
    if (entry.log_severity() == absl::LogSeverity::kFatal) {
      return;
    }
    if (InterpreterIsGoingAway()) {
      return;
    }
    const PyGILState_STATE gil = PyGILState_Ensure();
    try {
      callback_(static_cast<int>(entry.log_severity()), entry.verbosity(),
                std::string(entry.source_filename()), entry.source_line(),
                std::string(entry.text_message()),
                absl::ToDoubleSeconds(entry.timestamp() - absl::UnixEpoch()));
    } catch (const py::error_already_set&) {
      // A failure to log must never reach the code that was logging.
      PyErr_Clear();
    } catch (...) {
      PyErr_Clear();
    }
    PyGILState_Release(gil);
  }

 private:
  py::object callback_;
};

// The one installed sink, owned here so Python can swap or drop it. Guarded by
// the GIL: every mutation runs from a binding call.
std::unique_ptr<PythonLogSink>& InstalledSink() {
  static auto* sink = new std::unique_ptr<PythonLogSink>();
  return *sink;
}

// Keeps the Python reference outside the copyable std::function closure.
// ReportLog copies that closure on threads which need not hold the GIL.
class PythonActionLogCallback {
 public:
  explicit PythonActionLogCallback(const py::object& callback)
      : callback_(callback.inc_ref().ptr()) {}

  PythonActionLogCallback(const PythonActionLogCallback&) = delete;
  PythonActionLogCallback& operator=(const PythonActionLogCallback&) = delete;

  ~PythonActionLogCallback() {
    DeferredPythonRefs::Retire(std::exchange(callback_, nullptr));
  }

  void Call(const actions::LogRecord& record) const {
    if (InterpreterIsGoingAway()) {
      return;
    }
    const PyGILState_STATE gil = PyGILState_Ensure();
    try {
      auto callback = py::reinterpret_borrow<py::function>(callback_);
      callback(
          std::string(record.action_name), std::string(record.action_id),
          std::string(actions::LogLevelName(record.level)),
          std::string(record.channel), std::string(record.file),
          record.lineno.has_value() ? py::cast(*record.lineno) : py::none(),
          record.internal, std::string(record.mimetype),
          py::bytes(record.data.data(), record.data.size()),
          absl::ToDoubleSeconds(record.timestamp - absl::UnixEpoch()));
    } catch (const py::error_already_set&) {
      // A failure to log must never reach the code that was logging.
      PyErr_Clear();
    } catch (...) {
      PyErr_Clear();
    }
    PyGILState_Release(gil);
  }

 private:
  PyObject* callback_ = nullptr;
};

// Forwards each action log to a Python callable.
void SetActionLogSink(const py::object& callback) {
  if (callback.is_none()) {
    actions::SetActionLogSink(nullptr);
    return;
  }
  auto held = std::make_shared<PythonActionLogCallback>(callback);
  actions::SetActionLogSink(
      [held = std::move(held)](const actions::LogRecord& record) {
        held->Call(record);
      });
}

void SetLogSink(const py::object& callback) {
  std::unique_ptr<PythonLogSink>& installed = InstalledSink();
  if (installed != nullptr) {
    absl::RemoveLogSink(installed.get());
    installed.reset();
  }
  if (callback.is_none()) {
    return;
  }
  installed = std::make_unique<PythonLogSink>(callback);
  absl::AddLogSink(installed.get());
}

}  // namespace

void BindLogging(py::module_& module) {
  py::module_::import("atexit").attr("register")(py::cpp_function([] {
    {
      py::gil_scoped_release release;
      process::Process::ShutdownRuntime();
      process::Terminal::ShutdownRuntime();
    }
    DeferredPythonRefs::Drain();
  }));
  module.def(
      "release_deferred_python_refs", [] { DeferredPythonRefs::Drain(); },
      "Release Python references that native destructors queued instead of "
      "dropping.\n\n"
      "A native destructor may run on a worker thread, where acquiring the GIL "
      "races interpreter finalization and gets the thread killed with "
      "pthread_exit -- which then unwinds through frames compiled "
      "-fno-exceptions and aborts the process. Such references are queued "
      "instead. This drains the queue, and is safe only because the caller "
      "holds the GIL by virtue of being called from Python. Registered with "
      "atexit by a11/__init__.py; calling it by hand is harmless.");

  module.def(
      "deferred_python_refs_pending",
      [] { return DeferredPythonRefs::PendingCount(); },
      "How many Python references native destructors have queued and not yet "
      "released.");

  module.def(
      "deferred_python_refs_high_water",
      [] { return DeferredPythonRefs::HighWaterCount(); },
      "The most references ever queued at once.\n\n"
      "This is the number that says whether the deferred queue is a small "
      "buffer or a leak: every Python invocation drains it, and a destructor "
      "running on a thread that already holds the GIL never queues at all, so "
      "it should stay small however many sessions churn through the process.");

  module.def(
      "set_min_log_level",
      [](int severity) { absl::SetMinLogLevel(SeverityAtLeast(severity)); },
      py::arg("severity"),
      "Drop native log entries below this absl severity (0=INFO, 1=WARNING, "
      "2=ERROR, 3=FATAL) before they are formatted.");

  module.def(
      "set_stderr_threshold",
      [](int severity) { absl::SetStderrThreshold(SeverityAtLeast(severity)); },
      py::arg("severity"),
      "Write native log entries at or above this absl severity straight to "
      "stderr, bypassing any installed sink.");

  module.def(
      "set_vlog_level", [](int level) { absl::SetGlobalVLogLevel(level); },
      py::arg("level"),
      "Emit VLOG(n) entries for n at or below this level. 0 disables them.");

  module.def(
      "emit_log",
      [](int severity, std::string_view message, int verbosity) {
        absl::LogSeverity level = absl::LogSeverity::kInfo;
        if (severity == static_cast<int>(absl::LogSeverity::kWarning)) {
          level = absl::LogSeverity::kWarning;
        } else if (severity >= static_cast<int>(absl::LogSeverity::kError)) {
          level = absl::LogSeverity::kError;
        }
        LOG(LEVEL(level)).WithVerbosity(verbosity) << message;
      },
      py::arg("severity"), py::arg("message"), py::arg("verbosity") = -1,
      "Write one entry to the native log, so an application can check that "
      "its logging configuration reaches the C++ runtime. FATAL is not "
      "available here.");

  module.def(
      "set_log_sink", &SetLogSink, py::arg("callback"),
      "Route native log entries to `callback(severity, verbosity, filename, "
      "line, message, unix_seconds)`, replacing any previously installed "
      "sink. None removes the sink. FATAL entries are never routed; Abseil "
      "writes those to stderr with a backtrace.");

  module.def(
      "set_action_log_sink", &SetActionLogSink, py::arg("callback"),
      "Route what actions log to `callback(action_name, action_id, level, "
      "channel, file, lineno, internal, mimetype, data, unix_seconds)`, "
      "replacing the default, which reports each one through the native log. "
      "None restores that default.\n\n"
      "One slot rather than one consumer per language: the native default "
      "already reaches Python through set_log_sink, so a Python sink installed "
      "*beside* it would report every line twice.");
}

}  // namespace a11::python
