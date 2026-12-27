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

#include "sdk/flow/actions/flow_actions.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include "a11/actions/registry.h"
#include "a11/internal/environment.h"
#include "sdk/flow/actions/fs_actions.h"
#include "sdk/flow/actions/paths.h"
#include "sdk/flow/actions/policy.h"
#include "sdk/flow/actions/process_actions.h"
#include "sdk/flow/actions/system_actions.h"
#include "sdk/flow/actions/time_actions.h"

namespace a11::sdk::flow {
namespace {

namespace fs = std::filesystem;

/// Default maximum file read size: 256 MiB.
constexpr std::uint64_t kDefaultMaxReadBytes = 256 * 1024 * 1024;
/// Default maximum directory listing size: one million entries.
constexpr std::uint64_t kDefaultMaxEntries = 1000000;

/** Existing platform scratch locations a confined child may write. */
std::vector<std::string> DefaultProcessWriteRoots() {
  std::vector<std::string> roots;
#if defined(__linux__)
  fs::path home;
  if (const auto value = a11::internal::EnvironmentValue("HOME");
      value && !value->empty()) {
    const auto native = internal::PathFromUtf8(*value);
    std::error_code error;
    if (native.ok()) {
      home = fs::weakly_canonical(*native, error);
    }
    if (error) {
      home.clear();
    }
  }
  const auto add = [&roots, &home](const char* raw) {
#else
  const auto add = [&roots](const char* raw) {
#endif
    if (raw == nullptr || *raw == '\0') {
      return;
    }
    std::error_code error;
    const auto native = internal::PathFromUtf8(raw);
    if (!native.ok()) {
      return;
    }
    const fs::path absolute = fs::absolute(*native, error).lexically_normal();
    if (error || !fs::is_directory(absolute, error) || error) {
      return;
    }
    const fs::path canonical = fs::canonical(absolute, error);
#if defined(__linux__)
    if (!home.empty()) {
      if (error) {
        return;
      }
      const fs::path relative = home.lexically_relative(canonical);
      // Landlock grants are additive. A scratch ancestor of HOME would also
      // grant access to credentials beneath it, independently of the workspace.
      if (!relative.empty() && *relative.begin() != "..") {
        return;
      }
    }
#endif
    roots.push_back(internal::PathUtf8(absolute));
    if (!error) {
      roots.push_back(internal::PathUtf8(canonical));
    }
  };
  std::error_code error;
  const fs::path temporary = fs::temp_directory_path(error);
  if (!error) {
    const std::string temporary_string = internal::PathUtf8(temporary);
    add(temporary_string.c_str());
  }
  for (const char* name : {"TMPDIR", "TMP", "TEMP", "XDG_RUNTIME_DIR"}) {
    const auto value = a11::internal::EnvironmentValue(name);
    if (value) {
      add(value->c_str());
    }
  }
#if !defined(_WIN32)
  add("/tmp");
  add("/var/tmp");
#endif
  std::sort(roots.begin(), roots.end());
  roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
  return roots;
}

}  // namespace

CapabilitiesBuilder ReadOnlyCapabilities(std::vector<std::string> roots) {
  auto capabilities = std::make_shared<Capabilities>();
  capabilities->filesystem.roots = std::move(roots);
  capabilities->filesystem.writable = false;
  capabilities->filesystem.follow_symlinks = false;
  capabilities->filesystem.max_read_bytes = kDefaultMaxReadBytes;
  capabilities->filesystem.max_entries = kDefaultMaxEntries;
  capabilities->process.write_roots = DefaultProcessWriteRoots();
#if defined(_WIN32)
  if (const auto git = a11::internal::EnvironmentValue("A11_GIT_ROOT");
      git && !git->empty()) {
    const auto native = internal::PathFromUtf8(*git);
    std::error_code error;
    if (native.ok() && fs::is_directory(*native, error) && !error) {
      capabilities->process.read_roots.push_back(*git);
    }
  }
#endif
  return capabilities;
}

CapabilitiesBuilder WorkspaceCapabilities(std::vector<std::string> roots) {
  CapabilitiesBuilder capabilities = ReadOnlyCapabilities(std::move(roots));
  capabilities->filesystem.writable = true;
  return capabilities;
}

CapabilitiesBuilder SystemCapabilities() {
  auto capabilities = std::make_shared<Capabilities>();
  capabilities->filesystem.unrestricted = true;
  capabilities->filesystem.writable = true;
  capabilities->filesystem.follow_symlinks = true;
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
  capabilities->process.enabled = false;
  capabilities->process.any_program = false;
#else
  capabilities->process.enabled = true;
  capabilities->process.any_program = true;
#endif
  capabilities->process.inherit_environment = true;
  capabilities->network.enabled = true;
  capabilities->network.may_listen = true;
  capabilities->network.any_host = true;
  // Continue to refuse this case. "I trust this flow" and "this flow may read
  // my instance credentials" are different claims, and a host that means the
  // second one can say so in one more line.
  capabilities->network.allow_loopback = false;
  capabilities->network.allow_private = false;
  capabilities->network.allow_link_local = false;
  capabilities->environment.any_name = true;
  return capabilities;
}

absl::Status RegisterUnprivilegedFlowActions(
    actions::ActionRegistry& registry) {
  ABSL_RETURN_IF_ERROR(RegisterTimeActions(registry));
  return RegisterRandomActions(registry);
}

absl::Status RegisterFlowActions(actions::ActionRegistry& registry,
                                 const CapabilitiesPtr& capabilities) {
  if (capabilities == nullptr) {
    return absl::InvalidArgumentError(
        "a policy is required; see ReadOnlyCapabilities and its neighbours");
  }
  const FilesystemPolicy& filesystem = capabilities->filesystem;
  if (filesystem.writable && filesystem.roots.empty() &&
      !filesystem.unrestricted) {
    // Report contradictory policies at registration.
    return absl::InvalidArgumentError(
        "a writable filesystem policy with no roots allows nothing; set roots, "
        "or set unrestricted if the whole filesystem was meant");
  }

  ABSL_RETURN_IF_ERROR(RegisterUnprivilegedFlowActions(registry));

  const bool may_read = filesystem.unrestricted || !filesystem.roots.empty();
  if (may_read) {
    ABSL_RETURN_IF_ERROR(RegisterFilesystemReadActions(registry, capabilities));
  }
  if (may_read && filesystem.writable) {
    ABSL_RETURN_IF_ERROR(
        RegisterFilesystemWriteActions(registry, capabilities));
  }
  if (capabilities->process.enabled) {
    ABSL_RETURN_IF_ERROR(RegisterProcessActions(registry, capabilities));
  }
  if (capabilities->environment.any_name ||
      !capabilities->environment.names.empty()) {
    ABSL_RETURN_IF_ERROR(RegisterEnvironmentActions(registry, capabilities));
  }
  // Standard streams are unavailable here: a gateway has no source or sink
  // useful on its standard input, and a flow reading it there would wait
  // forever on a stream nobody is writing.
  return absl::OkStatus();
}

}  // namespace a11::sdk::flow
