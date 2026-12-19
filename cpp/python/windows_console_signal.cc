// Copyright 2026 The A11 Authors
// SPDX-License-Identifier: Apache-2.0

// A separate console attachment leaves the invoking application's console intact.
#include <atomic>
#include <cstdint>
#include <cstdio>

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <windows.h>

ABSL_FLAG(std::uint32_t, pid, 0,
          "Process whose private console receives BREAK.");
ABSL_FLAG(std::uint64_t, creation_time, 0,
          "Expected process creation FILETIME; zero omits the identity check.");
ABSL_FLAG(bool, interrupt, false, "Send CTRL_C instead of CTRL_BREAK.");

namespace {
std::atomic<HANDLE> received{nullptr};

class Handle {
 public:
  explicit Handle(HANDLE value) : value_(value) {}

  ~Handle() {
    if (value_ != nullptr) {
      CloseHandle(value_);
    }
  }

  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;

  HANDLE get() const { return value_; }

 private:
  HANDLE value_;
};

BOOL WINAPI Acknowledge(DWORD control) {
  if (control != CTRL_BREAK_EVENT && control != CTRL_C_EVENT) {
    return FALSE;
  }
  SetEvent(received.load(std::memory_order_acquire));
  return TRUE;
}

int Failed() {
  std::fprintf(stderr, "Console signal failed: %lu\n", GetLastError());
  return 1;
}
}  // namespace

int main(int argc, char* argv[]) {
  absl::ParseCommandLine(argc, argv);
  const auto pid = absl::GetFlag(FLAGS_pid);
  if (pid == 0) {
    std::fprintf(stderr, "A nonzero process ID is required\n");
    return 1;
  }
  // Retaining the process object also prevents PID reuse during attachment.
  Handle process(
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
  if (process.get() == nullptr) {
    return Failed();
  }
  FILETIME created{};
  FILETIME exited{};
  FILETIME kernel{};
  FILETIME user{};
  if (!GetProcessTimes(process.get(), &created, &exited, &kernel, &user)) {
    return Failed();
  }
  const auto creation_time =
      (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) |
      created.dwLowDateTime;
  const auto expected = absl::GetFlag(FLAGS_creation_time);
  if (expected != 0 && expected != creation_time) {
    std::fprintf(stderr, "Console process identity changed\n");
    return 1;
  }
  const DWORD process_state = WaitForSingleObject(process.get(), 0);
  if (process_state == WAIT_OBJECT_0) {
    return 0;
  }
  if (process_state != WAIT_TIMEOUT) {
    return Failed();
  }
  Handle acknowledged(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (acknowledged.get() == nullptr) {
    return Failed();
  }
  received.store(acknowledged.get(), std::memory_order_release);
  (void)FreeConsole();
  const DWORD control =
      absl::GetFlag(FLAGS_interrupt) ? CTRL_C_EVENT : CTRL_BREAK_EVENT;
  if (!AttachConsole(pid) || !SetConsoleCtrlHandler(nullptr, FALSE) ||
      !SetConsoleCtrlHandler(Acknowledge, TRUE) ||
      !GenerateConsoleCtrlEvent(control, 0)) {
    return Failed();
  }
  // Acknowledge this helper's delivery before its handler storage is released.
  const DWORD waited = WaitForSingleObject(acknowledged.get(), 2000);
  (void)SetConsoleCtrlHandler(Acknowledge, FALSE);
  (void)FreeConsole();
  if (waited != WAIT_OBJECT_0) {
    SetLastError(waited == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
    return Failed();
  }
  return 0;
}
