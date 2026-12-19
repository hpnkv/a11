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

#include "sdk/flow/actions/sandbox_windows.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/strings/cord.h>
#include <absl/strings/match.h>
#include <nlohmann/json.hpp>

#include "a11/internal/environment.h"
#include "a11/internal/windows_error.h"
#include "a11/io/internal/windows_path.h"
#include "a11/json_codec.h"
#include "a11/process/internal/windows_restriction.h"
#include "sdk/flow/actions/paths.h"

namespace a11::sdk::flow::internal {
namespace {
// Private C ABI of the pinned MXC static library and its external-launch patch.
struct MxcError {
  char* absl_nullable message = nullptr;
  char* absl_nullable operation = nullptr;
  char* absl_nullable native_code = nullptr;
  char* absl_nullable remediation = nullptr;
  char* absl_nullable details = nullptr;
};

extern "C" {
char* absl_nullable mxc_platform_support_json();
void mxc_string_free(char* absl_nullable value);
void mxc_error_detail_free(MxcError* absl_nonnull error);
int mxc_a11_security_environment_create(
    const char* absl_nonnull request, void* absl_nullable* absl_nonnull owner,
    void* absl_nullable* absl_nonnull native, MxcError* absl_nonnull error);
void mxc_a11_security_environment_free(void* absl_nullable owner);
}

absl::StatusOr<std::string> AbsolutePath(std::string_view path) {
  ABSL_ASSIGN_OR_RETURN(auto native, PathFromUtf8(path));
  std::error_code error;
  auto absolute = std::filesystem::weakly_canonical(native, error);
  if (error) {
    return a11::internal::WindowsError("Resolve sandbox grant", error.value());
  }
  return PathUtf8(absolute);
}
}  // namespace

SandboxAvailability ProbeWindowsSandbox() {
  SandboxAvailability found;
  std::unique_ptr<char, decltype(&mxc_string_free)> raw(
      mxc_platform_support_json(), &mxc_string_free);
  if (!raw) {
    found.why_not = "MXC host capability probe failed";
    return found;
  }
  const auto result = ParseJson(raw.get(), "MXC platform support");
  if (!result.ok() || !result->is_object()) {
    found.why_not = "MXC returned an invalid host capability report";
    return found;
  }
  const auto methods = result->find("availableMethods");
  if (methods != result->end() && methods->is_array()) {
    for (const auto& method : *methods) {
      if (method.is_string() && method == "processcontainer") {
        found.kind = SandboxKind::kProcessContainer;
        found.confines_reads = true;
        found.confines_writes = true;
        found.confines_network = true;
        return found;
      }
    }
  }
  const auto reason = result->find("reason");
  found.why_not = reason != result->end() && reason->is_string()
                      ? reason->get<std::string>()
                      : "Windows ProcessContainer is unavailable on this host";
  return found;
}

absl::StatusOr<std::shared_ptr<const process::LaunchRestriction>>
PrepareWindowsSandbox(const Capabilities& capabilities,
                      std::string_view program) {
  std::vector<std::string> reads;
  std::vector<std::string> writes;
  std::vector<std::string> denied;
  for (const auto& root : capabilities.filesystem.roots) {
    ABSL_ASSIGN_OR_RETURN(auto absolute, AbsolutePath(root));
    (capabilities.filesystem.writable ? writes : reads)
        .push_back(std::move(absolute));
  }
  for (const auto& root : capabilities.process.read_roots) {
    ABSL_ASSIGN_OR_RETURN(auto absolute, AbsolutePath(root));
    reads.push_back(std::move(absolute));
  }
  for (const auto& root : capabilities.process.write_roots) {
    ABSL_ASSIGN_OR_RETURN(auto absolute, AbsolutePath(root));
    writes.push_back(std::move(absolute));
  }
  const auto system_root = a11::internal::EnvironmentValue("SystemRoot");
  if (!system_root || system_root->empty()) {
    return absl::FailedPreconditionError(
        "Windows has no SystemRoot runtime path");
  }
  reads.push_back(*system_root);
  // Installed native toolchains play the same role as /usr on POSIX hosts.
  // User profiles remain outside these grants.
  for (const char* name : {"ProgramFiles", "ProgramFiles(x86)", "ProgramW6432",
                           "ProgramFiles(Arm)"}) {
    const auto directory = a11::internal::EnvironmentValue(name);
    if (directory && !directory->empty()) {
      ABSL_ASSIGN_OR_RETURN(auto native, PathFromUtf8(*directory));
      std::error_code error;
      if (std::filesystem::is_directory(native, error) && !error) {
        ABSL_ASSIGN_OR_RETURN(auto absolute, AbsolutePath(*directory));
        reads.push_back(std::move(absolute));
      }
    }
  }
  ABSL_ASSIGN_OR_RETURN(auto native_program, PathFromUtf8(program));
  if (native_program.is_absolute()) {
    ABSL_ASSIGN_OR_RETURN(auto absolute, AbsolutePath(program));
    reads.push_back(std::move(absolute));
  }
  const DWORD required = GetLogicalDriveStringsW(0, nullptr);
  if (required == 0) {
    return a11::internal::WindowsError("Enumerate sandbox volume boundaries");
  }
  std::wstring volumes(required, L'\0');
  const DWORD written = GetLogicalDriveStringsW(required, volumes.data());
  if (written == 0 || written >= required) {
    return absl::UnavailableError(
        "Sandbox volume boundaries changed during preparation");
  }
  for (size_t offset = 0; offset < written;) {
    const std::wstring_view volume(volumes.c_str() + offset);
    offset += volume.size() + 1;
    a11::internal::ScopedWindowsErrorMode errors;
    if (!errors.valid()) {
      return a11::internal::WindowsError("Set volume-query error mode");
    }
    if (!GetVolumeInformationW(volume.data(), nullptr, 0, nullptr, nullptr,
                               nullptr, nullptr, 0)) {
      const DWORD reason = GetLastError();
      if (reason == ERROR_NOT_READY || reason == ERROR_NO_MEDIA_IN_DRIVE ||
          reason == ERROR_INVALID_DRIVE ||
          reason == ERROR_DEVICE_NOT_CONNECTED) {
        continue;
      }
      return a11::internal::WindowsError("Inspect sandbox volume", reason);
    }
    ABSL_ASSIGN_OR_RETURN(auto utf8, io::internal::FromWindowsPath(volume));
    const auto whole_volume = [&utf8](const std::string& root) {
      return absl::EqualsIgnoreCase(root, utf8);
    };
    if (!std::any_of(reads.begin(), reads.end(), whole_volume) &&
        !std::any_of(writes.begin(), writes.end(), whole_volume)) {
      denied.push_back(std::move(utf8));
    }
  }
  const char* network = capabilities.network.enabled ? "allow" : "deny";
  const nlohmann::json request = {
      {"version", "1.0.0"},
      {"containment", "processcontainer"},
      // A11's process policy confines files and networking. It does not deny
      // host GUI syscalls; MXC's default Win32k prohibition also prevents normal
      // MSYS and native toolchain DLLs from initializing.
      {"ui", {{"disable", false}}},
      {"process", {{"commandLine", program}}},
      {"filesystem",
       {{"readonlyPaths", reads},
        {"readwritePaths", writes},
        {"deniedPaths", denied}}},
      {"network",
       {{"egress", {{"default", network}}},
        {"ingress", {{"default", network}, {"hostLoopback", network}}}}}};
  ABSL_ASSIGN_OR_RETURN(const auto encoded,
                        DumpJson(request, "Windows process sandbox policy"));
  void* owner = nullptr;
  void* native = nullptr;
  MxcError error;
  const int result = mxc_a11_security_environment_create(
      encoded.c_str(), &owner, &native, &error);
  std::shared_ptr<void> retained(owner, &mxc_a11_security_environment_free);
  if (result != 0 || owner == nullptr || native == nullptr) {
    absl::Status status = absl::FailedPreconditionError(
        error.message != nullptr
            ? error.message
            : "Create process security environment failed");
    if (error.details != nullptr) {
      status.SetPayload("a11.windows.mxc", absl::Cord(error.details));
    }
    mxc_error_detail_free(&error);
    return status;
  }
  mxc_error_detail_free(&error);
  return std::make_shared<const process::LaunchRestriction>(
      native, std::move(retained));
}
}  // namespace a11::sdk::flow::internal
