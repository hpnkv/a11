#include <cerrno>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include "a11/concurrency/executor.h"
#include "a11/process/internal/pipe.h"
#include "a11/process/internal/working_directory.h"
#include "a11/process/process.h"
#include "thread/boost_primitives.h"
#include "thread/select.h"

namespace a11::process {
namespace {
constexpr auto kPatience = absl::Seconds(10);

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

TEST(NativeProcessTest, ReusedPipeStoragePreservesOwnedResultsAndDrainsClose) {
  int descriptors[2];
  ASSERT_EQ(::pipe(descriptors), 0);
  auto reader = internal::Pipe::Adopt(descriptors[0], true);
  auto writer = internal::Pipe::Adopt(descriptors[1], false);
  ASSERT_TRUE(reader.ok());
  ASSERT_TRUE(writer.ok());
  auto first = (*reader)->Read();
  ASSERT_TRUE((*writer)->Write("first").Await(absl::Now() + kPatience).ok());
  auto retained = first.Await(absl::Now() + kPatience);
  ASSERT_TRUE(retained.ok());
  ASSERT_TRUE((*writer)->Write("second").Await(absl::Now() + kPatience).ok());
  auto next = (*reader)->Read().Await(absl::Now() + kPatience);
  ASSERT_TRUE(next.ok());
  EXPECT_EQ(*next, "second");
  EXPECT_EQ(*retained, "first");
  auto pending = (*reader)->Read();
  EXPECT_TRUE((*reader)->Close().Await(absl::Now() + kPatience).ok());
  EXPECT_TRUE(
      absl::IsCancelled(pending.Await(absl::Now() + kPatience).status()));
  EXPECT_TRUE((*reader)->Close().Await(absl::Now() + kPatience).ok());
  EXPECT_TRUE((*writer)->Close().Await(absl::Now() + kPatience).ok());
}

TEST(NativeProcessTest, PreservesBinaryDuplexAndSeparatesErrors) {
  auto started =
      Process::Start({.program = "/bin/sh",
                      .arguments = {"-c", "printf error >&2; cat; exit 7"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto output = Drain(process.get());
  auto errors = Drain(process.get(), true);
  const std::string piece("a\0b\xff", 4);
  for (int i = 0; i < 128; ++i) {
    ASSERT_TRUE(process->WriteStdin(piece).Await(absl::Now() + kPatience).ok());
  }
  ASSERT_TRUE(process->CloseStdin().Await(absl::Now() + kPatience).ok());
  auto read = output.Await(absl::Now() + kPatience);
  ASSERT_TRUE(read.ok()) << read.status();
  EXPECT_EQ(read->size(), piece.size() * 128);
  for (size_t at = 0; at < read->size(); at += piece.size()) {
    EXPECT_EQ(read->substr(at, piece.size()), piece);
  }
  auto error = errors.Await(absl::Now() + kPatience);
  ASSERT_TRUE(error.ok());
  EXPECT_EQ(*error, "error");
  auto exit = process->Wait().Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->code, 7);
  EXPECT_EQ(exit->signal, 0);
  EXPECT_EQ(process->Wait().Await()->code, 7);
}

TEST(NativeProcessTest, EofDoesNotMeanExitAndClosedStreamsDoNotBlockWorkers) {
  auto started = Process::Start(
      {.program = "/bin/sh", .arguments = {"-c", "exec 1>&- 2>&-; sleep 120"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto output = process->ReadStdout().Await(absl::Now() + kPatience);
  ASSERT_TRUE(output.ok()) << output.status();
  EXPECT_TRUE(output->empty());
  auto wait = process->Wait();
  EXPECT_EQ(wait.Await(absl::Now() + absl::Milliseconds(40)).status().code(),
            absl::StatusCode::kDeadlineExceeded);
  auto unrelated = Submit<int>([] { return absl::StatusOr<int>(42); });
  EXPECT_EQ(unrelated.Await(absl::Now() + absl::Seconds(1)).value_or(0), 42);
  ASSERT_TRUE(process->Signal(SIGKILL).ok());
  auto exit = wait.Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->signal, SIGKILL);
  EXPECT_EQ(::kill(static_cast<pid_t>(process->pid()), 0), -1);
  EXPECT_EQ(errno, ESRCH);
}

TEST(NativeProcessTest, SaturatedStdoutAndStderrRemainLossless) {
  auto started = Process::Start(
      {.program = "/bin/sh",
       .arguments = {"-c",
                     "dd if=/dev/zero bs=65536 count=64 2>/dev/null & dd "
                     "if=/dev/zero bs=65536 count=64 1>&2 2>/dev/null; wait"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  auto out = Drain(process.get());
  auto err = Drain(process.get(), true);
  auto bytes = out.Await(absl::Now() + kPatience);
  ASSERT_TRUE(bytes.ok()) << bytes.status();
  EXPECT_EQ(bytes->size(), 4 * 1024 * 1024);
  bytes = err.Await(absl::Now() + kPatience);
  ASSERT_TRUE(bytes.ok()) << bytes.status();
  EXPECT_EQ(bytes->size(), 4 * 1024 * 1024);
  EXPECT_EQ(process->Wait().Await(absl::Now() + kPatience)->code, 0);
}

TEST(NativeProcessTest, DestructionUnblocksFullStdinAndReaps) {
  auto started = Process::Start(
      {.program = "/bin/sh", .arguments = {"-c", "trap '' TERM; sleep 120"}});
  ASSERT_TRUE(started.ok()) << started.status();
  auto process = std::move(*started);
  Future<Unit> pending;
  for (int i = 0; i < 64; ++i) {
    pending = process->WriteStdin(std::string(64 * 1024, 'x'));
    const auto written = pending.Await(absl::Now() + absl::Milliseconds(20));
    if (absl::IsDeadlineExceeded(written.status())) {
      break;
    }
    ASSERT_TRUE(written.ok()) << written.status();
  }
  ASSERT_FALSE(pending.IsReady());
  EXPECT_EQ(process->WriteStdin("overlap").Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
  const auto wait = process->Wait();
  const auto pid = process->pid();
  process.reset();
  auto exit = wait.Await(absl::Now() + kPatience);
  ASSERT_TRUE(exit.ok()) << exit.status();
  EXPECT_EQ(exit->signal, SIGKILL);
  EXPECT_FALSE(pending.Await(absl::Now() + kPatience).ok());
  EXPECT_EQ(::kill(static_cast<pid_t>(pid), 0), -1);
  EXPECT_EQ(errno, ESRCH);
}

TEST(NativeProcessTest, CancelledAcquisitionDoesNotStartAChild) {
  auto entered = std::make_shared<thread::PermanentEvent>();
  auto observed = std::make_shared<Promise<Unit>>();
  auto result = observed->future();
  auto task = SubmitTask([entered, observed] {
    entered->Notify();
    thread::Select({thread::OnCancel()});
    auto process = Process::Start(
        {.program = "/bin/sh", .arguments = {"-c", "sleep 120"}});
    if (absl::IsCancelled(process.status())) {
      observed->SetValue(Unit{}).IgnoreError();
    } else {
      observed
          ->SetStatus(
              absl::InternalError("Cancelled acquisition started a child"))
          .IgnoreError();
    }
    return absl::OkStatus();
  });
  thread::Select({entered->OnEvent()});
  ASSERT_TRUE(task.Cancel().ok());
  ASSERT_TRUE(result.Await(absl::Now() + kPatience).ok());
}

TEST(NativeProcessTest, QuietChildrenDoNotConsumeWorkersOrSpin) {
  std::vector<std::unique_ptr<Process>> children;
  for (int i = 0; i < 24; ++i) {
    auto child = Process::Start(
        {.program = "/bin/sh", .arguments = {"-c", "sleep 120"}});
    ASSERT_TRUE(child.ok()) << child.status();
    children.push_back(std::move(*child));
  }
  const auto started = absl::Now();
  std::vector<Future<int>> requests;
  for (int i = 0; i < 64; ++i) {
    requests.push_back(Submit<int>([i] { return absl::StatusOr<int>(i); }));
  }
  for (size_t i = 0; i < requests.size(); ++i) {
    EXPECT_EQ(requests[i].Await(started + absl::Seconds(2)).value_or(-1),
              static_cast<int>(i));
  }
  const auto cpu_before = std::clock();
  absl::SleepFor(absl::Milliseconds(250));
  const double idle_cpu_ms =
      1000.0 * static_cast<double>(std::clock() - cpu_before) / CLOCKS_PER_SEC;
  RecordProperty("quiet_children_cpu_ms", idle_cpu_ms);
  EXPECT_LT(idle_cpu_ms, 125.0);
  std::vector<Future<Exit>> exits;
  for (auto& child : children) {
    exits.push_back(child->Wait());
  }
  children.clear();
  for (const auto& exit : exits) {
    EXPECT_TRUE(exit.Await(absl::Now() + kPatience).ok());
  }
}

TEST(NativeProcessTest, ReportsStartFailuresAndRejectsOversizedWrites) {
  EXPECT_EQ(Process::Start({.program = "/a11/no/such/program"}).status().code(),
            absl::StatusCode::kNotFound);
  EXPECT_EQ(Process::Start({.program = "/bin/sh", .cwd = "/a11/no/such/folder"})
                .status()
                .code(),
            absl::StatusCode::kNotFound);
  auto process = Process::Start({.program = "/bin/cat"});
  ASSERT_TRUE(process.ok()) << process.status();
  EXPECT_EQ((*process)
                ->WriteStdin(std::string(64 * 1024 + 1, 'x'))
                .Await()
                .status()
                .code(),
            absl::StatusCode::kResourceExhausted);
}
}  // namespace
}  // namespace a11::process

namespace a11::process {
namespace {
TEST(NativeProcessTest,
     PinnedDirectoryOwnsItsDescriptorAndRejectsAmbiguousCwd) {
  const int descriptor = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  ASSERT_GE(descriptor, 0);
  auto directory = internal::AdoptWorkingDirectory(descriptor);
  ASSERT_TRUE(directory.ok()) << directory.status();
  EXPECT_NE(::fcntl(descriptor, F_GETFD), -1);
  Options options;
  options.program = "/bin/true";
  options.cwd = "/";
  options.working_directory = *directory;
  EXPECT_EQ(Process::Start(options).status().code(),
            absl::StatusCode::kInvalidArgument);
  options.working_directory.reset();
  directory->reset();
  errno = 0;
  EXPECT_EQ(::fcntl(descriptor, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}

TEST(NativeProcessTest, InvalidDirectoryAdoptionClosesRejectedDescriptor) {
  const int descriptor = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(descriptor, 0);
  EXPECT_EQ(internal::AdoptWorkingDirectory(descriptor).status().code(),
            absl::StatusCode::kFailedPrecondition);
  errno = 0;
  EXPECT_EQ(::fcntl(descriptor, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}
}  // namespace
}  // namespace a11::process
