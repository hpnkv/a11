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

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/match.h>
#include <absl/strings/str_format.h>
#include <fcntl.h>
#include <io.h>
#include <uv.h>
#include <windows.h>

#if defined(_WIN32)
#include <psapi.h>
#endif

#include "a11/concurrency/executor.h"
#include "a11/internal/windows_error.h"
#include "a11/io/internal/windows_path.h"
#include "a11/process/internal/pipe.h"
#include "a11/process/internal/windows_restriction.h"
#include "a11/process/terminal.h"
#include "a11/uuid.h"
#include "a11/uv/loop.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/select.h"

namespace a11::process {
namespace {
using ::a11::internal::WindowsError;
constexpr int kKill = 9;
constexpr DWORD kSignalledBase = 0xa1100000;

class Handle {
 public:
  explicit Handle(HANDLE value = nullptr) : value_(value) {}

  ~Handle() { Reset(); }

  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;

  Handle(Handle&& other) noexcept : value_(other.Release()) {}

  Handle& operator=(Handle&& other) noexcept {
    Reset(other.Release());
    return *this;
  }

  [[nodiscard]] HANDLE get() const { return value_; }

  HANDLE Release() { return std::exchange(value_, nullptr); }

  void Reset(HANDLE value = nullptr) {
    if (value_ != nullptr && value_ != INVALID_HANDLE_VALUE) {
      CloseHandle(value_);
    }
    value_ = value;
  }

 private:
  HANDLE value_;
};

absl::Status HResultError(HRESULT hr, std::string_view operation) {
  if (HRESULT_FACILITY(hr) == FACILITY_WIN32) {
    return WindowsError(operation, static_cast<DWORD>(HRESULT_CODE(hr)));
  }
  return absl::UnavailableError(absl::StrFormat(
      "%s (HRESULT 0x%08x)", operation, static_cast<std::uint32_t>(hr)));
}

absl::StatusOr<std::wstring> Wide(std::string_view text) {
  if (text.empty()) {
    return std::wstring{};
  }
  return io::internal::WindowsPathFromBytes(text);
}

std::wstring Quote(std::wstring_view argument, bool force = false) {
  if (!force && !argument.empty() &&
      argument.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
    return std::wstring(argument);
  }
  std::wstring result = L"\"";
  size_t slashes = 0;
  for (const wchar_t value : argument) {
    if (value == L'\\') {
      ++slashes;
      continue;
    }
    result.append(slashes * (value == L'"' ? 2 : 1), L'\\');
    slashes = 0;
    if (value == L'"') {
      result.push_back(L'\\');
    }
    result.push_back(value);
  }
  result.append(slashes * 2, L'\\');
  result.push_back(L'"');
  return result;
}

bool SameName(std::wstring_view first, std::wstring_view second) {
  return CompareStringOrdinal(first.data(), static_cast<int>(first.size()),
                              second.data(), static_cast<int>(second.size()),
                              TRUE) == CSTR_EQUAL;
}

absl::StatusOr<std::vector<wchar_t>> Environment(const TerminalOptions& options,
                                                 bool confined) {
  std::vector<std::wstring> entries;
  if (!options.clear_environment) {
    wchar_t* inherited = GetEnvironmentStringsW();
    if (inherited == nullptr) {
      return WindowsError("Read terminal environment");
    }
    for (const wchar_t* at = inherited; *at != L'\0';
         at += std::wcslen(at) + 1) {
      entries.emplace_back(at);
    }
    FreeEnvironmentStringsW(inherited);
  }
  for (const auto& [key, value] : options.environment) {
    if (key.empty() || absl::StrContains(key, '=')) {
      return absl::InvalidArgumentError("Invalid terminal environment name");
    }
    ABSL_ASSIGN_OR_RETURN(auto wide_key, Wide(key));
    ABSL_ASSIGN_OR_RETURN(auto wide_value, Wide(value));
    std::erase_if(entries, [&wide_key](const std::wstring& entry) {
      const size_t equals = entry.find(L'=', entry.starts_with(L'=') ? 1 : 0);
      return SameName(std::wstring_view(entry).substr(0, equals), wide_key);
    });
    std::wstring entry;
    entry.reserve(wide_key.size() + 1 + wide_value.size());
    entry.append(wide_key);
    entry.push_back(L'=');
    entry.append(wide_value);
    entries.push_back(std::move(entry));
  }
  if (confined) {
    for (const std::wstring_view name : {L"SystemRoot", L"LOCALAPPDATA"}) {
      const bool present = std::any_of(
          entries.begin(), entries.end(), [name](const std::wstring& entry) {
            return SameName(
                std::wstring_view(entry).substr(0, entry.find(L'=')), name);
          });
      if (!present) {
        entries.push_back(std::wstring(name) + L"=");
      }
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto& first, const auto& second) {
              return CompareStringOrdinal(
                         first.data(), static_cast<int>(first.size()),
                         second.data(), static_cast<int>(second.size()),
                         TRUE) == CSTR_LESS_THAN;
            });
  std::vector<wchar_t> block;
  for (const auto& entry : entries) {
    block.insert(block.end(), entry.begin(), entry.end());
    block.push_back(L'\0');
  }
  if (block.empty()) {
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

absl::StatusOr<std::wstring> Executable(
    const std::wstring& program, const std::wstring& cwd,
    const std::vector<wchar_t>& environment) {
  namespace fs = std::filesystem;
  std::wstring base(32768, L'\0');
  const DWORD count =
      GetFullPathNameW(cwd.empty() ? L"." : cwd.c_str(),
                       static_cast<DWORD>(base.size()), base.data(), nullptr);
  if (count == 0 || count >= base.size()) {
    return WindowsError("Resolve terminal working directory");
  }
  base.resize(count);
  fs::path name(program);
  if (!name.has_extension()) {
    name += L".exe";
  }
  if (name.has_parent_path()) {
    return (fs::path(base) / name).native();
  }
  std::wstring paths;
  bool specified = false;
  for (const wchar_t* at = environment.data(); *at != L'\0';
       at += std::wcslen(at) + 1) {
    const std::wstring_view entry(at);
    const size_t equals = entry.find(L'=');
    if (SameName(entry.substr(0, equals), L"PATH")) {
      paths = entry.substr(equals + 1);
      specified = true;
      break;
    }
  }
  if (!specified) {
    paths.resize(32768);
    const UINT length =
        GetSystemDirectoryW(paths.data(), static_cast<UINT>(paths.size()));
    if (length == 0 || length >= paths.size()) {
      return WindowsError("Locate system executables");
    }
    paths.resize(length);
  }
  std::wstring_view remaining(paths);
  for (;;) {
    const size_t separator = remaining.find(L';');
    std::wstring_view directory = remaining.substr(0, separator);
    if (directory.size() >= 2 && directory.front() == L'"' &&
        directory.back() == L'"') {
      directory = directory.substr(1, directory.size() - 2);
    }
    const fs::path candidate = fs::path(base) / fs::path(directory) / name;
    const DWORD attributes = GetFileAttributesW(candidate.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      return candidate.native();
    }
    if (separator == std::wstring_view::npos) {
      break;
    }
    remaining.remove_prefix(separator + 1);
  }
  return absl::NotFoundError("Program was not found on the child process PATH");
}

absl::Status FinishOnUv(std::function<absl::Status()> operation) {
  struct Completion {
    thread::PermanentEvent done;
    absl::Status status;
  };

  auto completion = std::make_shared<Completion>();
  ABSL_RETURN_IF_ERROR(uv::UvExecutor::Instance().Post(
      [completion, operation = std::move(operation)] {
        completion->status = operation();
        completion->done.Notify();
      }));
  thread::Select({completion->done.OnEvent()});
  return completion->status;
}

struct PipePair {
  Handle console_end;
  int parent = -1;

  ~PipePair() {
    if (parent >= 0) {
      _close(parent);
    }
  }

  absl::Status Open(bool parent_reads) {
    const std::string name = R"(\\.\pipe\a11-pty-)" + a11::NewUuid();
    ABSL_ASSIGN_OR_RETURN(const auto native, Wide(name));
    Handle server(CreateNamedPipeW(
        native.c_str(),
        (parent_reads ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
            FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536,
        65536, 0, nullptr));
    if (server.get() == INVALID_HANDLE_VALUE) {
      return WindowsError("Create terminal pipe");
    }
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, FALSE};
    console_end.Reset(CreateFileW(
        native.c_str(), parent_reads ? GENERIC_WRITE : GENERIC_READ, 0,
        &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (console_end.get() == INVALID_HANDLE_VALUE) {
      return WindowsError("Connect terminal pipe");
    }
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (event.get() == nullptr) {
      return WindowsError("Create terminal pipe event");
    }
    OVERLAPPED connected{};
    connected.hEvent = event.get();
    if (!ConnectNamedPipe(server.get(), &connected) &&
        GetLastError() != ERROR_PIPE_CONNECTED) {
      return WindowsError("Complete terminal pipe connection");
    }
    const int descriptor = _open_osfhandle(
        reinterpret_cast<intptr_t>(server.get()), _O_BINARY | _O_NOINHERIT);
    if (descriptor < 0) {
      return absl::ResourceExhaustedError(
          "Cannot allocate terminal pipe descriptor");
    }
    server.Release();
    parent = descriptor;
    return absl::OkStatus();
  }
};

class Attributes {
 public:
  ~Attributes() {
    if (list_ != nullptr) {
      DeleteProcThreadAttributeList(list_);
    }
  }

  absl::Status Initialize(HPCON console, HANDLE job, HANDLE environment) {
    SIZE_T bytes = 0;
    const DWORD attribute_count = environment == nullptr ? 2 : 3;
    InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &bytes);
    storage_.resize(bytes);
    auto* list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
    if (!InitializeProcThreadAttributeList(list, attribute_count, 0, &bytes)) {
      return WindowsError("Prepare terminal process attributes");
    }
    list_ = list;
    environment_ = environment;
    if (environment_ != nullptr &&
        !UpdateProcThreadAttribute(list_, 0, 0x20023, &environment_,
                                   sizeof(environment_), nullptr, nullptr)) {
      return WindowsError("Attach terminal security environment");
    }
    job_ = job;
    // PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE takes the HPCON value directly.
    if (!UpdateProcThreadAttribute(list_, 0,
                                   PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console,
                                   sizeof(HPCON), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(list_, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                   &job_, sizeof(job_), nullptr, nullptr)) {
      return WindowsError("Attach pseudoconsole and process tree owner");
    }
    return absl::OkStatus();
  }

  [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() const { return list_; }

 private:
  std::vector<unsigned char> storage_;
  LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
  HANDLE job_ = nullptr;
  HANDLE environment_ = nullptr;
};

std::int64_t Milliseconds(FILETIME value) {
  ULARGE_INTEGER ticks{};
  ticks.LowPart = value.dwLowDateTime;
  ticks.HighPart = value.dwHighDateTime;
  return static_cast<std::int64_t>(ticks.QuadPart / 10000);
}

absl::Status ValidateSize(TerminalSize size) {
  if (size.columns == 0 || size.rows == 0 ||
      size.columns >
          static_cast<std::uint16_t>(std::numeric_limits<SHORT>::max()) ||
      size.rows >
          static_cast<std::uint16_t>(std::numeric_limits<SHORT>::max())) {
    return absl::InvalidArgumentError(
        "Terminal columns and rows must be between 1 and 32767");
  }
  return absl::OkStatus();
}
}  // namespace

struct Terminal::State {
  std::shared_ptr<const LaunchRestriction> restriction;
  mutable thread::Mutex mutex;
  Handle process ABSL_GUARDED_BY(mutex);
  Handle job ABSL_GUARDED_BY(mutex);
  // Dedicated lock so ResizePseudoConsole and ClosePseudoConsole never race and
  // never block the UV thread.
  thread::Mutex console_mutex;
  HPCON console ABSL_GUARDED_BY(console_mutex) = nullptr;
  std::atomic<bool> console_close_scheduled{false};
  HANDLE registered_wait = nullptr;  // UV thread only.
  std::int64_t original_pid = -1;
  std::unique_ptr<internal::Pipe> input;
  std::unique_ptr<internal::Pipe> output;
  Promise<Exit> exited;
  std::atomic<bool> wait_requested{false};
  bool waiting = false;  // UV thread only.
  bool stopping ABSL_GUARDED_BY(mutex) = false;
  absl::Status cleanup_status ABSL_GUARDED_BY(mutex);
  std::vector<Handle> descendants ABSL_GUARDED_BY(mutex);
  std::vector<HANDLE> descendant_waits ABSL_GUARDED_BY(mutex);
  std::optional<absl::StatusOr<Exit>> exit_result;  // UV thread only.

  ~State() { CloseConsoleNow(); }

  void CloseConsoleNow() {
    thread::MutexLock lock(&console_mutex);
    if (console != nullptr) {
      ClosePseudoConsole(console);
      console = nullptr;
    }
  }

  static void ScheduleCloseConsole(const std::shared_ptr<State>& self) {
    if (self->console_close_scheduled.exchange(true,
                                               std::memory_order_acq_rel)) {
      return;
    }
    if (Children().shutting_down.load(std::memory_order_acquire)) {
      self->CloseConsoleNow();
      return;
    }
    // ClosePseudoConsole can flush buffered ConPTY output into output_pipe;
    // run it on a worker fiber so it never blocks the libuv loop or caller.
    (void)SubmitTask([self]() -> absl::Status {
      self->CloseConsoleNow();
      return absl::OkStatus();
    });
  }

  struct ActiveChildren {
    std::vector<std::shared_ptr<State>> owners;
    std::optional<absl::Status> initialized;
    uv_async_t notifications{};
    std::atomic<bool> shutting_down{false};
    std::atomic<bool> shutdown_complete{false};
    std::atomic<bool> runtime_initialized{false};
    bool closing = false;
  };

  static ActiveChildren& Children() {
    static absl::NoDestructor<ActiveChildren> children;
    return *children;
  }

  static void MaybeFinishShutdown() {
    auto& children = Children();
    if (children.shutting_down.load(std::memory_order_acquire) &&
        children.owners.empty() && !children.closing) {
      children.closing = true;
      uv_close(reinterpret_cast<uv_handle_t*>(&children.notifications),
               [](uv_handle_t*) {
                 Children().shutdown_complete.store(true,
                                                    std::memory_order_release);
                 Children().shutdown_complete.notify_all();
               });
    }
  }

  static void FinishBeforeUvShutdown() {
    auto& children = Children();
    if (children.shutdown_complete.load(std::memory_order_acquire)) {
      return;
    }
    if (!children.shutting_down.exchange(true, std::memory_order_acq_rel)) {
      CHECK_EQ(uv_async_send(&children.notifications), 0);
    }
    while (!children.shutdown_complete.load(std::memory_order_acquire)) {
      children.shutdown_complete.wait(false, std::memory_order_acquire);
    }
  }

  static absl::Status InitializeRuntime() {
    return uv::RunStatusOnUv([] {
      auto& children = Children();
      if (children.initialized) {
        return *children.initialized;
      }
      const int started = uv_async_init(
          uv::UvExecutor::Instance().loop()->raw(), &children.notifications,
          [](uv_async_t*) {
            const auto owners = Children().owners;
            for (const auto& owner : owners) {
              if (Children().shutting_down.load(std::memory_order_acquire)) {
                if (owner->input) {
                  owner->input->Close();
                }
                if (owner->output) {
                  owner->output->Close();
                }
                owner->Kill(kKill).IgnoreError();
                owner->waiting = true;
              }
              owner->CheckExit(owner);
            }
            MaybeFinishShutdown();
          });
      if (started < 0) {
        children.initialized =
            uv::UvError(started, "Initialize terminal exit observation");
      } else if (std::atexit(&State::FinishBeforeUvShutdown) != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&children.notifications),
                 nullptr);
        children.initialized =
            absl::ResourceExhaustedError("Cannot register terminal cleanup");
      } else {
        children.initialized = absl::OkStatus();
        children.runtime_initialized.store(true, std::memory_order_release);
      }
      return *children.initialized;
    });
  }

  absl::Status RetainTree() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
      return WindowsError("Close terminal process tree admission");
    }
    std::vector<ULONG_PTR> storage(128);
    JOBOBJECT_BASIC_PROCESS_ID_LIST* members = nullptr;
    for (;;) {
      members =
          reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(storage.data());
      if (QueryInformationJobObject(
              job.get(), JobObjectBasicProcessIdList, members,
              static_cast<DWORD>(storage.size() * sizeof(ULONG_PTR)),
              nullptr)) {
        break;
      }
      if (GetLastError() != ERROR_MORE_DATA) {
        return WindowsError("Inspect owned terminal process tree");
      }
      if (storage.size() >= 1024 * 1024) {
        return absl::ResourceExhaustedError(
            "Owned terminal process tree exceeds cleanup bookkeeping limit");
      }
      storage.resize(storage.size() * 2);
    }
    absl::Status result;
    for (DWORD i = 0; i < members->NumberOfProcessIdsInList; ++i) {
      const auto pid = static_cast<DWORD>(members->ProcessIdList[i]);
      if (pid == static_cast<DWORD>(original_pid)) {
        continue;
      }
      Handle member(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                FALSE, pid));
      if (member.get() == nullptr) {
        if (GetLastError() != ERROR_INVALID_PARAMETER) {
          result.Update(WindowsError("Retain owned terminal descendant"));
        }
        continue;
      }
      BOOL belongs = FALSE;
      if (!IsProcessInJob(member.get(), job.get(), &belongs)) {
        result.Update(WindowsError("Validate owned terminal descendant"));
        continue;
      }
      if (!belongs) {
        continue;
      }
      HANDLE registration = nullptr;
      if (!RegisterWaitForSingleObject(
              &registration, member.get(),
              [](void*, BOOLEAN) { uv_async_send(&Children().notifications); },
              nullptr, INFINITE, WT_EXECUTEONLYONCE)) {
        result.Update(WindowsError("Observe owned terminal descendant exit"));
        continue;
      }
      descendants.push_back(std::move(member));
      descendant_waits.push_back(registration);
    }
    return result;
  }

  absl::Status StopTree(int signal) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex) {
    if (process.get() == nullptr || stopping) {
      return cleanup_status;
    }
    stopping = true;
    cleanup_status = RetainTree();
    if (!TerminateJobObject(job.get(),
                            kSignalledBase + static_cast<DWORD>(signal))) {
      cleanup_status.Update(WindowsError("Terminate owned terminal tree"));
    }
    return cleanup_status;
  }

  absl::Status Kill(int signal) {
    thread::MutexLock lock(&mutex);
    return StopTree(signal);
  }

  void CheckExit(const std::shared_ptr<State>& self) {
    bool schedule_console_close = false;
    absl::StatusOr<Exit> completed_exit;
    bool finish_wait = false;
    {
      thread::MutexLock lock(&mutex);
      if (process.get() == nullptr ||
          WaitForSingleObject(process.get(), 0) != WAIT_OBJECT_0) {
        return;
      }
      if (!exit_result.has_value()) {
        absl::StatusOr<Exit> collected;
        DWORD code = 0;
        FILETIME created{};
        FILETIME finished{};
        FILETIME kernel{};
        FILETIME user{};
        PROCESS_MEMORY_COUNTERS memory{};
        memory.cb = sizeof(memory);
        if (!GetExitCodeProcess(process.get(), &code) ||
            !GetProcessTimes(process.get(), &created, &finished, &kernel,
                             &user) ||
            !GetProcessMemoryInfo(process.get(), &memory, sizeof(memory))) {
          collected = WindowsError("Collect terminal exit");
        } else {
          const int signal = code > kSignalledBase && code < kSignalledBase + 64
                                 ? static_cast<int>(code - kSignalledBase)
                                 : 0;
          collected =
              Exit{.code = signal == 0 ? static_cast<int>(code) : 128 + signal,
                   .signal = signal,
                   .user_ms = Milliseconds(user),
                   .system_ms = Milliseconds(kernel),
                   .max_rss_bytes =
                       static_cast<std::int64_t>(memory.PeakWorkingSetSize)};
        }
        const auto cleaned = StopTree(kKill);
        if (!cleaned.ok()) {
          collected = cleaned;
        }
        exit_result = std::move(collected);
        // Close ConPTY once the root process has exited so conhost.exe flushes
        // remaining output and closes output_pipe (delivering EOF to Read()
        // even before Wait() is called).
        schedule_console_close = true;
      }
      if (waiting) {
        bool descendants_done = true;
        for (const auto& descendant : descendants) {
          if (WaitForSingleObject(descendant.get(), 0) != WAIT_OBJECT_0) {
            descendants_done = false;
            break;
          }
        }
        if (descendants_done) {
          for (HANDLE registration : descendant_waits) {
            UnregisterWaitEx(registration, INVALID_HANDLE_VALUE);
          }
          descendant_waits.clear();
          descendants.clear();
          completed_exit = std::move(*exit_result);
          if (registered_wait != nullptr) {
            UnregisterWaitEx(registered_wait, INVALID_HANDLE_VALUE);
            registered_wait = nullptr;
          }
          process.Reset();
          job.Reset();
          restriction.reset();
          finish_wait = true;
        }
      }
    }
    if (schedule_console_close) {
      ScheduleCloseConsole(self);
    }
    if (finish_wait) {
      std::erase_if(Children().owners,
                    [this](const auto& owner) { return owner.get() == this; });
      exited.SetResult(std::move(completed_exit)).IgnoreError();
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
  for (auto* pipe : {state_->input.get(), state_->output.get()}) {
    if (pipe != nullptr) {
      pipe->Close();
    }
  }
  state_->Kill(kKill).IgnoreError();
  Wait();
  State::ScheduleCloseConsole(state_);
}

absl::Status Terminal::Initialize() {
  const auto pending = std::move(*pending_launch_);
  pending_launch_.reset();
  const TerminalOptions& options = pending.options;
  const ChildSetup& setup = pending.setup;
  if (options.program.empty()) {
    return absl::InvalidArgumentError("A terminal program is required");
  }
  if (options.working_directory && !options.cwd.empty()) {
    return absl::InvalidArgumentError(
        "Specify a directory capability or cwd, not both");
  }
  ABSL_RETURN_IF_ERROR(ValidateSize(options.size));
  if (setup.apply != nullptr) {
    return absl::UnimplementedError(
        "POSIX child setup is unavailable on Windows");
  }
  if (options.working_directory) {
    return absl::UnimplementedError(
        "Pinned working-directory launch is not implemented on Windows");
  }
  if (thread::Cancelled() ||
      State::Children().shutting_down.load(std::memory_order_acquire)) {
    return absl::CancelledError("Terminal start cancelled");
  }
  ABSL_ASSIGN_OR_RETURN(const auto program, Wide(options.program));
  ABSL_ASSIGN_OR_RETURN(const auto cwd, Wide(options.cwd));
  std::wstring command = Quote(program, true);
  for (const auto& argument : options.arguments) {
    ABSL_ASSIGN_OR_RETURN(const auto native, Wide(argument));
    command.push_back(L' ');
    command.append(Quote(native));
  }
  if (command.size() >= 32767) {
    return absl::InvalidArgumentError(
        "Terminal command line exceeds the Windows limit");
  }
  ABSL_ASSIGN_OR_RETURN(auto environment,
                        Environment(options, setup.restriction != nullptr));
  ABSL_ASSIGN_OR_RETURN(const auto executable,
                        Executable(program, cwd, environment));
  ABSL_RETURN_IF_ERROR(State::InitializeRuntime());

  PipePair input;
  PipePair output;
  ABSL_RETURN_IF_ERROR(input.Open(false));
  ABSL_RETURN_IF_ERROR(output.Open(true));

  HPCON hpc = nullptr;
  const COORD size{static_cast<SHORT>(options.size.columns),
                   static_cast<SHORT>(options.size.rows)};
  const HRESULT created = CreatePseudoConsole(
      size, input.console_end.get(), output.console_end.get(), 0, &hpc);
  // ConPTY duplicates the pipe ends it needs; release parent copies immediately.
  input.console_end.Reset();
  output.console_end.Reset();
  if (FAILED(created) || hpc == nullptr) {
    return HResultError(created, "Create pseudoconsole");
  }

  auto state = std::make_shared<State>();
  state->restriction = setup.restriction;
  {
    thread::MutexLock lock(&state->console_mutex);
    state->console = hpc;
  }
  ABSL_ASSIGN_OR_RETURN(
      state->input,
      internal::Pipe::CreateUnique(std::exchange(input.parent, -1), false));
  ABSL_ASSIGN_OR_RETURN(
      state->output,
      internal::Pipe::CreateUnique(std::exchange(output.parent, -1), true));

  Handle job(CreateJobObjectW(nullptr, nullptr));
  if (job.get() == nullptr) {
    return WindowsError("Create terminal process tree owner");
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                               &limits, sizeof(limits))) {
    return WindowsError("Set terminal cleanup policy");
  }
  Attributes attributes;
  ABSL_RETURN_IF_ERROR(attributes.Initialize(
      hpc, job.get(),
      setup.restriction ? setup.restriction->environment() : nullptr));
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  // Explicitly clear standard handles so Windows attaches the child's stdio to
  // the pseudoconsole even when the parent's own stdio is redirected to pipes.
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = nullptr;
  startup.StartupInfo.hStdOutput = nullptr;
  startup.StartupInfo.hStdError = nullptr;
  startup.lpAttributeList = attributes.get();
  PROCESS_INFORMATION child{};
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr,
                      FALSE,
                      CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                          EXTENDED_STARTUPINFO_PRESENT,
                      environment.data(), cwd.empty() ? nullptr : cwd.c_str(),
                      &startup.StartupInfo, &child)) {
    return WindowsError("Start terminal process");
  }
  Handle initial_process(child.hProcess);
  Handle initial_thread(child.hThread);
  BOOL belongs = FALSE;
  if (!IsProcessInJob(initial_process.get(), job.get(), &belongs) ||
      (!belongs &&
       !AssignProcessToJobObject(job.get(), initial_process.get()))) {
    auto failure = WindowsError("Attach suspended terminal process owner");
    if (!TerminateProcess(initial_process.get(), kSignalledBase + kKill)) {
      failure.Update(WindowsError("Terminate unowned suspended terminal"));
    } else if (WaitForSingleObject(initial_process.get(), INFINITE) !=
               WAIT_OBJECT_0) {
      failure.Update(WindowsError("Reap unowned suspended terminal"));
    }
    return failure;
  }
  {
    thread::MutexLock lock(&state->mutex);
    state->job.Reset(job.Release());
    state->process.Reset(initial_process.Release());
  }
  state->original_pid = child.dwProcessId;
  auto registered = FinishOnUv([state] {
    HANDLE process = nullptr;
    {
      thread::MutexLock lock(&state->mutex);
      process = state->process.get();
    }
    if (!RegisterWaitForSingleObject(
            &state->registered_wait, process,
            [](void*, BOOLEAN) {
              uv_async_send(&State::Children().notifications);
            },
            nullptr, INFINITE, WT_EXECUTEONLYONCE)) {
      return WindowsError("Observe terminal exit");
    }
    State::Children().owners.push_back(state);
    return absl::OkStatus();
  });
  if (!registered.ok()) {
    state->Kill(kKill).IgnoreError();
    return registered;
  }
  state_ = std::move(state);
  if (thread::Cancelled()) {
    return absl::CancelledError("Terminal start cancelled");
  }
  if (ResumeThread(initial_thread.get()) == static_cast<DWORD>(-1)) {
    return WindowsError("Resume terminal process");
  }
  return absl::OkStatus();
}

std::int64_t Terminal::pid() const {
  return state_->original_pid;
}

Future<std::string> Terminal::Read() {
  return state_->output->Read();
}

Task Terminal::Write(std::string bytes) {
  return state_->input->Write(std::move(bytes));
}

absl::Status Terminal::Resize(TerminalSize size) {
  ABSL_RETURN_IF_ERROR(ValidateSize(size));
  thread::MutexLock lock(&state_->console_mutex);
  if (state_->console == nullptr) {
    return absl::FailedPreconditionError("Terminal is closed");
  }
  const COORD dimensions{static_cast<SHORT>(size.columns),
                         static_cast<SHORT>(size.rows)};
  const HRESULT resized = ResizePseudoConsole(state_->console, dimensions);
  if (FAILED(resized)) {
    return HResultError(resized, "Resize pseudoconsole");
  }
  return absl::OkStatus();
}

absl::Status Terminal::Signal(int signal) {
  if (signal <= 0 || signal >= 64) {
    return absl::InvalidArgumentError("Invalid terminal signal");
  }
  if (signal != 9 && signal != 15) {
    return absl::UnimplementedError(
        "This signal has no Windows terminal equivalent");
  }
  return state_->Kill(signal);
}

Future<Exit> Terminal::Wait() {
  auto state = state_;
  auto future = state->exited.future();
  if (!state->wait_requested.exchange(true, std::memory_order_acq_rel)) {
    const auto posted = uv::UvExecutor::Instance().Post(
        [state] {
          state->waiting = true;
          state->CheckExit(state);
        },
        state.get());
    if (!posted.ok()) {
      state->exited.SetStatus(posted).IgnoreError();
    }
  }
  return future;
}
}  // namespace a11::process
