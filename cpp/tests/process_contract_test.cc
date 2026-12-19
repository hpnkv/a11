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

#include <csignal>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/strings/numbers.h>
#include <absl/time/clock.h>
#include <gtest/gtest.h>

#include "a11/concurrency/executor.h"
#include "a11/process/process.h"
#include "a11/process/terminal.h"
#include "tests/temp_dir.h"
#include "thread/concurrency.h"
#include "thread/select.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>

#include <unistd.h>
#endif

namespace a11::process {
namespace {
std::string child_program;
constexpr auto kPatience = absl::Seconds(10);
constexpr int kKill = 9;

Future<std::string> Drain(Process* absl_nonnull process, bool errors = false) {
  return Submit<std::string>([process,
                              errors]() -> absl::StatusOr<std::string> {
    std::string bytes;
    for (;;) {
      ABSL_ASSIGN_OR_RETURN(
          auto piece, (errors ? process->ReadStderr() : process->ReadStdout())
                          .Await(absl::Now() + kPatience));
      if (piece.empty()) {
        return bytes;
      }
      bytes.append(piece);
      if (bytes.size() > 16 * 1024 * 1024) {
        return absl::ResourceExhaustedError("Test output exceeded its bound");
      }
    }
  });
}

TEST(ProcessContractTest, BinaryDuplexSeparatesErrorsAndWaitIsIdempotent) {
  auto started =
      Process::Start({.program = child_program, .arguments = {"echo"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto output = Drain(process.get());
  auto errors = Drain(process.get(), true);
  const std::string piece("a\0b\r\n\xff", 6);
  std::string expected;
  for (int i = 0; i < 2048; ++i) {
    expected.append(piece);
  }
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(
        process->WriteStdin(expected).Await(absl::Now() + kPatience).ok());
  }
  ASSERT_TRUE(process->CloseStdin().Await(absl::Now() + kPatience).ok());
  auto bytes = output.Await(absl::Now() + kPatience);
  ASSERT_TRUE(bytes.ok()) << bytes.status();
  EXPECT_EQ(bytes->size(), expected.size() * 8);
  for (size_t at = 0; at < bytes->size(); at += expected.size()) {
    EXPECT_EQ(bytes->substr(at, expected.size()), expected);
  }
  EXPECT_EQ(errors.Await(absl::Now() + kPatience).value_or(""), "error");
  auto exit = process->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->code, 7);
  EXPECT_EQ(exit->signal, 0);
  EXPECT_EQ(process->Wait().Await()->code, 7);
}

TEST(ProcessContractTest,
     ArgumentsPreserveUnicodeQuotesEmptyAndTrailingSlashes) {
  const std::vector<std::string> arguments = {
      "",     "plain",       "spaced argument",
      "雪-λ", "\"quoted\"",  "back\\slash\\",
      "\\\"", "trailing \\", "$(echo injected); & | %PATH%"};
  std::vector<std::string> invocation{"arguments"};
  invocation.insert(invocation.end(), arguments.begin(), arguments.end());
  auto started =
      Process::Start({.program = child_program, .arguments = invocation});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto bytes = Drain(process.get()).Await(absl::Now() + kPatience);
  ASSERT_TRUE(bytes.ok()) << bytes.status();
  std::string expected;
  for (const auto& argument : arguments) {
    expected.append(std::to_string(argument.size()) + ":" + argument);
  }
  EXPECT_EQ(*bytes, expected);
  EXPECT_EQ(process->Wait().Await(absl::Now() + kPatience)->code, 0);
}

TEST(ProcessContractTest,
     ExplicitEnvironmentIsUnicodeAndOverridesInheritedValues) {
  auto started = Process::Start(
      {.program = child_program,
       .arguments = {"environment", "A11_PROCESS_CONTRACT_VALUE"},
       .environment = {{"A11_PROCESS_CONTRACT_VALUE", "雪-λ"}},
       .clear_environment = true});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  EXPECT_EQ(Drain(process.get()).Await(absl::Now() + kPatience).value_or(""),
            "雪-λ");
  EXPECT_EQ(process->Wait().Await(absl::Now() + kPatience)->code, 0);
}

#if defined(_WIN32)
TEST(ProcessContractTest, NativeCommandInterpreterReceivesItsSwitches) {
  auto started = Process::Start(
      {.program = "cmd.exe",
       .arguments = {"/d", "/c", "echo %A11_CMD_CONTRACT_VALUE%"},
       .environment = {{"A11_CMD_CONTRACT_VALUE", "native command output"}}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto output = Drain(process.get()).Await(absl::Now() + kPatience);
  ASSERT_TRUE(output.ok()) << output.status();
  EXPECT_EQ(*output, "native command output\r\n");
  auto exit = process->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->code, 0);
}
#endif

TEST(ProcessContractTest,
     RelocatedUnicodeProgramUsesChildPathAndWorkingDirectory) {
  a11::testing::TempDir directory("process-雪-λ space");
  const auto root = std::filesystem::u8path(directory.string());
  const auto relocated =
      root / std::filesystem::u8path(child_program).filename();
  std::error_code error;
  std::filesystem::copy_file(std::filesystem::u8path(child_program), relocated,
                             error);
  ASSERT_FALSE(error) << error.message();
  const auto name = relocated.filename().u8string();
  auto started =
      Process::Start({.program = std::string(name.begin(), name.end()),
                      .arguments = {"cwd"},
                      .cwd = directory.string(),
                      .environment = {{"PATH", directory.string()}},
                      .clear_environment = true});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto bytes = Drain(process.get()).Await(absl::Now() + kPatience);
  ASSERT_TRUE(bytes.ok()) << bytes.status();
  EXPECT_TRUE(std::filesystem::equivalent(std::filesystem::u8path(*bytes), root,
                                          error));
  EXPECT_FALSE(error) << error.message();
  EXPECT_EQ(process->Wait().Await(absl::Now() + kPatience)->code, 0);
}

TEST(ProcessContractTest, EofDoesNotMeanExitAndPendingWaitDoesNotBlockWorker) {
  auto started = Process::Start(
      {.program = child_program, .arguments = {"closed-streams"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto output = process->ReadStdout().Await(absl::Now() + kPatience);
  ASSERT_TRUE(output.ok()) << output.status();
  EXPECT_TRUE(output->empty());
  auto wait = process->Wait();
  EXPECT_TRUE(absl::IsDeadlineExceeded(
      wait.Await(absl::Now() + absl::Milliseconds(40)).status()));
  EXPECT_EQ(Submit<int>([] { return absl::StatusOr<int>(42); })
                .Await(absl::Now() + absl::Seconds(1))
                .value_or(0),
            42);
  ASSERT_TRUE(process->Signal(kKill).ok());
  auto exit = wait.Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->signal, kKill);
  EXPECT_EQ(exit->code, 128 + kKill);
}

TEST(ProcessContractTest, SaturatedOutputAndErrorsRemainLossless) {
  auto started =
      Process::Start({.program = child_program, .arguments = {"saturate"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto output = Drain(process.get());
  auto errors = Drain(process.get(), true);
  EXPECT_EQ(output.Await(absl::Now() + kPatience).value_or("").size(),
            4 * 1024 * 1024);
  EXPECT_EQ(errors.Await(absl::Now() + kPatience).value_or("").size(),
            4 * 1024 * 1024);
  EXPECT_EQ(process->Wait().Await(absl::Now() + kPatience)->code, 0);
}

TEST(ProcessContractTest, DestructionCancelsBackpressuredWriteAndCleansChild) {
  auto started =
      Process::Start({.program = child_program, .arguments = {"sleep"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  Future<Unit> pending;
  for (int i = 0; i < 64; ++i) {
    pending = process->WriteStdin(std::string(65536, 'x'));
    const auto written = pending.Await(absl::Now() + absl::Milliseconds(20));
    if (absl::IsDeadlineExceeded(written.status())) {
      break;
    }
    ASSERT_TRUE(written.ok()) << written.status();
  }
  ASSERT_FALSE(pending.IsReady());
  EXPECT_TRUE(absl::IsFailedPrecondition(
      process->WriteStdin("overlap").Await().status()));
  auto wait = process->Wait();
  process.reset();
  auto exit = wait.Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->signal, kKill);
  EXPECT_FALSE(pending.Await(absl::Now() + kPatience).ok());
}

TEST(ProcessContractTest, NormalParentExitCleansRemainingTree) {
  auto started =
      Process::Start({.program = child_program, .arguments = {"tree"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto line = process->ReadStdout().Await(absl::Now() + kPatience);
  ASSERT_TRUE(line.ok()) << line.status();
  int descendant = 0;
  ASSERT_TRUE(absl::SimpleAtoi(
      std::string_view(*line).substr(0, line->find_first_of("\r\n")),
      &descendant));
#if defined(_WIN32)
  HANDLE child =
      OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(descendant));
  ASSERT_NE(child, nullptr);
#endif
  auto exit = process->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->code, 0);
#if defined(_WIN32)
  EXPECT_EQ(WaitForSingleObject(child, 0), WAIT_OBJECT_0);
  CloseHandle(child);
#else
  // POSIX orphan collection belongs to init; a killed zombie cannot execute.
  const auto deadline = absl::Now() + absl::Seconds(1);
  while (::kill(descendant, 0) == 0 && absl::Now() < deadline) {
    thread::SleepFor(absl::Milliseconds(5));
  }
#endif
  EXPECT_TRUE(Drain(process.get()).Await(absl::Now() + kPatience).ok());
}

TEST(ProcessContractTest, InvalidLaunchDataFailsBeforeStarting) {
  EXPECT_TRUE(absl::IsInvalidArgument(Process::Start({}).status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      Process::Start(
          {.program = child_program, .arguments = {std::string("a\0b", 3)}})
          .status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      Process::Start(
          {.program = child_program, .environment = {{"BAD=NAME", "value"}}})
          .status()));
  EXPECT_TRUE(absl::IsNotFound(
      Process::Start({.program = child_program + "-absent"}).status()));
}

Future<std::string> DrainTerminal(Terminal* absl_nonnull terminal) {
  return Submit<std::string>([terminal]() -> absl::StatusOr<std::string> {
    std::string bytes;
    for (;;) {
      ABSL_ASSIGN_OR_RETURN(auto piece,
                            terminal->Read().Await(absl::Now() + kPatience));
      if (piece.empty()) {
        return bytes;
      }
      bytes.append(piece);
      if (bytes.size() > 4 * 1024 * 1024) {
        return absl::ResourceExhaustedError(
            "Terminal test output exceeded its bound");
      }
    }
  });
}

absl::StatusOr<std::string> ReadUntilContains(Terminal* absl_nonnull terminal,
                                              std::string* absl_nonnull buffer,
                                              std::string_view needle) {
  const auto deadline = absl::Now() + kPatience;
  while (buffer->find(needle) == std::string::npos) {
    ABSL_ASSIGN_OR_RETURN(auto piece, terminal->Read().Await(deadline));
    if (piece.empty()) {
      return absl::NotFoundError("Terminal reached EOF before expected marker");
    }
    buffer->append(piece);
  }
  return *buffer;
}

TEST(TerminalContractTest,
     StartsRealPseudoterminalWithRequestedSizeAndInteractiveEcho) {
  auto started = Terminal::Start({.program = child_program,
                                  .arguments = {"pty-probe"},
                                  .size = {.columns = 100, .rows = 30}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto terminal = std::move(*started);
  EXPECT_GT(terminal->pid(), 0);
  std::string buffer;
#if defined(__linux__)
  const std::string_view expected_initial = "SIZE:100x30 TTY:1 CTTY:1";
#else
  const std::string_view expected_initial = "SIZE:100x30 TTY:1";
#endif
  auto initial = ReadUntilContains(terminal.get(), &buffer, expected_initial);
  ASSERT_TRUE(initial.ok()) << initial.status() << " output=" << buffer;

  ASSERT_TRUE(terminal->Write("echo hello-pty\r\n")
                  .Await(absl::Now() + kPatience)
                  .ok());
  auto echoed = ReadUntilContains(terminal.get(), &buffer, "ECHO:hello-pty");
  ASSERT_TRUE(echoed.ok()) << echoed.status() << " output=" << buffer;

  ASSERT_TRUE(terminal->Write("quit\r\n").Await(absl::Now() + kPatience).ok());
  // Drain to EOF BEFORE calling Wait() to verify ConPTY / PTY closes cleanly.
  auto tail = DrainTerminal(terminal.get()).Await(absl::Now() + kPatience);
  ASSERT_TRUE(tail.ok()) << tail.status();
  auto exit = terminal->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->code, 5);
  EXPECT_EQ(exit->signal, 0);
  EXPECT_EQ(terminal->Wait().Await()->code, 5);
}

TEST(TerminalContractTest, ResizeUpdatesChildObservedDimensions) {
  auto started = Terminal::Start({.program = child_program,
                                  .arguments = {"pty-probe"},
                                  .size = {.columns = 80, .rows = 24}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto terminal = std::move(*started);
  std::string buffer;
  ASSERT_TRUE(
      ReadUntilContains(terminal.get(), &buffer, "SIZE:80x24 TTY:1").ok())
      << buffer;

  ASSERT_TRUE(terminal->Resize({.columns = 132, .rows = 45}).ok());
  ASSERT_TRUE(terminal->Write("size\r\n").Await(absl::Now() + kPatience).ok());
  auto resized = ReadUntilContains(terminal.get(), &buffer, "SIZE:132x45");
  ASSERT_TRUE(resized.ok()) << resized.status() << " output=" << buffer;

  ASSERT_TRUE(terminal->Write("quit\r\n").Await(absl::Now() + kPatience).ok());
  ASSERT_TRUE(
      DrainTerminal(terminal.get()).Await(absl::Now() + kPatience).ok());
  auto exit = terminal->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->code, 5);
}

TEST(TerminalContractTest, InvalidLaunchDataAndZeroSizeFailBeforeStarting) {
  EXPECT_TRUE(absl::IsInvalidArgument(Terminal::Start({}).status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      Terminal::Start(
          {.program = child_program, .size = {.columns = 0, .rows = 24}})
          .status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      Terminal::Start(
          {.program = child_program, .size = {.columns = 80, .rows = 0}})
          .status()));
  EXPECT_TRUE(absl::IsNotFound(
      Terminal::Start({.program = child_program + "-absent"}).status()));
}

TEST(TerminalContractTest,
     OverlappingReadRejectedAndDestructionWithoutDrainingCleansChild) {
  auto started = Terminal::Start(
      {.program = child_program, .arguments = {"noisy-stdout"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto terminal = std::move(*started);
  // Start one read and verify overlapping read is rejected while still live.
  auto sleeping =
      Terminal::Start({.program = child_program, .arguments = {"sleep"}});
  ASSERT_TRUE(sleeping.ok()) << sleeping.status();
  auto sleeper = std::move(*sleeping);
  auto first_read = sleeper->Read();
  EXPECT_TRUE(absl::IsFailedPrecondition(sleeper->Read().Await().status()));
  EXPECT_TRUE(
      absl::IsInvalidArgument(sleeper->Resize({.columns = 0, .rows = 10})));

  // Destroy both terminals without draining output; neither may block or hang.
  auto noisy_wait = terminal->Wait();
  auto sleep_wait = sleeper->Wait();
  terminal.reset();
  sleeper.reset();
  EXPECT_TRUE(noisy_wait.Await(absl::Now() + kPatience).ok());
  auto sleep_exit = sleep_wait.Await(absl::Now() + kPatience);
  ASSERT_TRUE(sleep_exit.ok()) << sleep_exit.status();
  EXPECT_EQ(sleep_exit->signal, kKill);
  EXPECT_FALSE(first_read.Await(absl::Now() + kPatience).ok());
}

TEST(TerminalContractTest, SignalKillsOwnedTree) {
  auto started =
      Terminal::Start({.program = child_program, .arguments = {"tree-wait"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto terminal = std::move(*started);
  std::string buffer;
  auto output = ReadUntilContains(terminal.get(), &buffer, "\n");
  ASSERT_TRUE(output.ok()) << output.status();
  ASSERT_TRUE(terminal->Signal(kKill).ok());
  auto exit = terminal->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->signal, kKill);
  EXPECT_EQ(exit->code, 128 + kKill);
}

TEST(TerminalContractTest, UnicodeEnvironmentAndWorkingDirectoryWork) {
  a11::testing::TempDir directory("terminal-雪-λ space");
  const auto absolute_program =
      std::filesystem::absolute(std::filesystem::u8path(child_program))
          .u8string();
  auto started = Terminal::Start(
      {.program = std::string(absolute_program.begin(), absolute_program.end()),
       .arguments = {"environment", "A11_TERMINAL_CONTRACT_VALUE"},
       .cwd = directory.string(),
       .environment = {{"A11_TERMINAL_CONTRACT_VALUE", "雪-λ"}}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto terminal = std::move(*started);
  auto output = DrainTerminal(terminal.get()).Await(absl::Now() + kPatience);
  ASSERT_TRUE(output.ok()) << output.status();
  EXPECT_NE(output->find("雪-λ"), std::string::npos) << *output;
  auto exit = terminal->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->code, 0);
}
}  // namespace
}  // namespace a11::process

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  if (argc != 2) {
    return 2;
  }
  a11::process::child_program = argv[1];
  return RUN_ALL_TESTS();
}
