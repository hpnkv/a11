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
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include <absl/base/no_destructor.h>
#include <absl/log/check.h>
#include <absl/status/status_macros.h>
#include <fcntl.h>
#include <io.h>
#include <uv.h>
#include <windows.h>

#if defined(_WIN32)
#include <psapi.h>
#endif

#include "a11/internal/windows_error.h"
#include "a11/io/internal/windows_path.h"
#include "a11/process/internal/pipe.h"
#include "a11/process/internal/windows_restriction.h"
#include "a11/process/process.h"
#include "a11/utf8.h"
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

  HANDLE get() const { return value_; }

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

absl::StatusOr<std::wstring> Wide(std::string_view text) {
  if (text.empty()) {
    return std::wstring{};
  }
  return io::internal::WindowsPathFromBytes(text);
}

// Microsoft CRT quoting, including empty arguments and trailing backslashes.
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

absl::StatusOr<std::vector<wchar_t>> Environment(const Options& options,
                                                 bool confined) {
  std::vector<std::wstring> entries;
  if (!options.clear_environment) {
    wchar_t* inherited = GetEnvironmentStringsW();
    if (inherited == nullptr) {
      return WindowsError("Read process environment");
    }
    for (const wchar_t* at = inherited; *at != L'\0';
         at += std::wcslen(at) + 1) {
      entries.emplace_back(at);
    }
    FreeEnvironmentStringsW(inherited);
  }
  for (const auto& [key, value] : options.environment) {
    if (key.empty() || key.find('=') != std::string::npos) {
      return absl::InvalidArgumentError("Invalid process environment name");
    }
    ABSL_ASSIGN_OR_RETURN(auto wide_key, Wide(key));
    ABSL_ASSIGN_OR_RETURN(auto wide_value, Wide(value));
    std::erase_if(entries, [&wide_key](const std::wstring& entry) {
      const size_t equals = entry.find(L'=', entry.starts_with(L'=') ? 1 : 0);
      return SameName(std::wstring_view(entry).substr(0, equals), wide_key);
    });
    entries.push_back(wide_key + L"=" + wide_value);
  }
  if (confined) {
    // PSEC creation requires these names to exist, even with empty values.
    // Empty entries preserve cleared caller values and grant no extra paths.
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
    return WindowsError("Resolve process working directory");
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
  Handle child;
  int parent = -1;

  ~PipePair() {
    if (parent >= 0) {
      _close(parent);
    }
  }

  absl::Status Open(bool parent_reads) {
    const std::string name = "\\\\.\\pipe\\a11-" + a11::NewUuid();
    ABSL_ASSIGN_OR_RETURN(const auto native, Wide(name));
    Handle server(CreateNamedPipeW(
        native.c_str(),
        (parent_reads ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
            FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536,
        65536, 0, nullptr));
    if (server.get() == INVALID_HANDLE_VALUE) {
      return WindowsError("Create process pipe");
    }
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    child.Reset(CreateFileW(
        native.c_str(), parent_reads ? GENERIC_WRITE : GENERIC_READ, 0,
        &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (child.get() == INVALID_HANDLE_VALUE) {
      return WindowsError("Connect process pipe");
    }
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (event.get() == nullptr) {
      return WindowsError("Create process pipe event");
    }
    OVERLAPPED connected{};
    connected.hEvent = event.get();
    if (!ConnectNamedPipe(server.get(), &connected) &&
        GetLastError() != ERROR_PIPE_CONNECTED) {
      return WindowsError("Complete process pipe connection");
    }
    const int descriptor = _open_osfhandle(
        reinterpret_cast<intptr_t>(server.get()), _O_BINARY | _O_NOINHERIT);
    if (descriptor < 0) {
      return absl::ResourceExhaustedError(
          "Cannot allocate process pipe descriptor");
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

  absl::Status Initialize(HANDLE job, HANDLE* absl_nonnull inherited,
                          size_t count, HANDLE environment) {
    SIZE_T bytes = 0;
    const DWORD attribute_count = environment == nullptr ? 2 : 3;
    InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &bytes);
    storage_.resize(bytes);
    auto* list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
    if (!InitializeProcThreadAttributeList(list, attribute_count, 0, &bytes)) {
      return WindowsError("Prepare process attributes");
    }
    list_ = list;
    environment_ = environment;
    if (environment_ != nullptr &&
        !UpdateProcThreadAttribute(list_, 0, 0x20023, &environment_,
                                   sizeof(environment_), nullptr, nullptr)) {
      return WindowsError("Attach process security environment");
    }
    // The backing job/handle arrays must survive CreateProcessW.
    job_ = job;
    if (!UpdateProcThreadAttribute(list_, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                   &job_, sizeof(job_), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(list_, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited, sizeof(HANDLE) * count, nullptr,
                                   nullptr)) {
      return WindowsError("Set process ownership and inherited handles");
    }
    return absl::OkStatus();
  }

  LPPROC_THREAD_ATTRIBUTE_LIST get() const { return list_; }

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
}  // namespace

struct Process::State {
  std::shared_ptr<const LaunchRestriction> restriction;
  mutable thread::Mutex mutex;
  Handle process ABSL_GUARDED_BY(mutex);
  Handle job ABSL_GUARDED_BY(mutex);
  HANDLE registered_wait = nullptr;  // UV thread only.
  std::int64_t original_pid = -1;
  std::unique_ptr<internal::Pipe> input;
  std::unique_ptr<internal::Pipe> output;
  std::unique_ptr<internal::Pipe> errors;
  Promise<Exit> exited;
  std::atomic<bool> wait_requested{false};
  bool waiting = false;  // UV thread only.
  bool stopping ABSL_GUARDED_BY(mutex) = false;
  absl::Status cleanup_status ABSL_GUARDED_BY(mutex);
  std::vector<Handle> descendants ABSL_GUARDED_BY(mutex);
  std::vector<HANDLE> descendant_waits ABSL_GUARDED_BY(mutex);
  std::optional<absl::StatusOr<Exit>> exit_result;  // UV thread only.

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
                owner->Kill(kKill).IgnoreError();
                owner->waiting = true;
              }
              owner->CheckExit();
            }
            MaybeFinishShutdown();
          });
      if (started < 0) {
        children.initialized =
            uv::UvError(started, "Initialize process exit observation");
      } else if (std::atexit(&State::FinishBeforeUvShutdown) != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&children.notifications),
                 nullptr);
        children.initialized =
            absl::ResourceExhaustedError("Cannot register process cleanup");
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
      return WindowsError("Close process tree admission");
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
        return WindowsError("Inspect owned process tree");
      }
      if (storage.size() >= 1024 * 1024) {
        return absl::ResourceExhaustedError(
            "Owned process tree exceeds cleanup bookkeeping limit");
      }
      storage.resize(storage.size() * 2);
    }
    absl::Status result;
    for (DWORD i = 0; i < members->NumberOfProcessIdsInList; ++i) {
      const DWORD pid = static_cast<DWORD>(members->ProcessIdList[i]);
      if (pid == static_cast<DWORD>(original_pid)) {
        continue;
      }
      Handle member(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                FALSE, pid));
      if (member.get() == nullptr) {
        if (GetLastError() != ERROR_INVALID_PARAMETER) {
          result.Update(WindowsError("Retain owned descendant"));
        }
        continue;
      }
      BOOL belongs = FALSE;
      if (!IsProcessInJob(member.get(), job.get(), &belongs)) {
        result.Update(WindowsError("Validate owned descendant"));
        continue;
      }
      if (!belongs) {
        continue;  // The enumerated process exited and its PID was reused.
      }
      HANDLE registration = nullptr;
      if (!RegisterWaitForSingleObject(
              &registration, member.get(),
              [](void*, BOOLEAN) { uv_async_send(&Children().notifications); },
              nullptr, INFINITE, WT_EXECUTEONLYONCE)) {
        result.Update(WindowsError("Observe owned descendant exit"));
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
      cleanup_status.Update(WindowsError("Terminate owned process tree"));
    }
    return cleanup_status;
  }

  absl::Status Kill(int signal) {
    thread::MutexLock lock(&mutex);
    return StopTree(signal);
  }

  void CheckExit() {
    if (!waiting) {
      return;
    }
    absl::StatusOr<Exit> result;
    {
      thread::MutexLock lock(&mutex);
      if (process.get() == nullptr ||
          WaitForSingleObject(process.get(), 0) != WAIT_OBJECT_0) {
        return;
      }
      if (!exit_result.has_value()) {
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
          result = WindowsError("Collect process exit");
        } else {
          const int signal = code > kSignalledBase && code < kSignalledBase + 64
                                 ? static_cast<int>(code - kSignalledBase)
                                 : 0;
          result =
              Exit{.code = signal == 0 ? static_cast<int>(code) : 128 + signal,
                   .signal = signal,
                   .user_ms = Milliseconds(user),
                   .system_ms = Milliseconds(kernel),
                   .max_rss_bytes =
                       static_cast<std::int64_t>(memory.PeakWorkingSetSize)};
        }
        const auto cleaned = StopTree(kKill);
        if (!cleaned.ok()) {
          result = cleaned;
        }
        exit_result = std::move(result);
      }
      for (const auto& descendant : descendants) {
        if (WaitForSingleObject(descendant.get(), 0) != WAIT_OBJECT_0) {
          return;
        }
      }
      for (HANDLE registration : descendant_waits) {
        UnregisterWaitEx(registration, INVALID_HANDLE_VALUE);
      }
      descendant_waits.clear();
      descendants.clear();
      result = std::move(*exit_result);
      // Callback touches only the immortal async handle; join before closing it.
      if (registered_wait != nullptr) {
        UnregisterWaitEx(registered_wait, INVALID_HANDLE_VALUE);
        registered_wait = nullptr;
      }
      process.Reset();
      job.Reset();
      restriction.reset();
    }
    std::erase_if(Children().owners,
                  [this](const auto& owner) { return owner.get() == this; });
    exited.SetResult(std::move(result)).IgnoreError();
    MaybeFinishShutdown();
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
  state_->Kill(kKill).IgnoreError();
  Wait();
  for (auto* pipe :
       {state_->input.get(), state_->output.get(), state_->errors.get()}) {
    if (pipe != nullptr) {
      pipe->Close();
    }
  }
}

absl::Status Process::Initialize() {
  const auto pending = std::move(*pending_launch_);
  pending_launch_.reset();
  const Options& options = pending.options;
  const ChildSetup& setup = pending.setup;
  if (options.program.empty()) {
    return absl::InvalidArgumentError("A process program is required");
  }
  if (options.working_directory && !options.cwd.empty()) {
    return absl::InvalidArgumentError(
        "Specify a directory capability or cwd, not both");
  }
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
    return absl::CancelledError("Process start cancelled");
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
        "Process command line exceeds the Windows limit");
  }
  ABSL_ASSIGN_OR_RETURN(auto environment,
                        Environment(options, setup.restriction != nullptr));
  ABSL_ASSIGN_OR_RETURN(const auto executable,
                        Executable(program, cwd, environment));
  ABSL_RETURN_IF_ERROR(State::InitializeRuntime());
  PipePair input;
  PipePair output;
  PipePair errors;
  ABSL_RETURN_IF_ERROR(input.Open(false));
  ABSL_RETURN_IF_ERROR(output.Open(true));
  ABSL_RETURN_IF_ERROR(errors.Open(true));
  auto state = std::make_shared<State>();
  state->restriction = setup.restriction;
  ABSL_ASSIGN_OR_RETURN(
      state->input,
      internal::Pipe::CreateUnique(std::exchange(input.parent, -1), false));
  ABSL_ASSIGN_OR_RETURN(
      state->output,
      internal::Pipe::CreateUnique(std::exchange(output.parent, -1), true));
  ABSL_ASSIGN_OR_RETURN(
      state->errors,
      internal::Pipe::CreateUnique(std::exchange(errors.parent, -1), true));
  HANDLE inherited[] = {input.child.get(), output.child.get(),
                        errors.child.get()};
  Handle job(CreateJobObjectW(nullptr, nullptr));
  if (job.get() == nullptr) {
    return WindowsError("Create process tree owner");
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                               &limits, sizeof(limits))) {
    return WindowsError("Set process tree cleanup policy");
  }
  Attributes attributes;
  ABSL_RETURN_IF_ERROR(attributes.Initialize(
      job.get(), inherited, std::size(inherited),
      setup.restriction ? setup.restriction->environment() : nullptr));
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = input.child.get();
  startup.StartupInfo.hStdOutput = output.child.get();
  startup.StartupInfo.hStdError =
      options.merge_stderr ? output.child.get() : errors.child.get();
  startup.lpAttributeList = attributes.get();
  PROCESS_INFORMATION child{};
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr,
                      TRUE,
                      CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                          CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                      environment.data(), cwd.empty() ? nullptr : cwd.c_str(),
                      &startup.StartupInfo, &child)) {
    return WindowsError("Start process");
  }
  Handle initial_process(child.hProcess);
  Handle initial_thread(child.hThread);
  // Security-environment creation can ignore JOB_LIST. Attach the suspended
  // child before it can execute or create descendants outside its owner.
  BOOL belongs = FALSE;
  if (!IsProcessInJob(initial_process.get(), job.get(), &belongs) ||
      (!belongs &&
       !AssignProcessToJobObject(job.get(), initial_process.get()))) {
    auto failure = WindowsError("Attach suspended process tree owner");
    if (!TerminateProcess(initial_process.get(), kSignalledBase + kKill)) {
      failure.Update(WindowsError("Terminate unowned suspended process"));
    } else if (WaitForSingleObject(initial_process.get(), INFINITE) !=
               WAIT_OBJECT_0) {
      failure.Update(WindowsError("Reap unowned suspended process"));
    }
    return failure;
  }
  {
    thread::MutexLock lock(&state->mutex);
    state->job.Reset(job.Release());
    state->process.Reset(initial_process.Release());
  }
  state->original_pid = child.dwProcessId;
  const auto registered = FinishOnUv([state] {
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
      return WindowsError("Observe process exit");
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
    return absl::CancelledError("Process start cancelled");
  }
  if (ResumeThread(initial_thread.get()) == static_cast<DWORD>(-1)) {
    return WindowsError("Resume process");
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
  if (signal <= 0 || signal >= 64) {
    return absl::InvalidArgumentError("Invalid process signal");
  }
  // Windows has no POSIX handlers; termination is the supported signal contract.
  if (signal != 9 && signal != 15) {
    return absl::UnimplementedError(
        "This signal has no Windows process equivalent");
  }
  return state_->Kill(signal);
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
