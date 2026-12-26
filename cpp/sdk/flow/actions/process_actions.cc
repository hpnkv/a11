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

#include "sdk/flow/actions/process_actions.h"

#include <algorithm>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <nlohmann/json.hpp>

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/nodes/async_node.h"
#include "a11/process/process.h"
#include "a11/process/terminal.h"
#include "sdk/flow/actions/options.h"
#include "sdk/flow/actions/paths.h"
#include "sdk/flow/actions/policy.h"
#include "sdk/flow/actions/ports.h"
#include "sdk/flow/actions/sandbox.h"
#include "sdk/flow/actions/stop.h"
#include "thread/concurrency.h"
#include "thread/select.h"

namespace a11::sdk::flow {
namespace {

using ::a11::actions::Action;
using ::a11::actions::ActionHandler;
using ::a11::actions::ActionSchema;
using ::a11::nodes::AsyncNode;

#if defined(_WIN32)
constexpr int kKillSignal = 9;
#else
constexpr int kKillSignal = SIGKILL;
#endif

constexpr std::size_t kPipeChunkBytes = 64 * 1024;

/// Portable signal names accepted by a control command.
std::optional<int> SignalNamed(std::string_view name) {
  const std::string upper = absl::AsciiStrToUpper(
      absl::StartsWith(name, "SIG") ? name.substr(3) : name);
  if (upper == "TERM") {
    return SIGTERM;
  }
  if (upper == "KILL") {
    return kKillSignal;
  }
  if (upper == "INT") {
    return SIGINT;
  }
#if !defined(_WIN32)
  if (upper == "HUP") {
    return SIGHUP;
  }
  if (upper == "QUIT") {
    return SIGQUIT;
  }
  if (upper == "USR1") {
    return SIGUSR1;
  }
  if (upper == "USR2") {
    return SIGUSR2;
  }
  if (upper == "CONT") {
    return SIGCONT;
  }
#endif
  return std::nullopt;
}

std::string SignalName(int number) {
  switch (number) {
    case SIGTERM:
      return "SIGTERM";
    case kKillSignal:
      return "SIGKILL";
    case SIGINT:
      return "SIGINT";
#if !defined(_WIN32)
    case SIGHUP:
      return "SIGHUP";
    case SIGQUIT:
      return "SIGQUIT";
#endif
    case SIGSEGV:
      return "SIGSEGV";
#if !defined(_WIN32)
    case SIGBUS:
      return "SIGBUS";
#endif
    case SIGABRT:
      return "SIGABRT";
    case SIGFPE:
      return "SIGFPE";
    case SIGILL:
      return "SIGILL";
#if !defined(_WIN32)
    case SIGPIPE:
      return "SIGPIPE";
    case SIGUSR1:
      return "SIGUSR1";
    case SIGUSR2:
      return "SIGUSR2";
#endif
    default:
      return absl::StrCat("signal ", number);
  }
}

// ---------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------

struct SpawnSettings {
  std::string cwd;
  std::vector<std::pair<std::string, std::string>> environment;
  bool clear_environment = false;
  absl::Duration grace = absl::Seconds(5);
  std::uint64_t max_output_bytes = 0;
  std::uint64_t max_output_lines = 0;
};

absl::StatusOr<SpawnSettings> ReadSpawnSettings(const Options& options,
                                                const ProcessPolicy& policy) {
  SpawnSettings settings;
  ABSL_ASSIGN_OR_RETURN(settings.cwd, options.String("cwd", ""));
  ABSL_ASSIGN_OR_RETURN(
      settings.clear_environment,
      options.Bool("clear_environment", !policy.inherit_environment));
  ABSL_ASSIGN_OR_RETURN(settings.grace,
                        options.Duration("grace", absl::Seconds(5)));
  ABSL_ASSIGN_OR_RETURN(settings.max_output_bytes,
                        options.Bytes("max_output_bytes", 0));
  ABSL_ASSIGN_OR_RETURN(settings.max_output_lines,
                        options.Bytes("max_output_lines", 0));
  if (!policy.inherit_environment && !settings.clear_environment) {
    // The option may narrow the policy and never widen it.
    settings.clear_environment = true;
  }
  if (options.Has("environment")) {
    const nlohmann::json& value = options.json().at("environment");
    if (!value.is_object()) {
      return absl::InvalidArgumentError(
          "options.environment must be an object of names to values");
    }
    for (const auto& [name, entry] : value.items()) {
      if (!entry.is_string()) {
        return absl::InvalidArgumentError(
            absl::StrCat("options.environment.", name, " must be a string"));
      }
      std::string text = entry.get<std::string>();
      if (name.empty() || absl::StrContains(name, '=') ||
          absl::StrContains(name, '\0') || absl::StrContains(text, '\0')) {
        return absl::InvalidArgumentError(
            "environment names must be nonempty and contain neither '=' nor "
            "NUL; environment values must not contain NUL");
      }
      settings.environment.emplace_back(name, std::move(text));
    }
  }
  return settings;
}

absl::StatusOr<std::vector<std::string>> ReadArguments(
    const std::shared_ptr<Action>& action) {
  std::vector<std::string> arguments;
  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> value,
                        ReadJsonInput(action, "arguments"));
  if (!value.has_value() || value->is_null()) {
    return arguments;
  }
  if (value->is_string()) {
    // Treat this as one argument, not a command line; do not split on spaces.
    // splitting is how a filename with a space in it becomes two arguments and
    // a flow that meant one thing runs another.
    arguments.push_back(value->get<std::string>());
    return arguments;
  }
  if (!value->is_array()) {
    return absl::InvalidArgumentError(
        "arguments must be a list of strings, one per argument");
  }
  arguments.reserve(value->size());
  for (const nlohmann::json& element : *value) {
    if (element.is_string()) {
      arguments.push_back(element.get<std::string>());
    } else if (element.is_number() || element.is_boolean()) {
      arguments.push_back(element.dump());  // `8` for `-j8` is ordinary enough
    } else {
      return absl::InvalidArgumentError(
          "each argument must be a string, a number or a boolean");
    }
  }
  return arguments;
}

// Action ports retain their existing line/byte semantics. The native resource
// owns launch, bounded pipes, exit notification and cleanup, without JSON.
struct ChildSlot {
  thread::Mutex mutex;
  std::weak_ptr<process::Process> child ABSL_GUARDED_BY(mutex);
  thread::PermanentEvent started;
};

struct TerminalSlot {
  thread::Mutex mutex;
  std::weak_ptr<process::Terminal> child ABSL_GUARDED_BY(mutex);
  thread::PermanentEvent started;
};

template <typename T>
std::shared_ptr<thread::PermanentEvent> WhenReady(const Future<T>& future) {
  auto event = std::make_shared<thread::PermanentEvent>();
  future.OnReady([event](const absl::StatusOr<T>&) { event->Notify(); });
  return event;
}

struct OutputStream {
  Future<std::string> pending;
  std::shared_ptr<thread::PermanentEvent> ready;
  Sink bytes;
  LineSplitter lines;
  bool open = true;
};

absl::Status RunSpawnProcess(const std::shared_ptr<Action>& action,
                             const CapabilitiesPtr& capabilities) {
  const ProcessPolicy& policy = capabilities->process;

  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> raw_options,
                        ReadJsonInput(action, "options"));
  ABSL_ASSIGN_OR_RETURN(
      const Options options,
      Options::Parse(raw_options.has_value() ? &*raw_options : nullptr));
  ABSL_ASSIGN_OR_RETURN(const std::vector<std::string> omitted, options.Omit());
  ABSL_ASSIGN_OR_RETURN(SpawnSettings settings,
                        ReadSpawnSettings(options, policy));
  ABSL_ASSIGN_OR_RETURN(const std::string requested,
                        ReadRequiredTextInput(action, "program"));
  ABSL_ASSIGN_OR_RETURN(const std::string program,
                        ResolveProgram(policy, requested));
  ABSL_ASSIGN_OR_RETURN(const std::vector<std::string> arguments,
                        ReadArguments(action));
  for (const std::string& argument : arguments) {
    if (absl::StrContains(argument, '\0')) {
      return absl::InvalidArgumentError(
          "process arguments must not contain NUL");
    }
  }
  if (!settings.cwd.empty()) {
    // A working directory is a path, so it answers to the filesystem policy
    // like any other -- otherwise `cwd` would be the way around it.
    ABSL_ASSIGN_OR_RETURN(const std::filesystem::path resolved,
                          ResolvePath(capabilities->filesystem, settings.cwd,
                                      /*for_write=*/false));
    settings.cwd = internal::PathUtf8(resolved);
  }
  if (policy.max_seconds > 0) {
    const absl::Duration cap = absl::Seconds(policy.max_seconds);
    if (settings.grace > cap) {
      settings.grace = cap;
    }
  }

  ABSL_ASSIGN_OR_RETURN(OutputPorts outputs, OpenOutputs(action, options));

  // The pid is not known until after the fork, and a control command naming a
  // signal may arrive before then. Shared, so the watcher can wait for one.
  auto child_slot = std::make_shared<ChildSlot>();
  ABSL_ASSIGN_OR_RETURN(
      const std::shared_ptr<StopSignal> stop,
      StopSignal::Create(
          action, kControlPort,
          [child_slot](const nlohmann::json& command) -> absl::Status {
            if (!command.is_object() || !command.contains("command") ||
                command.at("command") != "signal") {
              return absl::InvalidArgumentError(absl::StrCat(
                  "spawn_process takes {\"command\": \"stop\"} and "
                  "{\"command\": \"signal\", \"signal\": \"TERM\"}; got ",
                  command.dump()));
            }
            const std::string name = command.contains("signal")
                                         ? command.at("signal").dump()
                                         : std::string("\"TERM\"");
            const std::optional<int> number = SignalNamed(
                command.contains("signal") && command.at("signal").is_string()
                    ? command.at("signal").get<std::string>()
                    : "TERM");
            if (!number.has_value()) {
              return absl::InvalidArgumentError(
                  absl::StrCat("no signal called ", name));
            }
            std::shared_ptr<process::Process> child;
            {
              thread::MutexLock lock(&child_slot->mutex);
              child = child_slot->child.lock();
            }
            if (!child) {
              return absl::FailedPreconditionError(
                  "There is no process to signal yet");
            }
            return child->Signal(*number);
          }));

  const auto give_up = [&](const absl::Status& reason) -> absl::Status {
    child_slot->started.Notify();
    stop->Join();
    outputs.Abort(reason).IgnoreError();
    return reason;
  };

  ABSL_ASSIGN_OR_RETURN(const auto stdin_node, action->GetInput("stdin"));
  auto sandbox = Sandbox::Prepare(*capabilities, program);
  if (!sandbox.ok()) {
    return give_up(sandbox.status());
  }
  if (const auto written =
          outputs["sandbox"].PutOnlyText((*sandbox)->Describe());
      !written.ok()) {
    return give_up(written);
  }
  process::Options launch{
      .program = (*sandbox)->WrapProgram(program),
      .arguments = (*sandbox)->WrapCommand(program, arguments),
      .cwd = std::move(settings.cwd),
      .environment = std::move(settings.environment),
      .clear_environment = settings.clear_environment};
  process::ChildSetup setup;
  setup.restriction = (*sandbox)->restriction();
  if ((*sandbox)->kind() == SandboxKind::kLandlock) {
    setup.context = sandbox->get();
    setup.apply = [](const void* context) {
      return static_cast<const Sandbox*>(context)->Apply();
    };
  }
  if (stop->stopped()) {
    return give_up(stop->Check());
  }
  auto started = process::Process::CreateShared(launch, setup);
  if (!started.ok()) {
    return give_up(started.status());
  }
  const std::shared_ptr<process::Process> child = std::move(*started);
  {
    thread::MutexLock lock(&child_slot->mutex);
    child_slot->child = child;
  }
  child_slot->started.Notify();
  if (const auto written = outputs["pid"].PutOnly(nlohmann::json(child->pid()));
      !written.ok()) {
    return give_up(written);
  }

  // Input and output suspend independently. A blocked native write retains at
  // most one 64 KiB chunk; shutdown closes the endpoint before joining its fiber.
  const Task feeder = SubmitTask([stdin_node, child, stop]() -> absl::Status {
    while (!stop->stopped()) {
      auto chunk = stdin_node->NextChunk().Await();
      if (!chunk.ok() || !chunk->has_value() || (*chunk)->IsNull()) {
        break;
      }
      auto bytes = BytesOfChunk(**chunk);
      if (!bytes.ok()) {
        break;
      }
      size_t at = 0;
      while (at < bytes->size()) {
        const size_t count = std::min(kPipeChunkBytes, bytes->size() - at);
        if (!child->WriteStdin(bytes->substr(at, count)).Await().ok()) {
          child->CloseStdin();
          return absl::OkStatus();  // Early stdin closure (e.g. head) is valid.
        }
        at += count;
      }
    }
    child->CloseStdin();
    return absl::OkStatus();
  });
  const auto feeder_ready = WhenReady(feeder);
  OutputStream streams[2] = {{.pending = child->ReadStdout(),
                              .ready = {},
                              .bytes = outputs["stdout"],
                              .lines = LineSplitter(outputs["stdout_lines"]),
                              .open = true},
                             {.pending = child->ReadStderr(),
                              .ready = {},
                              .bytes = outputs["stderr"],
                              .lines = LineSplitter(outputs["stderr_lines"]),
                              .open = true}};
  for (auto& stream : streams) {
    stream.ready = WhenReady(stream.pending);
  }

  absl::Status trouble = absl::OkStatus();
  std::uint64_t produced = 0;
  std::uint64_t output_lines = 0;
  bool line_limit_reached = false;
  bool output_truncated = false;
  bool termed = false;
  absl::Time term_at = absl::InfiniteFuture();
  bool killed = false;
  const auto terminate = [&] {
    if (!termed) {
      termed = true;
      term_at = absl::Now();
      child->Signal(SIGTERM).IgnoreError();
      stdin_node->CancelReader();
      child->CloseStdin();
    }
  };
  const auto escalate = [&] {
    if (termed && !killed && absl::Now() >= term_at + settings.grace) {
      child->Signal(kKillSignal).IgnoreError();
      killed = true;
    }
  };
  while ((streams[0].open || streams[1].open) && trouble.ok()) {
    if (stop->stopped() || thread::Cancelled()) {
      terminate();
    }
    escalate();
    const auto deadline =
        termed && !killed ? term_at + settings.grace : absl::InfiniteFuture();
    const int selected = thread::SelectUntil(
        deadline, {termed ? thread::NonSelectableCase() : stop->OnStop(),
                   termed ? thread::NonSelectableCase() : thread::OnCancel(),
                   streams[0].open ? streams[0].ready->OnEvent()
                                   : thread::NonSelectableCase(),
                   streams[1].open ? streams[1].ready->OnEvent()
                                   : thread::NonSelectableCase()});
    if (selected < 2) {
      continue;
    }
    const auto index = static_cast<size_t>(selected - 2);
    OutputStream* stream = &streams[index];
    auto read =
        stream->pending.Await();  // Ready; cancellation cannot discard it.
    if (!read.ok()) {
      trouble = read.status();
      break;
    }
    if (read->empty()) {
      stream->open = false;
      trouble = stream->lines.Flush();
      continue;
    }
    const std::string_view piece(*read);
    if (line_limit_reached) {
      output_truncated = true;
      if (!termed) {
        termed = true;
        term_at = absl::Now();
        child->Signal(SIGTERM).IgnoreError();
        stdin_node->CancelReader();
        child->CloseStdin();
      }
      stream->pending = index == 0 ? child->ReadStdout() : child->ReadStderr();
      stream->ready = WhenReady(stream->pending);
      continue;
    }
    std::string_view visible = piece;
    if (settings.max_output_lines != 0) {
      std::size_t at = 0;
      while (at < piece.size() && output_lines < settings.max_output_lines) {
        const std::size_t newline = piece.find('\n', at);
        if (newline == std::string_view::npos) {
          break;
        }
        ++output_lines;
        at = newline + 1;
      }
      if (output_lines >= settings.max_output_lines) {
        line_limit_reached = true;
        visible = piece.substr(0, at);
        output_truncated = true;
        if (!termed) {
          termed = true;
          term_at = absl::Now();
          child->Signal(SIGTERM).IgnoreError();
          stdin_node->CancelReader();
          child->CloseStdin();
        }
      }
    }
    produced += visible.size();
    if (settings.max_output_bytes != 0 &&
        produced > settings.max_output_bytes) {
      trouble = absl::ResourceExhaustedError(absl::StrCat(
          "the process produced more than the ", settings.max_output_bytes,
          " bytes of output this call allows"));
      break;
    }
    if (const absl::Status written =
            stream->bytes.PutBytes(std::string(visible));
        !written.ok()) {
      trouble = written;
      break;
    }
    if (const absl::Status written = stream->lines.Feed(visible);
        !written.ok()) {
      trouble = written;
      break;
    }
    stream->pending = index == 0 ? child->ReadStdout() : child->ReadStderr();
    stream->ready = WhenReady(stream->pending);
  }

  if (!trouble.ok()) {
    child->Signal(kKillSignal).IgnoreError();
  }
  stdin_node->CancelReader();
  child->CloseStdin();
  // Explicit readiness waits complete cleanup even on a cancelled owner fiber.
  // Future::Await by itself must remain cancellable for ordinary consumers.
  thread::Select({feeder_ready->OnEvent()});
  feeder.Await().IgnoreError();
  const auto exit_future = child->Wait();
  const auto exit_ready = WhenReady(exit_future);
  while (!exit_ready->HasBeenNotified()) {
    if (stop->stopped() || thread::Cancelled()) {
      terminate();
    }
    escalate();
    thread::SelectUntil(
        termed && !killed ? term_at + settings.grace : absl::InfiniteFuture(),
        {exit_ready->OnEvent(),
         termed ? thread::NonSelectableCase() : stop->OnStop(),
         termed ? thread::NonSelectableCase() : thread::OnCancel()});
  }
  const auto exit = exit_future.Await();
  stop->Join();
  if (!trouble.ok()) {
    outputs.Abort(trouble).IgnoreError();
    return trouble;
  }
  if (!exit.ok()) {
    outputs.Abort(exit.status()).IgnoreError();
    return exit.status();
  }
  ABSL_RETURN_IF_ERROR(
      outputs["exit_code"].PutOnly(nlohmann::json(exit->code)));
  ABSL_RETURN_IF_ERROR(outputs["signal"].PutOnly(
      exit->signal == 0 ? nlohmann::json()
                        : nlohmann::json(SignalName(exit->signal))));
  ABSL_RETURN_IF_ERROR(
      outputs["output_truncated"].PutOnly(nlohmann::json(output_truncated)));
  ABSL_RETURN_IF_ERROR(outputs["usage"].PutOnly(
      nlohmann::json{{"user_ms", exit->user_ms},
                     {"system_ms", exit->system_ms},
                     {"max_rss_bytes", exit->max_rss_bytes},
                     {"output_bytes", produced}}));

  // Publish terminal values before reporting a deadline or cancellation.
  absl::Status ended = outputs.Finish();
  if (const absl::Status stopped = stop->Check(); !stopped.ok()) {
    return stopped;
  }
  // Nonzero program exit remains an action result.
  return ended;
}

/// One shape, so the policy lives in the handler rather than in an option.
ActionHandler MakeHandler(CapabilitiesPtr capabilities) {
  return
      [capabilities = std::move(capabilities)](std::shared_ptr<Action> action) {
        return a11::SubmitTask(
            [capabilities, action = std::move(action)]() -> absl::Status {
              if (capabilities == nullptr) {
                return absl::FailedPreconditionError(
                    "this action was registered without a policy");
              }
              return RunSpawnProcess(action, capabilities);
            });
      };
}

absl::Status RunSpawnTerminal(const std::shared_ptr<Action>& action,
                              const CapabilitiesPtr& capabilities) {
  const ProcessPolicy& policy = capabilities->process;

  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> raw_options,
                        ReadJsonInput(action, "options"));
  ABSL_ASSIGN_OR_RETURN(
      const Options options,
      Options::Parse(raw_options.has_value() ? &*raw_options : nullptr));
  ABSL_ASSIGN_OR_RETURN(SpawnSettings settings,
                        ReadSpawnSettings(options, policy));
  ABSL_ASSIGN_OR_RETURN(const std::int64_t columns,
                        options.IntInRange("columns", 80, 1, 32767));
  ABSL_ASSIGN_OR_RETURN(const std::int64_t rows,
                        options.IntInRange("rows", 24, 1, 32767));
  ABSL_ASSIGN_OR_RETURN(const std::string requested,
                        ReadRequiredTextInput(action, "program"));
  ABSL_ASSIGN_OR_RETURN(const std::string program,
                        ResolveProgram(policy, requested));
  ABSL_ASSIGN_OR_RETURN(const std::vector<std::string> arguments,
                        ReadArguments(action));
  for (const std::string& argument : arguments) {
    if (absl::StrContains(argument, '\0')) {
      return absl::InvalidArgumentError(
          "terminal arguments must not contain NUL");
    }
  }
  if (!settings.cwd.empty()) {
    ABSL_ASSIGN_OR_RETURN(const std::filesystem::path resolved,
                          ResolvePath(capabilities->filesystem, settings.cwd,
                                      /*for_write=*/false));
    settings.cwd = internal::PathUtf8(resolved);
  }
  if (policy.max_seconds > 0) {
    const absl::Duration cap = absl::Seconds(policy.max_seconds);
    if (settings.grace > cap) {
      settings.grace = cap;
    }
  }

  ABSL_ASSIGN_OR_RETURN(OutputPorts outputs, OpenOutputs(action, options));

  auto child_slot = std::make_shared<TerminalSlot>();
  ABSL_ASSIGN_OR_RETURN(
      const std::shared_ptr<StopSignal> stop,
      StopSignal::Create(
          action, kControlPort,
          [child_slot](const nlohmann::json& command) -> absl::Status {
            if (!command.is_object() || !command.contains("command") ||
                !command.at("command").is_string()) {
              return absl::InvalidArgumentError(absl::StrCat(
                  "spawn_terminal takes {\"command\": \"stop\"}, "
                  "{\"command\": \"signal\", \"signal\": \"TERM\"}, or "
                  "{\"command\": \"resize\", \"columns\": 80, \"rows\": 24}; "
                  "got ",
                  command.dump()));
            }
            const std::string verb = command.at("command").get<std::string>();
            if (!child_slot->started.HasBeenNotified()) {
              thread::Select(
                  {child_slot->started.OnEvent(), thread::OnCancel()});
            }
            std::shared_ptr<process::Terminal> child;
            {
              thread::MutexLock lock(&child_slot->mutex);
              child = child_slot->child.lock();
            }
            if (!child) {
              return absl::FailedPreconditionError(
                  "There is no terminal process yet");
            }
            if (verb == "resize") {
              if (!command.contains("columns") ||
                  !command.at("columns").is_number_integer() ||
                  !command.contains("rows") ||
                  !command.at("rows").is_number_integer()) {
                return absl::InvalidArgumentError(
                    "resize requires integer columns and rows");
              }
              const auto cols = command.at("columns").get<std::int64_t>();
              const auto lines = command.at("rows").get<std::int64_t>();
              if (cols < 1 || cols > 32767 || lines < 1 || lines > 32767) {
                return absl::InvalidArgumentError(
                    "resize columns and rows must be between 1 and 32767");
              }
              return child->Resize(process::TerminalSize{
                  .columns = static_cast<std::uint16_t>(cols),
                  .rows = static_cast<std::uint16_t>(lines)});
            }
            if (verb != "signal") {
              return absl::InvalidArgumentError(absl::StrCat(
                  "spawn_terminal takes stop, signal, or resize; got ",
                  command.dump()));
            }
            const std::string name = command.contains("signal")
                                         ? command.at("signal").dump()
                                         : std::string("\"TERM\"");
            const std::optional<int> number = SignalNamed(
                command.contains("signal") && command.at("signal").is_string()
                    ? command.at("signal").get<std::string>()
                    : "TERM");
            if (!number.has_value()) {
              return absl::InvalidArgumentError(
                  absl::StrCat("no signal called ", name));
            }
            return child->Signal(*number);
          }));

  const auto give_up = [&](const absl::Status& reason) -> absl::Status {
    child_slot->started.Notify();
    stop->Join();
    outputs.Abort(reason).IgnoreError();
    return reason;
  };

  ABSL_ASSIGN_OR_RETURN(const auto stdin_node, action->GetInput("stdin"));
  auto sandbox = Sandbox::Prepare(*capabilities, program);
  if (!sandbox.ok()) {
    return give_up(sandbox.status());
  }
  if (const auto written =
          outputs["sandbox"].PutOnlyText((*sandbox)->Describe());
      !written.ok()) {
    return give_up(written);
  }
  process::TerminalOptions launch{
      .program = (*sandbox)->WrapProgram(program),
      .arguments = (*sandbox)->WrapCommand(program, arguments),
      .cwd = std::move(settings.cwd),
      .environment = std::move(settings.environment),
      .clear_environment = settings.clear_environment,
      .size = {.columns = static_cast<std::uint16_t>(columns),
               .rows = static_cast<std::uint16_t>(rows)}};
  process::ChildSetup setup;
  setup.restriction = (*sandbox)->restriction();
  if ((*sandbox)->kind() == SandboxKind::kLandlock) {
    setup.context = sandbox->get();
    setup.apply = [](const void* context) {
      return static_cast<const Sandbox*>(context)->Apply();
    };
  }
  if (stop->stopped()) {
    return give_up(stop->Check());
  }
  auto started = process::Terminal::CreateShared(launch, setup);
  if (!started.ok()) {
    return give_up(started.status());
  }
  const std::shared_ptr<process::Terminal> child = std::move(*started);
  {
    thread::MutexLock lock(&child_slot->mutex);
    child_slot->child = child;
  }
  child_slot->started.Notify();
  if (const auto written = outputs["pid"].PutOnly(nlohmann::json(child->pid()));
      !written.ok()) {
    return give_up(written);
  }

  const Task feeder = SubmitTask([stdin_node, child, stop]() -> absl::Status {
    while (!stop->stopped()) {
      auto chunk = stdin_node->NextChunk().Await();
      if (!chunk.ok() || !chunk->has_value() || (*chunk)->IsNull()) {
        break;
      }
      auto bytes = BytesOfChunk(**chunk);
      if (!bytes.ok()) {
        break;
      }
      size_t at = 0;
      while (at < bytes->size()) {
        const size_t count = std::min(kPipeChunkBytes, bytes->size() - at);
        if (!child->Write(bytes->substr(at, count)).Await().ok()) {
          return absl::OkStatus();
        }
        at += count;
      }
    }
    return absl::OkStatus();
  });
  const auto feeder_ready = WhenReady(feeder);

  Future<std::string> pending_read = child->Read();
  auto read_ready = WhenReady(pending_read);
  bool open = true;
  absl::Status trouble = absl::OkStatus();
  std::uint64_t produced = 0;
  bool termed = false;
  absl::Time term_at = absl::InfiniteFuture();
  bool killed = false;
  const auto terminate = [&] {
    if (!termed) {
      termed = true;
      term_at = absl::Now();
      child->Signal(SIGTERM).IgnoreError();
      stdin_node->CancelReader();
    }
  };
  const auto escalate = [&] {
    if (termed && !killed && absl::Now() >= term_at + settings.grace) {
      child->Signal(kKillSignal).IgnoreError();
      killed = true;
    }
  };
  while (open && trouble.ok()) {
    if (stop->stopped() || thread::Cancelled()) {
      terminate();
    }
    escalate();
    const auto deadline =
        termed && !killed ? term_at + settings.grace : absl::InfiniteFuture();
    const int selected = thread::SelectUntil(
        deadline, {termed ? thread::NonSelectableCase() : stop->OnStop(),
                   termed ? thread::NonSelectableCase() : thread::OnCancel(),
                   read_ready->OnEvent()});
    if (selected < 2) {
      continue;
    }
    auto read = pending_read.Await();
    if (!read.ok()) {
      trouble = read.status();
      break;
    }
    if (read->empty()) {
      open = false;
      continue;
    }
    produced += read->size();
    if (settings.max_output_bytes != 0 &&
        produced > settings.max_output_bytes) {
      trouble = absl::ResourceExhaustedError(absl::StrCat(
          "the terminal produced more than the ", settings.max_output_bytes,
          " bytes of output this call allows"));
      break;
    }
    if (const absl::Status written =
            outputs["output"].PutBytes(std::move(*read));
        !written.ok()) {
      trouble = written;
      break;
    }
    pending_read = child->Read();
    read_ready = WhenReady(pending_read);
  }

  if (!trouble.ok()) {
    child->Signal(kKillSignal).IgnoreError();
  }
  stdin_node->CancelReader();
  thread::Select({feeder_ready->OnEvent()});
  feeder.Await().IgnoreError();
  const auto exit_future = child->Wait();
  const auto exit_ready = WhenReady(exit_future);
  while (!exit_ready->HasBeenNotified()) {
    if (stop->stopped() || thread::Cancelled()) {
      terminate();
    }
    escalate();
    thread::SelectUntil(
        termed && !killed ? term_at + settings.grace : absl::InfiniteFuture(),
        {exit_ready->OnEvent(),
         termed ? thread::NonSelectableCase() : stop->OnStop(),
         termed ? thread::NonSelectableCase() : thread::OnCancel()});
  }
  const auto exit = exit_future.Await();
  stop->Join();
  if (!trouble.ok()) {
    outputs.Abort(trouble).IgnoreError();
    return trouble;
  }
  if (!exit.ok()) {
    outputs.Abort(exit.status()).IgnoreError();
    return exit.status();
  }
  ABSL_RETURN_IF_ERROR(
      outputs["exit_code"].PutOnly(nlohmann::json(exit->code)));
  ABSL_RETURN_IF_ERROR(outputs["signal"].PutOnly(
      exit->signal == 0 ? nlohmann::json()
                        : nlohmann::json(SignalName(exit->signal))));
  ABSL_RETURN_IF_ERROR(outputs["usage"].PutOnly(
      nlohmann::json{{"user_ms", exit->user_ms},
                     {"system_ms", exit->system_ms},
                     {"max_rss_bytes", exit->max_rss_bytes},
                     {"output_bytes", produced}}));
  absl::Status ended = outputs.Finish();
  if (const absl::Status stopped = stop->Check(); !stopped.ok()) {
    return stopped;
  }
  return ended;
}

ActionHandler MakeTerminalHandler(CapabilitiesPtr capabilities) {
  return
      [capabilities = std::move(capabilities)](std::shared_ptr<Action> action) {
        return a11::SubmitTask(
            [capabilities, action = std::move(action)]() -> absl::Status {
              if (capabilities == nullptr) {
                return absl::FailedPreconditionError(
                    "this action was registered without a policy");
              }
              return RunSpawnTerminal(action, capabilities);
            });
      };
}

}  // namespace

ActionSchema SpawnProcessSchema() {
  ActionSchema schema;
  schema.name = std::string(kSpawnProcessAction);
  schema.description =
      "Run a program with separate standard output and error streams, each "
      "available as bytes or lines. Emits `pid` when the process starts. A "
      "nonzero exit appears on `exit_code` without failing the action. "
      "Cancellation sends SIGTERM, waits `options.grace`, then sends SIGKILL. "
      "Connect `stdin` directly to a byte stream and bound output lines "
      "before forwarding them.";
  schema.inputs.emplace("program",
                        Port("program", kTextPlain, "The program to run.",
                             /*required=*/true, /*unary=*/true));
  schema.inputs.emplace(
      "arguments",
      Port(
          "arguments", JsonType(),
          "The arguments, one per element. A single string is one argument and "
          "is not split on spaces -- splitting is how a path with a space in "
          "it becomes two arguments.",
          /*required=*/false, /*unary=*/true));
  schema.inputs.emplace(
      "stdin",
      Port("stdin", kOctetStream,
           "What to write to the program's standard input, in order. Closed "
           "when the stream ends, which is what a program reading to EOF waits "
           "for. A program that stops reading early is not an error. In Flow, "
           "connect an upstream byte output directly to `process.stdin`.",
           /*required=*/false, /*unary=*/false));
  schema.inputs.emplace(
      "options",
      Port(
          "options", JsonType(),
          "All optional: cwd (checked against the same filesystem policy as "
          "any other path), environment (an object of names to values), "
          "clear_environment, grace (how long SIGTERM is given before SIGKILL, "
          "default 5s), max_output_bytes, max_output_lines (stop after this "
          "many combined stdout/stderr lines), and omit -- output port names "
          "to close immediately rather than write.",
          /*required=*/false, /*unary=*/true));
  schema.inputs.emplace(
      std::string(kControlPort),
      Port(
          kControlPort, JsonType(),
          "Control commands: {\"command\": \"stop\"} to wind the process "
          "down, or {\"command\": \"signal\", \"signal\": \"HUP\"} to send one "
          "of TERM, KILL, INT, HUP, QUIT, USR1, USR2 or CONT to the process "
          "group.",
          /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "pid",
      Port("pid", "integer", "The process id, written as soon as there is one.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "stdout", Port("stdout", kOctetStream, "Standard output, as it arrives.",
                     /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "stdout_lines",
      Port("stdout_lines", kTextPlain,
           "Standard output, one value per line, without its line ending.",
           /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "stderr", Port("stderr", kOctetStream,
                     "Standard error, as it arrives, and never mixed into "
                     "standard output.",
                     /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "stderr_lines",
      Port("stderr_lines", kTextPlain,
           "Standard error, one value per line, without its line ending.",
           /*required=*/false, /*unary=*/false));
  // Named `exit_code` rather than `status` because Flow reads `x.status` as the
  // outcome of the step called `x`, whatever ports it declares.
  schema.outputs.emplace(
      "exit_code",
      Port("exit_code", "integer",
           "The exit code, or 128 plus the signal number when it was killed.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "signal",
      Port("signal", kTextPlain,
           "The name of the signal that ended it, or nothing when it exited of "
           "its own accord.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "output_truncated",
      Port("output_truncated", "boolean",
           "Whether max_output_lines stopped the process at its line bound.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "usage",
      Port("usage", JsonType(),
           "{user_ms, system_ms, max_rss_bytes, output_bytes} once it has "
           "finished.",
           /*required=*/false, /*unary=*/true));
  // Reported rather than assumed.
  schema.outputs.emplace(
      "sandbox",
      Port("sandbox", kTextPlain,
           "What confinement was applied to the child: a Landlock ruleset on "
           "Linux, a Seatbelt profile on macOS, or why neither was.",
           /*required=*/false, /*unary=*/true));
  AddDeadlineHeader(schema,
                    "The process is sent SIGTERM once it is reached, then "
                    "SIGKILL after options.grace, and the action fails with "
                    "deadline_exceeded.");
  return schema;
}

ActionHandler SpawnProcessHandler(CapabilitiesPtr capabilities) {
  return MakeHandler(std::move(capabilities));
}

ActionSchema SpawnTerminalSchema() {
  ActionSchema schema;
  schema.name = std::string(kSpawnTerminalAction);
  schema.description =
      "Run a program inside an owned native pseudoterminal (POSIX PTY on "
      "macOS/Linux, ConPTY on Windows). Emits `pid` on start and raw terminal "
      "bytes on `output`. Supports streaming binary `stdin` and "
      "`control_events` commands (`stop`, `signal`, and `resize`).";
  schema.inputs.emplace("program",
                        Port("program", kTextPlain, "The program to run.",
                             /*required=*/true, /*unary=*/true));
  auto arguments = Port(
      "arguments", JsonType(),
      "Arguments as a list of strings (or a single string, never shell-split).",
      /*required=*/false, /*unary=*/true);
  arguments.json_schema =
      R"({"oneOf":[{"type":"string"},{"type":"array","items":{"type":["string","number","boolean"]}}]})";
  schema.inputs.emplace("arguments", std::move(arguments));
  schema.inputs.emplace(
      "stdin",
      Port("stdin", kOctetStream,
           "Binary input bytes written to the pseudoterminal in order.",
           /*required=*/false, /*unary=*/false));
  auto options = Port(
      "options", JsonType(),
      "Optional cwd, environment, clear_environment, columns (default 80), "
      "rows (default 24), grace (default 5s), max_output_bytes, and omit.",
      /*required=*/false, /*unary=*/true);
  options.json_schema =
      R"({"type":"object","properties":{"cwd":{"type":"string"},"environment":{"type":"object","additionalProperties":{"type":"string"}},"clear_environment":{"type":"boolean"},"columns":{"type":"integer","minimum":1,"maximum":32767},"rows":{"type":"integer","minimum":1,"maximum":32767},"grace":{"type":["string","number"]},"max_output_bytes":{"type":"integer","minimum":0},"omit":{"type":"array","items":{"type":"string"}}},"additionalProperties":false})";
  schema.inputs.emplace("options", std::move(options));
  auto control =
      Port(kControlPort, JsonType(),
           "Control commands: {\"command\": \"stop\"}, "
           "{\"command\": \"signal\", \"signal\": \"TERM\"}, or "
           "{\"command\": \"resize\", \"columns\": 120, \"rows\": 40}.",
           /*required=*/false, /*unary=*/false);
  control.json_schema =
      R"({"type":"object","required":["command"],"properties":{"command":{"type":"string","enum":["stop","signal","resize"]},"signal":{"type":"string"},"columns":{"type":"integer","minimum":1,"maximum":32767},"rows":{"type":"integer","minimum":1,"maximum":32767}},"additionalProperties":false})";
  schema.inputs.emplace(std::string(kControlPort), std::move(control));
  schema.outputs.emplace(
      "pid",
      Port("pid", "integer", "The process id, written as soon as there is one.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "output", Port("output", kOctetStream, "Raw pseudoterminal output bytes.",
                     /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "exit_code",
      Port("exit_code", "integer",
           "The exit code, or 128 plus the signal number when killed.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace("signal",
                         Port("signal", kTextPlain,
                              "Signal name if killed, or empty on normal exit.",
                              /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "usage",
      Port("usage", JsonType(),
           "{user_ms, system_ms, max_rss_bytes, output_bytes} after exit.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "sandbox", Port("sandbox", kTextPlain,
                      "Confinement applied to the child, or why none was.",
                      /*required=*/false, /*unary=*/true));
  AddDeadlineHeader(schema,
                    "Sends SIGTERM on deadline, escalates to SIGKILL after "
                    "options.grace, and fails with deadline_exceeded.");
  return schema;
}

ActionHandler SpawnTerminalHandler(CapabilitiesPtr capabilities) {
  return MakeTerminalHandler(std::move(capabilities));
}

absl::Status RegisterProcessActions(actions::ActionRegistry& registry,
                                    CapabilitiesPtr capabilities) {
  if (capabilities == nullptr) {
    return absl::InvalidArgumentError("a policy is required");
  }
  if (!capabilities->process.enabled) {
    return absl::FailedPreconditionError(
        "the process policy is not enabled, so registering spawn_process would "
        "register an action that always refuses");
  }
  if (!capabilities->process.any_program &&
      capabilities->process.programs.empty()) {
    return absl::InvalidArgumentError(
        "the process policy names no programs and does not allow any, so "
        "nothing could ever be run; set programs, or set any_program");
  }
  ABSL_RETURN_IF_ERROR(registry.Register(std::string(kSpawnProcessAction),
                                         SpawnProcessSchema(),
                                         SpawnProcessHandler(capabilities)));
  return registry.Register(std::string(kSpawnTerminalAction),
                           SpawnTerminalSchema(),
                           SpawnTerminalHandler(std::move(capabilities)));
}

}  // namespace a11::sdk::flow
