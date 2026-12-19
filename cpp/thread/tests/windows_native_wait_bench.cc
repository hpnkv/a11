// Copyright 2026 The A11 Authors
// SPDX-License-Identifier: Apache-2.0

// Raw Windows waits, without A11's scheduler, Python or a spinning waiter.
// JSON lines retain integer QPC samples for correlation with ReadyThread and
// context-switch events in an ETW trace. Milliseconds are reporting values.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include <absl/base/nullability.h>
#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <windows.h>

// The multimedia declarations require the Windows base types above.
#include <timeapi.h>

ABSL_FLAG(bool, request_timer_resolution, false,
          "Request a 1 ms timer period for this benchmark process.");
ABSL_FLAG(bool, honor_timer_resolution, false,
          "Disable this process's ignore-timer-resolution power policy.");

namespace {
constexpr size_t kSamples = 64;
using Samples = std::array<std::int64_t, kSamples>;

struct TimerSample {
  std::int64_t before_arm;
  std::int64_t after_arm;
  std::int64_t woke;
};

struct TimerGroup {
  bool high_resolution = false;
  int milliseconds = 0;
  std::array<TimerSample, kSamples> records{};
  Samples lateness{};
  Samples arm_cost{};
};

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

class TimerPeriod {
 public:
  explicit TimerPeriod(bool requested)
      : requested_(requested),
        acquired_(!requested || timeBeginPeriod(1) == TIMERR_NOERROR) {}

  ~TimerPeriod() {
    if (requested_ && acquired_ && timeEndPeriod(1) != TIMERR_NOERROR) {
      std::fprintf(stderr, "Release timer period failed\n");
    }
  }

  TimerPeriod(const TimerPeriod&) = delete;
  TimerPeriod& operator=(const TimerPeriod&) = delete;

  bool acquired() const { return acquired_; }

 private:
  bool requested_;
  bool acquired_;
};

std::int64_t Counter() {
  LARGE_INTEGER value{};
  QueryPerformanceCounter(&value);
  return value.QuadPart;
}

struct ClockReference {
  std::int64_t before;
  std::int64_t after;
  std::uint64_t utc;
};

ClockReference Reference() {
  FILETIME utc{};
  const auto before = Counter();
  GetSystemTimePreciseAsFileTime(&utc);
  const auto after = Counter();
  return {.before = before,
          .after = after,
          .utc = (static_cast<std::uint64_t>(utc.dwHighDateTime) << 32) |
                 utc.dwLowDateTime};
}

bool Succeeded(BOOL result, const char* absl_nonnull operation) {
  if (!result) {
    std::fprintf(stderr, "%s failed: %lu\n", operation, GetLastError());
  }
  return result != FALSE;
}

void Report(const char* absl_nonnull kind, int milliseconds,
            std::int64_t frequency, Samples values) {
  std::sort(values.begin(), values.end());
  const double scale = 1000.0 / static_cast<double>(frequency);
  std::printf(
      "{\"kind\":\"summary\",\"wait\":\"%s\",\"requested_ms\":%d,"
      "\"samples\":%zu,\"p50_ms\":%.6f,\"p95_ms\":%.6f,\"max_ms\":%.6f}\n",
      kind, milliseconds, values.size(),
      static_cast<double>(values[kSamples / 2]) * scale,
      static_cast<double>(values[60]) * scale,
      static_cast<double>(values.back()) * scale);
}

bool Timers(std::int64_t frequency, TimerGroup* absl_nonnull group) {
  const DWORD flags =
      group->high_resolution ? CREATE_WAITABLE_TIMER_HIGH_RESOLUTION : 0;
  Handle timer(CreateWaitableTimerExW(nullptr, nullptr, flags,
                                      TIMER_MODIFY_STATE | SYNCHRONIZE));
  if (timer.get() == nullptr) {
    return Succeeded(FALSE, "Create waitable timer");
  }
  const std::int64_t duration_ticks = frequency * group->milliseconds / 1000;
  for (size_t sample = 0; sample < kSamples; ++sample) {
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<std::int64_t>(group->milliseconds) * 10000;
    const auto before_arm = Counter();
    if (!Succeeded(SetWaitableTimerEx(timer.get(), &due, 0, nullptr, nullptr,
                                      nullptr, 0),
                   "Arm timer")) {
      return false;
    }
    const auto after_arm = Counter();
    if (WaitForSingleObject(timer.get(), INFINITE) != WAIT_OBJECT_0) {
      std::fprintf(stderr, "Timer wait failed\n");
      return false;
    }
    const auto woke = Counter();
    group->lateness[sample] = woke - after_arm - duration_ticks;
    group->arm_cost[sample] = after_arm - before_arm;
    group->records[sample] = {
        .before_arm = before_arm, .after_arm = after_arm, .woke = woke};
  }
  return true;
}

void ReportTimers(std::int64_t frequency, const TimerGroup& group) {
  const char* kind = group.high_resolution ? "high_resolution_timer" : "timer";
  for (size_t sample = 0; sample < kSamples; ++sample) {
    const auto& record = group.records[sample];
    std::printf(
        "{\"kind\":\"sample\",\"wait\":\"%s\",\"requested_ms\":%d,"
        "\"index\":%zu,\"before_arm_qpc\":%lld,\"after_arm_qpc\":%lld,"
        "\"woke_qpc\":%lld}\n",
        kind, group.milliseconds, sample,
        static_cast<long long>(record.before_arm),
        static_cast<long long>(record.after_arm),
        static_cast<long long>(record.woke));
  }
  Report(kind, group.milliseconds, frequency, group.lateness);
  Report("timer_arm", group.milliseconds, frequency, group.arm_cost);
}

struct EventPair {
  HANDLE stop;
  HANDLE request;
  HANDLE reply;
};

DWORD WINAPI Respond(void* absl_nonnull opaque) {
  auto* pair = static_cast<EventPair*>(opaque);
  const HANDLE events[] = {pair->stop, pair->request};
  for (;;) {
    const DWORD result = WaitForMultipleObjects(2, events, FALSE, INFINITE);
    if (result == WAIT_OBJECT_0) {
      return 0;
    }
    if (result != WAIT_OBJECT_0 + 1 || !SetEvent(pair->reply)) {
      return 1;
    }
  }
}

bool Events(Samples* absl_nonnull elapsed) {
  Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  Handle request(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  Handle reply(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  if (stop.get() == nullptr || request.get() == nullptr ||
      reply.get() == nullptr) {
    return Succeeded(FALSE, "Create benchmark event");
  }
  EventPair pair{
      .stop = stop.get(), .request = request.get(), .reply = reply.get()};
  Handle responder(CreateThread(nullptr, 0, Respond, &pair, 0, nullptr));
  if (responder.get() == nullptr) {
    return Succeeded(FALSE, "Create event responder");
  }
  bool success = true;
  for (size_t sample = 0; sample < kSamples; ++sample) {
    const auto before = Counter();
    if (!SetEvent(request.get()) ||
        WaitForSingleObject(reply.get(), INFINITE) != WAIT_OBJECT_0) {
      success = false;
      break;
    }
    (*elapsed)[sample] = Counter() - before;
  }
  success = Succeeded(SetEvent(stop.get()), "Stop responder") && success;
  if (WaitForSingleObject(responder.get(), INFINITE) != WAIT_OBJECT_0) {
    success = false;
  }
  return success;
}
}  // namespace

int main(int argc, char* argv[]) {
  absl::ParseCommandLine(argc, argv);
  const bool request_period = absl::GetFlag(FLAGS_request_timer_resolution);
  const bool honor_resolution = absl::GetFlag(FLAGS_honor_timer_resolution);
  if (honor_resolution) {
    PROCESS_POWER_THROTTLING_STATE policy{};
    policy.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    policy.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    if (!Succeeded(
            SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                                  &policy, sizeof(policy)),
            "Honor timer resolution")) {
      return 1;
    }
  }
  TimerPeriod period(request_period);
  if (!period.acquired()) {
    std::fprintf(stderr, "Request timer period failed\n");
    return 1;
  }
  LARGE_INTEGER frequency{};
  if (!Succeeded(QueryPerformanceFrequency(&frequency),
                 "Query QPC frequency")) {
    return 1;
  }
  const DWORD priority_class = GetPriorityClass(GetCurrentProcess());
  const int thread_priority = GetThreadPriority(GetCurrentThread());
  MEMORY_PRIORITY_INFORMATION memory_priority{};
  PROCESS_POWER_THROTTLING_STATE power_policy{};
  power_policy.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  if (priority_class == 0 || thread_priority == THREAD_PRIORITY_ERROR_RETURN ||
      !Succeeded(
          GetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority,
                                &memory_priority, sizeof(memory_priority)),
          "Query memory priority") ||
      !Succeeded(
          GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                                &power_policy, sizeof(power_policy)),
          "Query power policy")) {
    return 1;
  }
  DWORD initial_handles = 0;
  if (!Succeeded(GetProcessHandleCount(GetCurrentProcess(), &initial_handles),
                 "Count initial handles")) {
    return 1;
  }
  Samples events{};
  const auto start_reference = Reference();
  if (!Events(&events)) {
    return 1;
  }
  std::array<TimerGroup, 8> groups{};
  size_t index = 0;
  for (const bool high_resolution : {true, false}) {
    for (const int milliseconds : {1, 2, 10, 20}) {
      auto& group = groups[index++];
      group.high_resolution = high_resolution;
      group.milliseconds = milliseconds;
      if (!Timers(frequency.QuadPart, &group)) {
        return 1;
      }
    }
  }
  DWORD final_handles = 0;
  const auto finish_reference = Reference();
  if (!Succeeded(GetProcessHandleCount(GetCurrentProcess(), &final_handles),
                 "Count final handles")) {
    return 1;
  }
  // Emit evidence after measurement so log I/O cannot wake measured waits.
  std::printf(
      "{\"kind\":\"metadata\",\"pid\":%lu,\"tid\":%lu,\"qpc_frequency\":%lld,"
      "\"request_timer_resolution\":%s,\"honor_timer_resolution\":%s,"
      "\"priority_class\":%lu,\"thread_priority\":%d,\"memory_priority\":%lu,"
      "\"power_control_mask\":%lu,\"power_state_mask\":%lu}"
      "\n",
      GetCurrentProcessId(), GetCurrentThreadId(),
      static_cast<long long>(frequency.QuadPart),
      request_period ? "true" : "false", honor_resolution ? "true" : "false",
      priority_class, thread_priority, memory_priority.MemoryPriority,
      power_policy.ControlMask, power_policy.StateMask);
  for (const auto& reference : {start_reference, finish_reference}) {
    std::printf(
        "{\"kind\":\"clock_reference\",\"before_qpc\":%lld,\"after_qpc\":%lld,"
        "\"utc_filetime\":%llu}\n",
        static_cast<long long>(reference.before),
        static_cast<long long>(reference.after),
        static_cast<unsigned long long>(reference.utc));
  }
  Report("event_round_trip", 0, frequency.QuadPart, events);
  for (const auto& group : groups) {
    ReportTimers(frequency.QuadPart, group);
  }
  std::printf("{\"kind\":\"handles\",\"before\":%lu,\"after\":%lu}\n",
              initial_handles, final_handles);
  return 0;
}
