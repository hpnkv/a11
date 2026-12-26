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

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

#include <absl/log/log.h>
#include <absl/status/status_macros.h>
#include <absl/time/clock.h>
#include <gtest/gtest.h>

#include "a11/process/process.h"
#include "sdk/flow/actions/paths.h"
#include "sdk/flow/actions/sandbox.h"
#include "tests/temp_dir.h"
#include "thread/introspect.h"
#if defined(_WIN32)
#include <winsock2.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#endif
#if defined(_WIN32)
#include <versionhelpers.h>

#include "a11/internal/environment.h"
#include "a11/io/internal/windows_path.h"
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace a11::sdk::flow {
namespace {
std::string child_program;

class Listener {
 public:
  Listener() {
#if defined(_WIN32)
    WSADATA data{};
    initialized_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    if (!initialized_) {
      return;
    }
#endif
    socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  }

  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;

  ~Listener() {
#if defined(_WIN32)
    if (socket_ != INVALID_SOCKET) {
      closesocket(socket_);
    }
    if (initialized_) {
      WSACleanup();
    }
#else
    if (socket_ >= 0) {
      close(socket_);
    }
#endif
  }

  absl::StatusOr<unsigned short> Start() {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(socket_, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0 ||
        listen(socket_, 4) != 0) {
      return absl::UnavailableError("Bind sandbox network-test listener");
    }
#if defined(_WIN32)
    int size = sizeof(address);
#else
    socklen_t size = sizeof(address);
#endif
    if (getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &size) !=
        0) {
      return absl::UnavailableError("Query sandbox network-test listener");
    }
    return ntohs(address.sin_port);
  }

 private:
#if defined(_WIN32)
  SOCKET socket_ = INVALID_SOCKET;
  bool initialized_ = false;
#else
  int socket_ = -1;
#endif
};

struct ProbeResult {
  process::Exit exit;
  std::string output;
};

absl::StatusOr<std::unique_ptr<process::Process>> StartProbe(
    const Capabilities& capabilities, std::string mode,
    const std::filesystem::path& path, std::string_view program = child_program,
    bool clear_environment = false) {
  ABSL_ASSIGN_OR_RETURN(auto sandbox, Sandbox::Prepare(capabilities, program));
  process::ChildSetup setup;
  setup.restriction = sandbox->restriction();
  if (sandbox->kind() == SandboxKind::kLandlock) {
    setup.context = sandbox.get();
    setup.apply = [](const void* context) {
      return static_cast<const Sandbox*>(context)->Apply();
    };
  }
  const std::vector<std::string> arguments{std::move(mode),
                                           internal::PathUtf8(path)};
  return process::Process::CreateUnique(
      process::Options{.program = sandbox->WrapProgram(program),
                       .arguments = sandbox->WrapCommand(program, arguments),
                       .cwd = capabilities.filesystem.current_directory,
                       .clear_environment = clear_environment},
      setup);
}

absl::StatusOr<ProbeResult> RunProbe(const Capabilities& capabilities,
                                     std::string mode,
                                     const std::filesystem::path& path,
                                     bool clear_environment = false) {
  ABSL_ASSIGN_OR_RETURN(
      auto child, StartProbe(capabilities, std::move(mode), path, child_program,
                             clear_environment));
  const auto deadline = absl::Now() + absl::Seconds(10);
  ABSL_RETURN_IF_ERROR(child->CloseStdin().Await(deadline).status());
  auto finished = child->Wait().Await(deadline);
  if (!finished.ok()) {
    LOG(ERROR) << thread::FormatFiberReport();
    return finished.status();
  }
  const auto exit = *finished;
  std::string output;
  for (;;) {
    ABSL_ASSIGN_OR_RETURN(auto piece, child->ReadStdout().Await(deadline));
    if (piece.empty()) {
      break;
    }
    output.append(piece);
    if (output.size() > 1024) {
      return absl::ResourceExhaustedError(
          "Sandbox probe output exceeded its bound");
    }
  }
  return ProbeResult{.exit = exit, .output = std::move(output)};
}

#if defined(_WIN32)
bool WindowsServerLacksSandbox() {
  return IsWindowsServer() && Availability().kind == SandboxKind::kNone;
}

TEST(SandboxProcessTest, PreservesOrdinaryWindowsRuntimeInitialization) {
  testing::TempDir temporary("a11-native-runtime-contract");
  Capabilities capabilities;
  capabilities.filesystem.roots = {temporary.string()};
  capabilities.filesystem.current_directory = temporary.string();
  capabilities.process.sandbox = SandboxRequest::kRequired;
  if (WindowsServerLacksSandbox()) {
    EXPECT_FALSE(Sandbox::Prepare(capabilities, child_program).ok());
    GTEST_SKIP() << Availability().why_not;
  }
  const auto probe = RunProbe(capabilities, "win32k-runtime", temporary.path());
  ASSERT_TRUE(probe.ok()) << probe.status();
  EXPECT_EQ(probe->exit.code, 0);
}

TEST(SandboxProcessTest, ClearedEnvironmentDoesNotInheritCallerValues) {
  testing::TempDir temporary("a11-native-cleared-environment");
  Capabilities capabilities;
  capabilities.filesystem.roots = {temporary.string()};
  capabilities.filesystem.current_directory = temporary.string();
  capabilities.process.sandbox = SandboxRequest::kRequired;
  if (WindowsServerLacksSandbox()) {
    EXPECT_FALSE(Sandbox::Prepare(capabilities, child_program).ok());
    GTEST_SKIP() << Availability().why_not;
  }
  for (const auto* name : {"SystemRoot", "LOCALAPPDATA", "PATH"}) {
    const auto probe = RunProbe(capabilities, "environment", name, true);
    ASSERT_TRUE(probe.ok()) << probe.status();
    EXPECT_EQ(probe->exit.code, 0);
    if (std::string_view(name) == "LOCALAPPDATA") {
      // PSEC can replace this empty input with its own container-local path.
      const auto inherited = a11::internal::EnvironmentValue(name);
      if (inherited && !inherited->empty()) {
        EXPECT_NE(probe->output, *inherited);
      }
    } else {
      EXPECT_TRUE(probe->output.empty()) << name;
    }
  }
}
#endif

#if defined(__linux__)
TEST(SandboxProcessTest, ReadOnlyWorkspaceCanWriteToTheNullDevice) {
  testing::TempDir temporary("a11-null-device-contract");
  Capabilities capabilities;
  capabilities.filesystem.roots = {temporary.string()};
  capabilities.filesystem.current_directory = temporary.string();
  capabilities.process.sandbox = SandboxRequest::kRequired;
  const auto probe = RunProbe(capabilities, "write-file", "/dev/null");
  ASSERT_TRUE(probe.ok()) << probe.status();
  EXPECT_EQ(probe->exit.code, 0);
}
#endif

class SandboxCancellationTest : public ::testing::TestWithParam<const char*> {};

TEST_P(SandboxCancellationTest, CancelsRunningProcessAndClosesItsPipes) {
  testing::TempDir temporary("a11-sandbox-cancellation");
  // Keep the complete fixture process tree inside its granted workspace.
  const auto source = internal::PathFromUtf8(child_program);
  ASSERT_TRUE(source.ok()) << source.status();
  const auto relocated = temporary.path() / source->filename();
  std::error_code error;
  ASSERT_TRUE(std::filesystem::copy_file(*source, relocated, error));
  ASSERT_FALSE(error) << error.message();
  const auto program = internal::PathUtf8(relocated);
  Capabilities capabilities;
  capabilities.filesystem.roots = {temporary.string()};
  capabilities.filesystem.current_directory = temporary.string();
  capabilities.process.sandbox = SandboxRequest::kRequired;
  capabilities.process.enabled = true;
  capabilities.process.any_program = true;
  if (Availability().kind == SandboxKind::kNone) {
    ASSERT_FALSE(
        StartProbe(capabilities, GetParam(), temporary.path(), program).ok());
    return;
  }
  auto started =
      StartProbe(capabilities, GetParam(), temporary.path(), program);
  ASSERT_TRUE(started.ok()) << started.status();
  auto child = std::move(*started);
  const auto deadline = absl::Now() + absl::Seconds(5);
  auto ready = child->ReadStdout().Await(deadline);
  ASSERT_TRUE(ready.ok()) << ready.status() << '\n'
                          << thread::FormatFiberReport();
  if (ready->empty()) {
    auto exit = child->Wait().Await(deadline);
    auto error = child->ReadStderr().Await(deadline);
    FAIL() << "Confined fixture exited before readiness: "
           << (exit.ok() ? std::to_string(exit->code)
                         : std::string(exit.status().message()))
           << "; stderr: " << error.value_or("unavailable");
  }
  auto errors = child->ReadStderr();  // Keep a silent stream read pending.
  auto exited = child->Wait();
  const auto signalled = child->Signal(9);
  ASSERT_TRUE(signalled.ok()) << signalled;
  auto result = exited.Await(deadline);
  ASSERT_TRUE(result.ok()) << result.status() << '\n'
                           << thread::FormatFiberReport();
  EXPECT_EQ(result->signal, 9);
  size_t trailing_bytes = 0;
  for (;;) {
    auto piece = child->ReadStdout().Await(deadline);
    ASSERT_TRUE(piece.ok()) << piece.status();
    if (piece->empty()) {
      break;
    }
    trailing_bytes += piece->size();
    ASSERT_LE(trailing_bytes, 5 * 1024 * 1024);
  }
  EXPECT_EQ(errors.Await(deadline).value_or("not closed"), "");
}

INSTANTIATE_TEST_SUITE_P(NativeProducers, SandboxCancellationTest,
                         ::testing::Values("noisy-stdout", "tree-wait"));

TEST(SandboxProcessTest,
     NativeProcessEnforcesWorkspaceRightsAndReadConfinement) {
#if defined(_WIN32)
  if (WindowsServerLacksSandbox()) {
    Capabilities capabilities;
    capabilities.process.sandbox = SandboxRequest::kRequired;
    EXPECT_FALSE(Sandbox::Prepare(capabilities, child_program).ok());
    GTEST_SKIP() << Availability().why_not;
  }
  ASSERT_EQ(Availability().kind, SandboxKind::kProcessContainer)
      << Availability().why_not;
#endif
  testing::TempDir temporary("a11-sandbox-contract");
  const auto root = std::filesystem::canonical(temporary.path());
  const auto workspace = root / "workspace";
  ASSERT_TRUE(std::filesystem::create_directory(workspace));
  const auto inside = workspace / "inside.txt";
  const auto outside = root / "outside.txt";
  std::ofstream(inside, std::ios::binary) << "inside";
  std::ofstream(outside, std::ios::binary) << "outside";
  Capabilities capabilities;
  capabilities.filesystem.roots = {internal::PathUtf8(workspace)};
  capabilities.filesystem.current_directory = internal::PathUtf8(workspace);
  capabilities.process.sandbox = SandboxRequest::kRequired;
  capabilities.process.enabled = true;
  capabilities.process.any_program = true;
  if (Availability().kind == SandboxKind::kNone) {
    EXPECT_FALSE(Sandbox::Prepare(capabilities, child_program).ok());
    return;
  }
  for (const bool writable : {false, true}) {
    capabilities.filesystem.writable = writable;
    const auto read = RunProbe(capabilities, "read-file", inside);
    ASSERT_TRUE(read.ok()) << read.status();
    EXPECT_EQ(read->exit.code, 0);
    EXPECT_EQ(read->output, "inside");
    const auto write = RunProbe(capabilities, "write-file", inside);
    ASSERT_TRUE(write.ok()) << write.status();
    EXPECT_EQ(write->exit.code, writable ? 0 : 13);
    const auto after_write = RunProbe(capabilities, "read-file", inside);
    ASSERT_TRUE(after_write.ok()) << after_write.status();
    EXPECT_EQ(after_write->output, writable ? "written" : "inside");
    const auto escaped_write = RunProbe(capabilities, "write-file", outside);
    ASSERT_TRUE(escaped_write.ok()) << escaped_write.status();
    EXPECT_EQ(escaped_write->exit.code, 13);
    if (Availability().confines_reads) {
      const auto escaped_read = RunProbe(capabilities, "read-file", outside);
      ASSERT_TRUE(escaped_read.ok()) << escaped_read.status();
      EXPECT_EQ(escaped_read->exit.code, 13);
    }
  }
  std::ifstream preserved(outside, std::ios::binary);
  EXPECT_EQ(std::string((std::istreambuf_iterator<char>(preserved)), {}),
            "outside");
}

TEST(SandboxProcessTest, NativeProcessEnforcesNetworkDenialAndPermission) {
#if defined(_WIN32)
  if (WindowsServerLacksSandbox()) {
    Capabilities capabilities;
    capabilities.process.sandbox = SandboxRequest::kRequired;
    EXPECT_FALSE(Sandbox::Prepare(capabilities, child_program).ok());
    GTEST_SKIP() << Availability().why_not;
  }
  ASSERT_TRUE(Availability().confines_network) << Availability().why_not;
#endif
  if (!Availability().confines_network) {
    return;
  }
  testing::TempDir temporary("a11-sandbox-network");
  const auto workspace = std::filesystem::canonical(temporary.path());
  Capabilities capabilities;
  capabilities.filesystem.roots = {internal::PathUtf8(workspace)};
  capabilities.filesystem.current_directory = internal::PathUtf8(workspace);
  capabilities.process.sandbox = SandboxRequest::kRequired;
  capabilities.process.enabled = true;
  capabilities.process.any_program = true;
  Listener listener;
  const auto port = listener.Start();
  ASSERT_TRUE(port.ok()) << port.status();
  for (const bool enabled : {false, true}) {
    SCOPED_TRACE(enabled ? "network allowed" : "network denied");
    capabilities.network.enabled = enabled;
    const auto probe =
        RunProbe(capabilities, "connect-loopback", std::to_string(*port));
    ASSERT_TRUE(probe.ok()) << probe.status();
    EXPECT_EQ(probe->exit.code, enabled ? 0 : 13);
  }
}
}  // namespace
}  // namespace a11::sdk::flow

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  if (argc != 2) {
    return 2;
  }
  const auto path = a11::io::internal::FromWindowsPath(argv[1]);
  if (!path.ok()) {
    return 2;
  }
  a11::sdk::flow::child_program = *path;
  return RUN_ALL_TESTS();
}
#else
int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  if (argc != 2) {
    return 2;
  }
  a11::sdk::flow::child_program = argv[1];
  return RUN_ALL_TESTS();
}
#endif
