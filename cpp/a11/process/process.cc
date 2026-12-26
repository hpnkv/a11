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

#include "a11/process/process.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/log/check.h>
#include <absl/status/status_macros.h>
#include <absl/strings/match.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <uv.h>

#include "a11/process/internal/launch.h"
#include "a11/process/internal/pipe.h"
#include "a11/uv/loop.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

namespace a11::process {
namespace {
absl::Status Validate(const Options& options) {
  if (options.program.empty() || absl::StrContains(options.program, '\0') ||
      absl::StrContains(options.cwd, '\0')) {
    return absl::InvalidArgumentError(
        "Program must be nonempty; launch strings cannot contain NUL");
  }
  if (options.working_directory && !options.cwd.empty()) {
    return absl::InvalidArgumentError(
        "Specify a directory capability or cwd, not both");
  }
  for (const auto& argument : options.arguments) {
    if (absl::StrContains(argument, '\0')) {
      return absl::InvalidArgumentError("Process arguments cannot contain NUL");
    }
  }
  for (const auto& [name, value] : options.environment) {
    if (name.empty() ||
        name.find_first_of(std::string("=\0", 2)) != std::string::npos ||
        absl::StrContains(value, '\0')) {
      return absl::InvalidArgumentError("Invalid process environment entry");
    }
  }
  return absl::OkStatus();
}

void SignalGroup(int pid, int signal) {
  if (::killpg(pid, signal) != 0 && errno == ESRCH) {
    (void)::kill(pid, signal);
  }
}
}  // namespace

struct Process::State {
  mutable thread::Mutex mutex;
  int child ABSL_GUARDED_BY(mutex) = -1;
  const int original_pid;
  std::unique_ptr<internal::Pipe> input;
  std::unique_ptr<internal::Pipe> output;
  std::unique_ptr<internal::Pipe> errors;
  Promise<Exit> exited;
  std::atomic<bool> wait_requested{false};
  bool waiting = false;  // UV thread only; output may drain before reaping.

  explicit State(int pid) : child(pid), original_pid(pid) {}

  // Only the process subsystem observes SIGCHLD. All mutation below runs on
  // A11's existing UV thread, and only explicitly owned PIDs are ever reaped.
  struct ActiveChildren {
    std::vector<std::shared_ptr<State>> owners;
    std::optional<absl::Status> initialized;
    std::atomic<bool> shutting_down{false};
    std::atomic<bool> shutdown_complete{false};
    std::atomic<bool> runtime_initialized{false};
    bool closing = false;
    uv_async_t shutdown{};
    uv_signal_t watcher{};
  };

  static ActiveChildren& Children() {
    static absl::NoDestructor<ActiveChildren> children;
    return *children;
  }

  static void FinishBeforeUvShutdown() {
    // The caller's fiber TLS has gone by process teardown. Use the native async
    // boundary and atomic wait here, rather than entering an A11 mutex/Future.
    auto& children = Children();
    if (children.shutdown_complete.load(std::memory_order_acquire)) {
      return;
    }
    if (!children.shutting_down.exchange(true, std::memory_order_acq_rel)) {
      CHECK_EQ(uv_async_send(&children.shutdown), 0);
    }
    while (!children.shutdown_complete.load(std::memory_order_acquire)) {
      children.shutdown_complete.wait(false, std::memory_order_acquire);
    }
  }

  static void MaybeFinishShutdown() {
    auto& children = Children();
    if (children.shutting_down.load(std::memory_order_acquire) &&
        children.owners.empty() && !children.closing) {
      children.closing = true;
      uv_signal_stop(&children.watcher);
      uv_close(
          reinterpret_cast<uv_handle_t*>(&children.watcher), [](uv_handle_t*) {
            Children().shutdown_complete.store(true, std::memory_order_release);
            Children().shutdown_complete.notify_all();
          });
    }
  }

  static absl::Status InitializeRuntime() {
    return uv::RunStatusOnUv([] {
      auto& children = Children();
      if (children.initialized) {
        return *children.initialized;
      }
      children.initialized = absl::OkStatus();
      auto* loop = uv::UvExecutor::Instance().loop()->raw();
      const int async =
          uv_async_init(loop, &children.shutdown, [](uv_async_t*) {
            const auto owners = Children().owners;
            for (const auto& owner : owners) {
              {
                thread::MutexLock lock(&owner->mutex);
                if (owner->child > 0) {
                  SignalGroup(owner->child, SIGKILL);
                }
              }
              owner->waiting = true;
              owner->CheckExit();
            }
            MaybeFinishShutdown();
          });
      if (async < 0) {
        children.initialized =
            uv::UvError(async, "Initialize process shutdown");
        return *children.initialized;
      }
      const int initialized = uv_signal_init(loop, &children.watcher);
      if (initialized < 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&children.shutdown), nullptr);
        children.initialized =
            uv::UvError(initialized, "Initialize process exit observation");
        return *children.initialized;
      }
      const int started = uv_signal_start(
          &children.watcher,
          [](uv_signal_t*, int) {
            // CheckExit removes completed owners; copy handles, never
            // iterators.
            const auto owners = Children().owners;
            for (const auto& owner : owners) {
              owner->CheckExit();
            }
          },
          SIGCHLD);
      if (started < 0 || std::atexit(&State::FinishBeforeUvShutdown) != 0) {
        uv_signal_stop(&children.watcher);
        uv_close(reinterpret_cast<uv_handle_t*>(&children.watcher), nullptr);
        uv_close(reinterpret_cast<uv_handle_t*>(&children.shutdown), nullptr);
        children.initialized =
            started < 0 ? uv::UvError(started, "Observe process exit")
                        : absl::ResourceExhaustedError(
                              "Cannot register native process cleanup");
      }
      children.runtime_initialized.store(children.initialized->ok(),
                                         std::memory_order_release);
      return *children.initialized;
    });
  }

  void CheckExit() {
    if (!waiting) {
      return;
    }
    absl::StatusOr<Exit> result;
    bool finished = false;
    {
      thread::MutexLock lock(&mutex);
      if (child <= 0) {
        return;
      }
      siginfo_t info{};
      // Observe without reaping, so group cleanup cannot signal a reused PID.
      int observed = 0;
      do {
        observed = ::waitid(P_PID, static_cast<id_t>(child), &info,
                            WEXITED | WNOHANG | WNOWAIT);
      } while (observed < 0 && errno == EINTR);
      if (observed == 0 && info.si_pid == 0) {
        return;
      }
      if (observed < 0) {
        result = internal::ErrnoStatus(errno, "Observe process exit");
      } else {
        SignalGroup(child, SIGKILL);
        int status = 0;
        rusage usage{};
        pid_t collected = -1;
        do {
          collected = ::wait4(child, &status, WNOHANG, &usage);
        } while (collected < 0 && errno == EINTR);
        if (collected == child) {
          const int signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
          result =
              Exit{.code = signal == 0 ? WEXITSTATUS(status) : 128 + signal,
                   .signal = signal,
                   .user_ms =
                       static_cast<std::int64_t>(usage.ru_utime.tv_sec) * 1000 +
                       usage.ru_utime.tv_usec / 1000,
                   .system_ms =
                       static_cast<std::int64_t>(usage.ru_stime.tv_sec) * 1000 +
                       usage.ru_stime.tv_usec / 1000,
                   .max_rss_bytes = internal::MaxRssBytes(
                       static_cast<std::int64_t>(usage.ru_maxrss))};
        } else {
          result = internal::ErrnoStatus(errno, "Collect process exit");
        }
      }
      child = -1;
      finished = true;
    }
    if (finished) {
      auto& owners = Children().owners;
      std::erase_if(owners,
                    [this](const auto& owner) { return owner.get() == this; });
      exited.SetResult(std::move(result)).IgnoreError();
      MaybeFinishShutdown();
    }
  }
};

Process::Process(Options options, ChildSetup setup)
    : pending_launch_(PendingLaunch{
          .options = std::move(options),
          .setup = std::move(setup),
      }) {}

void Process::ShutdownRuntime() {
  auto& children = State::Children();
  if (children.runtime_initialized.load(std::memory_order_acquire)) {
    State::FinishBeforeUvShutdown();
  } else {
    children.shutting_down.store(true, std::memory_order_release);
  }
}

Process::~Process() {
  if (!state_) {
    return;
  }
  Signal(SIGKILL).IgnoreError();
  // The loop retains state until the child is collected. All pipe destructors
  // only initiate closure; their handles retain their own buffers and state.
  Wait();
  if (state_->input) {
    state_->input->Close();
  }
  if (state_->output) {
    state_->output->Close();
  }
  if (state_->errors) {
    state_->errors->Close();
  }
}

absl::Status Process::Initialize() {
  const auto pending = std::move(*pending_launch_);
  pending_launch_.reset();
  const Options& options = pending.options;
  const ChildSetup& setup = pending.setup;
  if (setup.restriction) {
    return absl::InvalidArgumentError(
        "Launch restriction belongs to another native host");
  }
  ABSL_RETURN_IF_ERROR(Validate(options));
  if (thread::Cancelled() ||
      State::Children().shutting_down.load(std::memory_order_acquire)) {
    return absl::CancelledError("Process start cancelled");
  }
  // Initialize the shared loop before launching; among other things it leaves
  // an existing SIGPIPE handler intact, or ignores the default disposition.
  ABSL_RETURN_IF_ERROR(State::InitializeRuntime());
  ABSL_ASSIGN_OR_RETURN(auto launch, internal::LaunchChild(options, setup));
  auto state = std::make_shared<State>(launch.pid);
  state_ = state;
  ABSL_RETURN_IF_ERROR(uv::RunStatusOnUv([state] {
    State::Children().owners.push_back(state);
    state
        ->CheckExit();  // Covers exit before registration or a coalesced signal.
    return absl::OkStatus();
  }));
  // Adopt every descriptor even if one adoption fails. Cancellation may return
  // before a UV callback runs; queue ordering still closes each adopted handle.
  std::string failure;
  {
    auto input =
        internal::Pipe::CreateUnique(std::exchange(launch.input, -1), false);
    auto output =
        internal::Pipe::CreateUnique(std::exchange(launch.output, -1), true);
    auto errors =
        internal::Pipe::CreateUnique(std::exchange(launch.errors, -1), true);
    auto report =
        internal::Pipe::Create(std::exchange(launch.report, -1), true);
    ABSL_ASSIGN_OR_RETURN(state->input, std::move(input));
    ABSL_ASSIGN_OR_RETURN(state->output, std::move(output));
    ABSL_ASSIGN_OR_RETURN(state->errors, std::move(errors));
    ABSL_RETURN_IF_ERROR(report.status());
    ABSL_ASSIGN_OR_RETURN(failure, report->Read().Await());
  }
  if (!failure.empty()) {
    if (failure.size() != sizeof(int)) {
      return absl::DataLossError("Truncated process startup report");
    }
    int reason = 0;
    std::memcpy(&reason, failure.data(), sizeof(reason));
    return internal::ErrnoStatus(reason, "Cannot execute process");
  }
  return absl::OkStatus();
}

std::int64_t Process::pid() const {
  return state_->original_pid;
}

Future<std::string> Process::ReadStdout() {
  return state_->output->Read();
}

Future<std::string> Process::ReadStderr() {
  return state_->errors->Read();
}

Task Process::WriteStdin(std::string bytes) {
  return state_->input->Write(std::move(bytes));
}

Task Process::CloseStdin() {
  return state_->input->Close();
}

absl::Status Process::Signal(int signal) {
  if (signal <= 0 || signal >= NSIG) {
    return absl::InvalidArgumentError("Invalid native process signal");
  }
  thread::MutexLock lock(&state_->mutex);
  if (state_->child > 0) {
    SignalGroup(state_->child, signal);
  }
  return absl::OkStatus();
}

Future<Exit> Process::Wait() {
  auto state = state_;
  auto future = state->exited.future();
  if (!state->wait_requested.exchange(true, std::memory_order_acq_rel)) {
    const auto posted = uv::UvExecutor::Instance().Post(
        [state] {
          state->waiting = true;
          state->CheckExit();
        },
        state.get());
    if (!posted.ok()) {
      state->exited.SetStatus(posted).IgnoreError();
    }
  }
  return future;
}
}  // namespace a11::process
