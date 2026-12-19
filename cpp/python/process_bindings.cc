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
#include <utility>
#include <vector>

#include <absl/status/status_macros.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "a11/concurrency/executor.h"
#include "a11/process/process.h"
#include "python/bindings.h"
#include "python/interop.h"

namespace a11::python {
void BindProcess(pybind11::module_& module) {
  namespace py = pybind11;
  using process::Process;
  py::class_<process::Exit>(module, "_ProcessExit")
      .def_readonly("code", &process::Exit::code)
      .def_readonly("signal", &process::Exit::signal);
  py::classh<Process>(module, "_Process")
      .def_static(
          "start",
          [](std::string program, std::vector<std::string> arguments,
             std::string cwd, bool merge_stderr) {
            process::Options options{.program = std::move(program),
                                     .arguments = std::move(arguments),
                                     .cwd = std::move(cwd),
                                     .environment = {},
                                     .clear_environment = false,
                                     .merge_stderr = merge_stderr,
                                     .working_directory = {}};
            auto future = WithoutGil([&] {
              return Submit<std::shared_ptr<Process>>(
                  [options = std::move(
                       options)]() -> absl::StatusOr<std::shared_ptr<Process>> {
                    ABSL_ASSIGN_OR_RETURN(auto child, Process::Start(options));
                    return std::shared_ptr<Process>(std::move(child));
                  });
            });
            return FutureToPython(std::move(future));
          },
          py::arg("program"), py::arg("arguments"), py::arg("cwd") = "",
          py::arg("merge_stderr") = false,
          "Acquire an owned process tree without blocking the Python loop.")
      .def_property_readonly("pid", &Process::pid,
                             "Native identifier of the owned child process.")
      .def(
          "read_stdout",
          [](const std::shared_ptr<Process>& self) {
            return FutureToPythonAs<py::bytes>(
                WithoutGil([&] { return self->ReadStdout(); }),
                [](const std::string& bytes) { return py::bytes(bytes); });
          },
          "Read the next stdout bytes; empty bytes mean EOF.")
      .def(
          "read_stderr",
          [](const std::shared_ptr<Process>& self) {
            return FutureToPythonAs<py::bytes>(
                WithoutGil([&] { return self->ReadStderr(); }),
                [](const std::string& bytes) { return py::bytes(bytes); });
          },
          "Read the next stderr bytes; empty bytes mean EOF.")
      .def(
          "write_stdin",
          [](const std::shared_ptr<Process>& self, const py::bytes& data) {
            std::string bytes = data;
            return FutureToPython(
                WithoutGil([&] { return self->WriteStdin(std::move(bytes)); }));
          },
          py::arg("data"), "Write bounded binary input with backpressure.")
      .def(
          "close_stdin",
          [](const std::shared_ptr<Process>& self) {
            return FutureToPython(
                WithoutGil([&] { return self->CloseStdin(); }));
          },
          "Close input after previously admitted writes complete.")
      .def(
          "wait",
          [](const std::shared_ptr<Process>& self) {
            return FutureToPython(WithoutGil([&] { return self->Wait(); }));
          },
          "Observe process exit and owned descendant cleanup.")
      .def(
          "signal",
          [](const std::shared_ptr<Process>& self, int number) {
            const auto status =
                WithoutGil([&] { return self->Signal(number); });
            if (!status.ok()) {
              ThrowStatus(status);
            }
          },
          py::arg("number"), "Signal the still-owned process tree.");
}
}  // namespace a11::python
