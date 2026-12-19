// Copyright 2026 The A11 Authors
// SPDX-License-Identifier: Apache-2.0

// Isolated ARM64 instruction probe. Completion does not establish wait support.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>

#include <absl/base/nullability.h>
#include <windows.h>

struct Probe {
  bool succeeded;
  DWORD exception;
  std::uint64_t value;
};

using Operation = std::uint64_t (*)(std::uint64_t);

__declspec(noinline) Probe Attempt(Operation operation,
                                   std::uint64_t argument) {
  Probe result{};
  __try {
    result.value = operation(argument);
    result.succeeded = true;
  } __except ((GetExceptionCode() == EXCEPTION_ILLEGAL_INSTRUCTION ||
               GetExceptionCode() == EXCEPTION_PRIV_INSTRUCTION)
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    result.exception = GetExceptionCode();
  }
  return result;
}

__declspec(noinline) std::uint64_t VirtualCounter(std::uint64_t) {
  std::uint64_t value;
  asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value)::"memory");
  return value;
}

__declspec(noinline) std::uint64_t CounterFrequency(std::uint64_t) {
  std::uint64_t value;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
  return value;
}

__declspec(noinline) std::uint64_t Features(std::uint64_t) {
  std::uint64_t value;
  asm volatile("mrs %0, id_aa64isar2_el1" : "=r"(value));
  return value;
}

__declspec(noinline) std::uint64_t WaitEvent(std::uint64_t) {
  asm volatile("wfe" ::: "memory");
  return 0;
}

__declspec(noinline) std::uint64_t WaitInterrupt(std::uint64_t) {
  asm volatile("wfi" ::: "memory");
  return 0;
}

__declspec(noinline) __attribute__((target("wfxt"))) std::uint64_t TimedEvent(
    std::uint64_t due) {
  asm volatile("wfet %0" ::"r"(due) : "memory");
  return 0;
}

__declspec(noinline) __attribute__((target("wfxt"))) std::uint64_t
TimedInterrupt(std::uint64_t due) {
  asm volatile("wfit %0" ::"r"(due) : "memory");
  return 0;
}

std::int64_t Qpc() {
  LARGE_INTEGER value{};
  QueryPerformanceCounter(&value);
  return value.QuadPart;
}

Probe Report(const char* absl_nonnull name, Operation operation,
             std::uint64_t argument = 0) {
  std::printf("Attempting %s\n", name);
  std::fflush(stdout);
  const auto before = Qpc();
  const auto result = Attempt(operation, argument);
  const auto elapsed = Qpc() - before;
  std::printf(
      "%s succeeded=%d exception=0x%08lx value=0x%llx elapsed_qpc=%lld\n", name,
      result.succeeded, result.exception,
      static_cast<unsigned long long>(result.value),
      static_cast<long long>(elapsed));
  std::fflush(stdout);
  return result;
}

int main() {
  LARGE_INTEGER frequency{};
  QueryPerformanceFrequency(&frequency);
  std::printf("ARM64 Windows native probe QPC=%lld pid=%lu tid=%lu\n",
              static_cast<long long>(frequency.QuadPart), GetCurrentProcessId(),
              GetCurrentThreadId());
  Report("ID_AA64ISAR2_EL1", Features);
  const auto counter = Report("CNTVCT_EL0", VirtualCounter);
  const auto counter_frequency = Report("CNTFRQ_EL0", CounterFrequency);
  const auto timed_event = Report("WFET past deadline", TimedEvent);
  Report("WFIT past deadline", TimedInterrupt);
  Report("WFE", WaitEvent);
  Report("WFI", WaitInterrupt);
  if (counter.succeeded && counter_frequency.succeeded &&
      timed_event.succeeded) {
    for (const auto operation : {TimedEvent, TimedInterrupt}) {
      for (const int milliseconds : {1, 20}) {
        std::array<std::int64_t, 64> elapsed{};
        std::array<std::int64_t, 64> returned_early{};
        for (size_t index = 0; index < elapsed.size(); ++index) {
          const auto due = VirtualCounter(0) +
                           counter_frequency.value *
                               static_cast<std::uint64_t>(milliseconds) / 1000;
          const auto before = Qpc();
          const auto wait = Attempt(operation, due);
          const auto after = Qpc();
          if (!wait.succeeded) {
            std::printf("Timed wait faulted during future deadline: 0x%08lx\n",
                        wait.exception);
            return 1;
          }
          elapsed[index] = after - before;
          returned_early[index] = VirtualCounter(0) < due;
        }
        std::sort(elapsed.begin(), elapsed.end());
        std::int64_t early = 0;
        for (const auto value : returned_early) {
          early += value;
        }
        std::printf(
            "%s requested_ms=%d single_instruction_elapsed_p50_qpc=%lld "
            "p95_qpc=%lld early_returns=%lld/64\n",
            operation == TimedEvent ? "WFET" : "WFIT", milliseconds,
            static_cast<long long>(elapsed[32]),
            static_cast<long long>(elapsed[60]), static_cast<long long>(early));
      }
    }
  }
}
