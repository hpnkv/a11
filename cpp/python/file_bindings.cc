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

#include <string>
#include <string_view>

#include <absl/status/status_macros.h>
#include <pybind11/pybind11.h>

#include "a11/io/atomic_file.h"
#include "a11/io/file.h"
#include "a11/io/read_all.h"
#include "python/bindings.h"
#include "python/interop.h"

namespace a11::python {
namespace {
absl::StatusOr<std::string> ReadPrivateFile(std::string_view path,
                                            size_t max_bytes) {
  ABSL_ASSIGN_OR_RETURN(auto file, io::File::Open(path));
  return io::ReadAll([&](std::span<char> bytes) { return file.Read(bytes); },
                     {.max_bytes = max_bytes});
}

absl::Status WriteAll(io::Sink* absl_nonnull sink, std::string_view bytes) {
  while (!bytes.empty()) {
    ABSL_ASSIGN_OR_RETURN(const size_t written, sink->Write(bytes));
    if (written == 0) {
      return absl::DataLossError("Private file write made no progress");
    }
    bytes.remove_prefix(written);
  }
  return absl::OkStatus();
}

absl::Status WritePrivateFile(std::string path, std::string_view bytes) {
  ABSL_ASSIGN_OR_RETURN(auto file,
                        io::AtomicFile::Create(std::move(path), 0600));
  ABSL_RETURN_IF_ERROR(WriteAll(file.get(), bytes));
  return file->Commit();
}

absl::StatusOr<bool> AppendPrivateFile(std::string_view path,
                                       std::string_view bytes,
                                       std::uint64_t max_bytes) {
  auto file = io::File::Open(path, io::OpenMode::kReadWrite);
  if (absl::IsNotFound(file.status())) {
    file = io::File::Open(path, io::OpenMode::kCreateExclusive, 0600);
    if (absl::IsAlreadyExists(file.status())) {
      file = io::File::Open(path, io::OpenMode::kReadWrite);
    }
  }
  ABSL_RETURN_IF_ERROR(file.status());
  ABSL_ASSIGN_OR_RETURN(const auto info, file->Stat());
  if (info.size > max_bytes || bytes.size() > max_bytes - info.size) {
    return false;
  }
  io::Offset offset = info.size;
  while (!bytes.empty()) {
    ABSL_ASSIGN_OR_RETURN(const size_t written, file->WriteAt(offset, bytes));
    if (written == 0) {
      return absl::DataLossError("Private file append made no progress");
    }
    offset += written;
    bytes.remove_prefix(written);
  }
  ABSL_RETURN_IF_ERROR(file->Close());
  return true;
}
}  // namespace

void BindFiles(pybind11::module_& module) {
  namespace py = pybind11;
  module.def(
      "_read_private_file",
      [](const std::string& path, size_t max_bytes) {
        absl::StatusOr<std::string> result;
        {
          py::gil_scoped_release release;
          result = ReadPrivateFile(path, max_bytes);
        }
        if (!result.ok()) {
          ThrowStatus(result.status());
        }
        return py::bytes(*result);
      },
      py::arg("path"), py::arg("max_bytes"),
      "Read bounded bytes without following a final symlink; share atomic "
      "replacement handles on Windows.");
  module.def(
      "_write_private_file",
      [](std::string path, const py::bytes& data) {
        const std::string bytes = data;
        absl::Status status;
        {
          py::gil_scoped_release release;
          status = WritePrivateFile(std::move(path), bytes);
        }
        if (!status.ok()) {
          ThrowStatus(status);
        }
      },
      py::arg("path"), py::arg("data"),
      "Atomically replace a file with creator-private bytes and durable "
      "commit.");
  module.def(
      "_append_private_file",
      [](const std::string& path, const py::bytes& data,
         std::uint64_t max_bytes) {
        const std::string bytes = data;
        absl::StatusOr<bool> result;
        {
          py::gil_scoped_release release;
          result = AppendPrivateFile(path, bytes, max_bytes);
        }
        if (!result.ok()) {
          ThrowStatus(result.status());
        }
        return *result;
      },
      py::arg("path"), py::arg("data"), py::arg("max_bytes"),
      "Append within a size limit; the caller serializes writers to this "
      "path.");
}
}  // namespace a11::python
