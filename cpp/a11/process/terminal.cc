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

#include "a11/process/terminal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/match.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <uv.h>

#include "a11/process/internal/launch.h"
#include "a11/process/internal/pipe.h"
#include "a11/uv/loop.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

namespace a11::process {
namespace {
constexpr size_t kChunkBytes = 64 * 1024;

class Fd {
 public:
  explicit Fd(int value = -1) : value_(value) {}

  ~Fd() { Reset(); }

  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;

  Fd(Fd&& other) noexcept : value_(std::exchange(other.value_, -1)) {}

  Fd& operator=(Fd&& other) noexcept {
    Reset(std::exchange(other.value_, -1));
    return *this;
  }

  [[nodiscard]] int get() const { return value_; }

  int Release() { return std::exchange(value_, -1); }

  void Reset(int value = -1) {
    if (value_ >= 0) {
      ::close(value_);
    }
    value_ = value;
  }

 private:
  int value_ = -1;
};

absl::Status Validate(const TerminalOptions& options) {
  if (options.program.empty() || absl::StrContains(options.program, '\0') ||
      absl::StrContains(options.cwd, '\0')) {
    return absl::InvalidArgumentError(
        "Program must be nonempty; launch strings cannot contain NUL");
  }
  if (options.working_directory && !options.cwd.empty()) {
    return absl::InvalidArgumentError(
        "Specify a directory capability or cwd, not both");
  }
  if (options.size.columns == 0 || options.size.rows == 0) {
    return absl::InvalidArgumentError(
        "Terminal columns and rows must be positive");
  }
  for (const auto& argument : options.arguments) {
    if (absl::StrContains(argument, '\0')) {
      return absl::InvalidArgumentError(
          "Terminal arguments cannot contain NUL");
    }
  }
  for (const auto& [name, value] : options.environment) {
    if (name.empty() ||
        name.find_first_of(std::string("=\0", 2)) != std::string::npos ||
        absl::StrContains(value, '\0')) {
      return absl::InvalidArgumentError("Invalid terminal environment entry");
    }
  }
  return absl::OkStatus();
}

void SignalGroup(int pid, int signal) {
  if (::killpg(pid, signal) != 0 && errno == ESRCH) {
    (void)::kill(pid, signal);
  }
}

absl::Status SetCloseOnExec(int fd) {
  const int flags = ::fcntl(fd, F_GETFD);
  if (flags < 0 || ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
    return internal::ErrnoStatus(errno, "Set close-on-exec on terminal");
  }
  return absl::OkStatus();
}

absl::Status SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL);
  if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    return internal::ErrnoStatus(errno, "Set nonblocking mode on terminal");
  }
  return absl::OkStatus();
}
}  // namespace

struct Terminal::State {
  mutable thread::Mutex mutex;
  int child ABSL_GUARDED_BY(mutex) = -1;
  int primary_fd ABSL_GUARDED_BY(mutex) = -1;
  const int original_pid;

  // Accessed only on A11's libuv thread.
  uv_poll_t poll{};
  bool poll_initialized = false;
  bool poll_closing = false;
  bool eof = false;
  std::shared_ptr<Promise<std::string>> reader;
  std::shared_ptr<Promise<Unit>> writer;
  std::string write_bytes;
  size_t write_offset = 0;
  std::shared_ptr<State> poll_keep_alive;

  std::atomic<bool> reading{false};
  std::atomic<bool> writing{false};
  std::atomic<bool> closing{false};
  Promise<Exit> exited;
  std::atomic<bool> wait_requested{false};
  bool waiting = false;  // UV thread only.

  State(int pid, int fd) : child(pid), primary_fd(fd), original_pid(pid) {}

  ~State() {
    thread::MutexLock lock(&mutex);
    if (primary_fd >= 0) {
      ::close(primary_fd);
      primary_fd = -1;
    }
  }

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
              owner->ClosePollOnUv();
              owner->waiting = true;
              owner->CheckExit();
            }
            MaybeFinishShutdown();
          });
      if (async < 0) {
        children.initialized =
            uv::UvError(async, "Initialize terminal shutdown");
        return *children.initialized;
      }
      const int initialized = uv_signal_init(loop, &children.watcher);
      if (initialized < 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&children.shutdown), nullptr);
        children.initialized =
            uv::UvError(initialized, "Initialize terminal exit observation");
        return *children.initialized;
      }
      const int started = uv_signal_start(
          &children.watcher,
          [](uv_signal_t*, int) {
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
            started < 0 ? uv::UvError(started, "Observe terminal exit")
                        : absl::ResourceExhaustedError(
                              "Cannot register native terminal cleanup");
      }
      children.runtime_initialized.store(children.initialized->ok(),
                                         std::memory_order_release);
      return *children.initialized;
    });
  }

  int PrimaryFd() const {
    thread::MutexLock lock(&mutex);
    return primary_fd;
  }

  void UpdatePollOnUv() {
    if (!poll_initialized || poll_closing) {
      return;
    }
    int events = 0;
    if (reader != nullptr) {
      events |= UV_READABLE | UV_DISCONNECT;
    }
    if (writer != nullptr) {
      events |= UV_WRITABLE;
    }
    if (events == 0) {
      uv_poll_stop(&poll);
      return;
    }
    const int started = uv_poll_start(
        &poll, events, [](uv_poll_t* handle, int status, int fired) {
          auto* self = static_cast<State*>(handle->data);
          self->OnPollEvent(status, fired);
        });
    if (started < 0) {
      const auto failure = uv::UvError(started, "Poll terminal");
      if (auto pending = std::move(reader)) {
        reading.store(false, std::memory_order_release);
        pending->SetStatus(failure).IgnoreError();
      }
      if (auto pending = std::move(writer)) {
        write_bytes.clear();
        write_offset = 0;
        writing.store(false, std::memory_order_release);
        pending->SetStatus(failure).IgnoreError();
      }
    }
  }

  void TryReadOnUv() {
    if (reader == nullptr) {
      return;
    }
    if (closing.load(std::memory_order_acquire)) {
      auto pending = std::move(reader);
      reading.store(false, std::memory_order_release);
      pending->SetStatus(absl::CancelledError("Terminal closed")).IgnoreError();
      UpdatePollOnUv();
      return;
    }
    if (eof) {
      auto pending = std::move(reader);
      reading.store(false, std::memory_order_release);
      pending->SetValue("").IgnoreError();
      UpdatePollOnUv();
      return;
    }
    const int fd = PrimaryFd();
    if (fd < 0 || poll_closing) {
      auto pending = std::move(reader);
      reading.store(false, std::memory_order_release);
      pending->SetStatus(absl::FailedPreconditionError("Terminal is closed"))
          .IgnoreError();
      return;
    }
    std::string buffer(kChunkBytes, '\0');
    ssize_t count = -1;
    do {
      count = ::read(fd, buffer.data(), buffer.size());
    } while (count < 0 && errno == EINTR);
    if (count > 0) {
      buffer.resize(static_cast<size_t>(count));
      auto pending = std::move(reader);
      reading.store(false, std::memory_order_release);
      pending->SetValue(std::move(buffer)).IgnoreError();
      UpdatePollOnUv();
      return;
    }
    if (count == 0 || errno == EIO) {
      // On Linux, closing all slave PTY descriptors surfaces as EIO on read().
      eof = true;
      auto pending = std::move(reader);
      reading.store(false, std::memory_order_release);
      pending->SetValue("").IgnoreError();
      UpdatePollOnUv();
      return;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      UpdatePollOnUv();
      return;
    }
    auto pending = std::move(reader);
    reading.store(false, std::memory_order_release);
    pending->SetStatus(internal::ErrnoStatus(errno, "Read terminal"))
        .IgnoreError();
    UpdatePollOnUv();
  }

  void TryWriteOnUv() {
    if (writer == nullptr) {
      return;
    }
    if (closing.load(std::memory_order_acquire)) {
      auto pending = std::move(writer);
      write_bytes.clear();
      write_offset = 0;
      writing.store(false, std::memory_order_release);
      pending->SetStatus(absl::CancelledError("Terminal closed")).IgnoreError();
      UpdatePollOnUv();
      return;
    }
    const int fd = PrimaryFd();
    if (fd < 0 || poll_closing) {
      auto pending = std::move(writer);
      write_bytes.clear();
      write_offset = 0;
      writing.store(false, std::memory_order_release);
      pending->SetStatus(absl::FailedPreconditionError("Terminal is closed"))
          .IgnoreError();
      return;
    }
    while (write_offset < write_bytes.size()) {
      ssize_t count = -1;
      do {
        count = ::write(fd, write_bytes.data() + write_offset,
                        write_bytes.size() - write_offset);
      } while (count < 0 && errno == EINTR);
      if (count > 0) {
        write_offset += static_cast<size_t>(count);
        continue;
      }
      if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        UpdatePollOnUv();
        return;
      }
      const int code = count < 0 ? errno : EIO;
      auto pending = std::move(writer);
      write_bytes.clear();
      write_offset = 0;
      writing.store(false, std::memory_order_release);
      pending->SetStatus(internal::ErrnoStatus(code, "Write terminal"))
          .IgnoreError();
      UpdatePollOnUv();
      return;
    }
    auto pending = std::move(writer);
    write_bytes.clear();
    write_offset = 0;
    writing.store(false, std::memory_order_release);
    pending->SetValue(Unit{}).IgnoreError();
    UpdatePollOnUv();
  }

  void OnPollEvent(int status, int fired) {
    if (poll_closing) {
      return;
    }
    if (status < 0) {
      const auto failure = uv::UvError(status, "Terminal I/O");
      if (auto pending = std::move(reader)) {
        reading.store(false, std::memory_order_release);
        pending->SetStatus(failure).IgnoreError();
      }
      if (auto pending = std::move(writer)) {
        write_bytes.clear();
        write_offset = 0;
        writing.store(false, std::memory_order_release);
        pending->SetStatus(failure).IgnoreError();
      }
      UpdatePollOnUv();
      return;
    }
    if ((fired & (UV_READABLE | UV_DISCONNECT)) != 0) {
      TryReadOnUv();
    }
    if ((fired & UV_WRITABLE) != 0) {
      TryWriteOnUv();
    }
  }

  void ClosePollOnUv() {
    if (poll_closing) {
      return;
    }
    poll_closing = true;
    if (auto pending = std::move(reader)) {
      reading.store(false, std::memory_order_release);
      pending->SetStatus(absl::CancelledError("Terminal closed")).IgnoreError();
    }
    if (auto pending = std::move(writer)) {
      write_bytes.clear();
      write_offset = 0;
      writing.store(false, std::memory_order_release);
      pending->SetStatus(absl::CancelledError("Terminal closed")).IgnoreError();
    }
    if (!poll_initialized) {
      thread::MutexLock lock(&mutex);
      if (primary_fd >= 0) {
        ::close(primary_fd);
        primary_fd = -1;
      }
      return;
    }
    uv_poll_stop(&poll);
    uv_close(reinterpret_cast<uv_handle_t*>(&poll), [](uv_handle_t* handle) {
      auto* self = static_cast<State*>(handle->data);
      {
        thread::MutexLock lock(&self->mutex);
        if (self->primary_fd >= 0) {
          ::close(self->primary_fd);
          self->primary_fd = -1;
        }
      }
      auto retained = std::move(self->poll_keep_alive);
      (void)retained;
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
      int observed = 0;
      do {
        observed = ::waitid(P_PID, static_cast<id_t>(child), &info,
                            WEXITED | WNOHANG | WNOWAIT);
      } while (observed < 0 && errno == EINTR);
      if (observed == 0 && info.si_pid == 0) {
        return;
      }
      if (observed < 0) {
        result = internal::ErrnoStatus(errno, "Observe terminal exit");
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
          result = internal::ErrnoStatus(errno, "Collect terminal exit");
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

Terminal::Terminal(TerminalOptions options, ChildSetup setup)
    : pending_launch_(PendingLaunch{
          .options = std::move(options),
          .setup = std::move(setup),
      }) {}

void Terminal::ShutdownRuntime() {
  auto& children = State::Children();
  if (children.runtime_initialized.load(std::memory_order_acquire)) {
    State::FinishBeforeUvShutdown();
  } else {
    children.shutting_down.store(true, std::memory_order_release);
  }
}

Terminal::~Terminal() {
  if (!state_) {
    return;
  }
  state_->closing.store(true, std::memory_order_release);
  auto state = state_;
  uv::UvExecutor::Instance()
      .Post([state] { state->ClosePollOnUv(); }, state.get())
      .IgnoreError();
  Signal(SIGKILL).IgnoreError();
  Wait();
}

absl::Status Terminal::Initialize() {
  const auto pending = std::move(*pending_launch_);
  pending_launch_.reset();
  const TerminalOptions& options = pending.options;
  const ChildSetup& setup = pending.setup;
  if (setup.restriction) {
    return absl::InvalidArgumentError(
        "Launch restriction belongs to another native host");
  }
  ABSL_RETURN_IF_ERROR(Validate(options));
  if (thread::Cancelled() ||
      State::Children().shutting_down.load(std::memory_order_acquire)) {
    return absl::CancelledError("Terminal start cancelled");
  }
  ABSL_RETURN_IF_ERROR(State::InitializeRuntime());

  Fd primary(::posix_openpt(O_RDWR | O_NOCTTY));
  if (primary.get() < 0) {
    return internal::ErrnoStatus(errno, "Open pseudoterminal primary");
  }
  ABSL_RETURN_IF_ERROR(SetCloseOnExec(primary.get()));
  if (::grantpt(primary.get()) != 0 || ::unlockpt(primary.get()) != 0) {
    return internal::ErrnoStatus(errno, "Prepare pseudoterminal secondary");
  }
  std::array<char, 256> slave_name{};
  if (::ptsname_r(primary.get(), slave_name.data(), slave_name.size()) != 0) {
    return internal::ErrnoStatus(errno, "Resolve pseudoterminal secondary");
  }
  winsize dimensions{};
  dimensions.ws_col = options.size.columns;
  dimensions.ws_row = options.size.rows;
#if !defined(__APPLE__)
  if (::ioctl(primary.get(), TIOCSWINSZ, &dimensions) != 0) {
    return internal::ErrnoStatus(errno, "Set initial terminal size");
  }
#endif
  ABSL_RETURN_IF_ERROR(SetNonBlocking(primary.get()));

  int report_fds[2] = {-1, -1};
  ABSL_RETURN_IF_ERROR(internal::OpenPipe(report_fds));
  Fd report_read(report_fds[0]);
  Fd report_write(report_fds[1]);
  ABSL_RETURN_IF_ERROR(SetCloseOnExec(report_read.get()));
  ABSL_RETURN_IF_ERROR(SetCloseOnExec(report_write.get()));

  Options process_options;
  process_options.program = options.program;
  process_options.arguments = options.arguments;
  process_options.cwd = options.cwd;
  process_options.environment = options.environment;
  process_options.clear_environment = options.clear_environment;
  process_options.working_directory = options.working_directory;
  const internal::ChildPlan plan(options.program, options.arguments,
                                 process_options);
  ABSL_ASSIGN_OR_RETURN(const int pid,
                        internal::SpawnTerminal(plan, setup, slave_name.data(),
                                                report_write.get()));
  report_write.Reset();
#if defined(__APPLE__)
  // On macOS, SpawnTerminal uses POSIX_SPAWN_START_SUSPENDED after the kernel
  // opens the slave PTY as the controlling terminal; set the initial size
  // before the child executes its first instruction, then resume it.
  if (::ioctl(primary.get(), TIOCSWINSZ, &dimensions) != 0) {
    const int saved = errno;
    SignalGroup(pid, SIGKILL);
    (void)::waitpid(pid, nullptr, 0);
    return internal::ErrnoStatus(saved, "Set initial terminal size");
  }
  if (::kill(pid, SIGCONT) != 0) {
    const int saved = errno;
    SignalGroup(pid, SIGKILL);
    (void)::waitpid(pid, nullptr, 0);
    return internal::ErrnoStatus(saved, "Resume terminal process");
  }
#endif

  auto state = std::make_shared<State>(pid, primary.Release());
  state_ = state;
  ABSL_RETURN_IF_ERROR(uv::RunStatusOnUv([state] {
    auto* loop = uv::UvExecutor::Instance().loop()->raw();
    const int fd = state->PrimaryFd();
    const int initialized = uv_poll_init(loop, &state->poll, fd);
    if (initialized < 0) {
      return uv::UvError(initialized, "Initialize terminal poll");
    }
    state->poll.data = state.get();
    state->poll_initialized = true;
    state->poll_keep_alive = state;
    State::Children().owners.push_back(state);
    state->CheckExit();
    return absl::OkStatus();
  }));
  std::string failure;
  {
    A11_CREATE_OR_RETURN(auto report,
                         internal::Pipe::Create(report_read.Release(), true));
    ABSL_ASSIGN_OR_RETURN(failure, report->Read().Await());
  }
  if (!failure.empty()) {
    if (failure.size() != sizeof(int)) {
      return absl::DataLossError("Truncated terminal startup report");
    }
    int reason = 0;
    std::memcpy(&reason, failure.data(), sizeof(reason));
    return internal::ErrnoStatus(reason, "Cannot execute terminal process");
  }
  return absl::OkStatus();
}

std::int64_t Terminal::pid() const {
  return state_->original_pid;
}

Future<std::string> Terminal::Read() {
  if (state_->reading.exchange(true, std::memory_order_acq_rel)) {
    return FailedFuture<std::string>(
        absl::FailedPreconditionError("Terminal read already pending"));
  }
  auto promise = std::make_shared<Promise<std::string>>();
  auto future = promise->future();
  auto state = state_;
  const auto posted = uv::UvExecutor::Instance().Post(
      [state, promise]() mutable {
        if (state->poll_closing) {
          state->reading.store(false, std::memory_order_release);
          promise
              ->SetStatus(absl::FailedPreconditionError("Terminal is closed"))
              .IgnoreError();
          return;
        }
        state->reader = std::move(promise);
        state->TryReadOnUv();
      },
      state.get());
  if (!posted.ok()) {
    state->reading.store(false, std::memory_order_release);
    promise->SetStatus(posted).IgnoreError();
  }
  return future;
}

Task Terminal::Write(std::string bytes) {
  if (bytes.size() > kChunkBytes) {
    return CompletedFuture<Unit>(
        absl::ResourceExhaustedError("Terminal writes are limited to 64 KiB"));
  }
  if (state_->writing.exchange(true, std::memory_order_acq_rel)) {
    return FailedTask(
        absl::FailedPreconditionError("Terminal write already pending"));
  }
  auto promise = std::make_shared<Promise<Unit>>();
  auto future = promise->future();
  auto state = state_;
  const auto posted = uv::UvExecutor::Instance().Post(
      [state, promise, bytes = std::move(bytes)]() mutable {
        if (state->poll_closing) {
          state->writing.store(false, std::memory_order_release);
          promise
              ->SetStatus(absl::FailedPreconditionError("Terminal is closed"))
              .IgnoreError();
          return;
        }
        if (bytes.empty()) {
          state->writing.store(false, std::memory_order_release);
          promise->SetValue(Unit{}).IgnoreError();
          return;
        }
        state->write_bytes = std::move(bytes);
        state->write_offset = 0;
        state->writer = std::move(promise);
        state->TryWriteOnUv();
      },
      state.get());
  if (!posted.ok()) {
    state->writing.store(false, std::memory_order_release);
    promise->SetStatus(posted).IgnoreError();
  }
  return future;
}

absl::Status Terminal::Resize(TerminalSize size) {
  if (size.columns == 0 || size.rows == 0) {
    return absl::InvalidArgumentError(
        "Terminal columns and rows must be positive");
  }
  thread::MutexLock lock(&state_->mutex);
  if (state_->primary_fd < 0) {
    return absl::FailedPreconditionError("Terminal is closed");
  }
  winsize dimensions{};
  dimensions.ws_col = size.columns;
  dimensions.ws_row = size.rows;
  if (::ioctl(state_->primary_fd, TIOCSWINSZ, &dimensions) != 0) {
    return internal::ErrnoStatus(errno, "Resize terminal");
  }
#if defined(__APPLE__)
  // posix_spawn creates the child session without TIOCSCTTY; deliver SIGWINCH
  // to the child's session/process group explicitly so curses/TUI apps redraw.
  if (state_->child > 0) {
    SignalGroup(state_->child, SIGWINCH);
  }
#endif
  return absl::OkStatus();
}

absl::Status Terminal::Signal(int signal) {
  if (signal <= 0 || signal >= NSIG) {
    return absl::InvalidArgumentError("Invalid native terminal signal");
  }
  thread::MutexLock lock(&state_->mutex);
  if (state_->child > 0) {
    SignalGroup(state_->child, signal);
  }
  return absl::OkStatus();
}

Future<Exit> Terminal::Wait() {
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
