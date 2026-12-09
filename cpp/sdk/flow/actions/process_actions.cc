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

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <paths.h>
#include <spawn.h>
#endif

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/nodes/async_node.h"
#include "sdk/flow/actions/options.h"
#include "sdk/flow/actions/policy.h"
#include "sdk/flow/actions/ports.h"
#include "sdk/flow/actions/sandbox.h"
#include "sdk/flow/actions/stop.h"
#include "thread/concurrency.h"

extern char** environ;

namespace a11::sdk::flow {
namespace {

using ::a11::actions::Action;
using ::a11::actions::ActionHandler;
using ::a11::actions::ActionSchema;
using ::a11::nodes::AsyncNode;

/// Poll interval for child output and cancellation: 50 ms.
constexpr int kPollMilliseconds = 50;
constexpr std::size_t kPipeChunkBytes = 64 * 1024;

/// Ignore SIGPIPE on first use so closed child stdin writes return EPIPE.
void IgnoreSigpipeOnce() {
  static const bool ignored = []() {
    // sigemptyset is a macro on some platforms, so it is called unqualified.
    struct sigaction previous{};
    if (::sigaction(SIGPIPE, nullptr, &previous) == 0 &&
        previous.sa_handler != SIG_DFL) {
      return true;  // Preserve an existing signal handler.
    }
    struct sigaction action{};
    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);
    return ::sigaction(SIGPIPE, &action, nullptr) == 0;
  }();
  (void)ignored;
}

absl::Status ErrnoStatus(int code, std::string_view what) {
  const std::string message = absl::StrCat(what, ": ", std::strerror(code));
  switch (code) {
    case ENOENT:
      return absl::NotFoundError(message);
    case EACCES:
    case EPERM:
      return absl::PermissionDeniedError(message);
    case EAGAIN:
    case EMFILE:
    case ENFILE:
    case ENOMEM:
      return absl::ResourceExhaustedError(message);
    default:
      return absl::UnavailableError(message);
  }
}

/// Portable signal names accepted by a control command.
std::optional<int> SignalNamed(std::string_view name) {
  const std::string upper = absl::AsciiStrToUpper(
      absl::StartsWith(name, "SIG") ? name.substr(3) : name);
  if (upper == "TERM") {
    return SIGTERM;
  }
  if (upper == "KILL") {
    return SIGKILL;
  }
  if (upper == "INT") {
    return SIGINT;
  }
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
  return std::nullopt;
}

std::string SignalName(int number) {
  switch (number) {
    case SIGTERM:
      return "SIGTERM";
    case SIGKILL:
      return "SIGKILL";
    case SIGINT:
      return "SIGINT";
    case SIGHUP:
      return "SIGHUP";
    case SIGQUIT:
      return "SIGQUIT";
    case SIGSEGV:
      return "SIGSEGV";
    case SIGBUS:
      return "SIGBUS";
    case SIGABRT:
      return "SIGABRT";
    case SIGFPE:
      return "SIGFPE";
    case SIGILL:
      return "SIGILL";
    case SIGPIPE:
      return "SIGPIPE";
    case SIGUSR1:
      return "SIGUSR1";
    case SIGUSR2:
      return "SIGUSR2";
    default:
      return absl::StrCat("signal ", number);
  }
}

/// A pipe whose ends close themselves. Both ends leak on an early return
/// otherwise, and a leaked pipe per failed spawn is a process that eventually
/// cannot spawn anything at all.
class Pipe {
 public:
  Pipe() = default;
  Pipe(const Pipe&) = delete;
  Pipe& operator=(const Pipe&) = delete;

  ~Pipe() {
    CloseRead();
    CloseWrite();
  }

  absl::Status Open() {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
      return ErrnoStatus(errno, "cannot create a pipe");
    }
    read_end_ = fds[0];
    write_end_ = fds[1];
    // So that neither end survives an exec in some *other* child spawned
    // concurrently. The ends this child needs are dup2'd, which clears the
    // flag.
    (void)::fcntl(read_end_, F_SETFD, FD_CLOEXEC);
    (void)::fcntl(write_end_, F_SETFD, FD_CLOEXEC);
    return absl::OkStatus();
  }

  [[nodiscard]] int read_end() const { return read_end_; }

  [[nodiscard]] int write_end() const { return write_end_; }

  /// Transfers the write descriptor to its caller, which closes it after use.
  int ReleaseWrite() {
    const int fd = write_end_;
    write_end_ = -1;
    return fd;
  }

  void CloseRead() {
    if (read_end_ >= 0) {
      ::close(read_end_);
      read_end_ = -1;
    }
  }

  void CloseWrite() {
    if (write_end_ >= 0) {
      ::close(write_end_);
      write_end_ = -1;
    }
  }

 private:
  int read_end_ = -1;
  int write_end_ = -1;
};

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
      if (name.empty() || name.find('=') != std::string::npos ||
          name.find('\0') != std::string::npos ||
          text.find('\0') != std::string::npos) {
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

// ---------------------------------------------------------------------------
// Spawning
// ---------------------------------------------------------------------------

/**
 * Builds child strings and pointer arrays before fork. The fork-to-exec path
 * uses only operations safe without other threads or allocator locks.
 */
class ChildPlan {
 public:
  ChildPlan(std::string_view program, const std::vector<std::string>& arguments,
            const SpawnSettings& settings) {
    argument_storage_.reserve(arguments.size() + 1);
    argument_storage_.emplace_back(program);
    for (const std::string& argument : arguments) {
      argument_storage_.push_back(argument);
    }
    argv_.reserve(argument_storage_.size() + 1);
    for (std::string& argument : argument_storage_) {
      argv_.push_back(argument.data());
    }
    argv_.push_back(nullptr);

    for (const auto& [name, value] : settings.environment) {
      environment_storage_.push_back(absl::StrCat(name, "=", value));
    }
    if (!settings.clear_environment) {
      for (char** entry = environ; entry != nullptr && *entry != nullptr;
           ++entry) {
        const std::string_view existing(*entry);
        const std::size_t equals = existing.find('=');
        const std::string_view name = equals == std::string_view::npos
                                          ? existing
                                          : existing.substr(0, equals);
        bool overridden = false;
        for (const auto& [set_name, unused] : settings.environment) {
          overridden = overridden || set_name == name;
        }
        if (!overridden) {
          environment_storage_.emplace_back(existing);
        }
      }
    }
    envp_.reserve(environment_storage_.size() + 1);
    for (std::string& entry : environment_storage_) {
      envp_.push_back(entry.data());
    }
    envp_.push_back(nullptr);
    cwd_ = settings.cwd;
  }

  /// Replaces the command with whatever entering the sandbox requires. Called
  /// before the fork, like everything else here.
  void WrapIn(const Sandbox& sandbox) {
    const std::string program = argument_storage_.front();
    const std::vector<std::string> rest(argument_storage_.begin() + 1,
                                        argument_storage_.end());
    const std::string wrapped_program = sandbox.WrapProgram(program);
    const std::vector<std::string> wrapped_arguments =
        sandbox.WrapCommand(program, rest);
    if (wrapped_program == program && wrapped_arguments.size() == rest.size()) {
      return;  // nothing to rewrite on this platform
    }
    argument_storage_.clear();
    argument_storage_.push_back(wrapped_program);
    for (const std::string& argument : wrapped_arguments) {
      argument_storage_.push_back(argument);
    }
    argv_.clear();
    argv_.reserve(argument_storage_.size() + 1);
    for (std::string& argument : argument_storage_) {
      argv_.push_back(argument.data());
    }
    argv_.push_back(nullptr);
  }

  [[nodiscard]] char* const* argv() const { return argv_.data(); }

  [[nodiscard]] char** envp() const { return const_cast<char**>(envp_.data()); }

  [[nodiscard]] const char* cwd() const {
    return cwd_.empty() ? nullptr : cwd_.c_str();
  }

  [[nodiscard]] const char* program() const {
    return argument_storage_.front().c_str();
  }

 private:
  std::vector<std::string> argument_storage_;
  std::vector<char*> argv_;
  std::vector<std::string> environment_storage_;
  std::vector<char*> envp_;
  std::string cwd_;
};

/**
 * Launches a child and reports why execution could not start.
 *
 * On fork-based hosts the child writes errno to @p report when exec fails.
 */
absl::StatusOr<pid_t> Spawn(const ChildPlan& plan, const Sandbox& sandbox,
                            int stdin_fd, int stdout_fd, int stderr_fd,
                            Pipe& report) {
#if defined(__APPLE__)
  // Darwin applies Seatbelt through the command prepared by WrapIn(). Launch
  // directly through the kernel; allocator atfork callbacks cannot run from
  // a worker fiber in the child of a multithreaded host.
  (void)sandbox;
  (void)report;
  posix_spawn_file_actions_t files;
  int error = posix_spawn_file_actions_init(&files);
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare process file actions");
  }
  const absl::Cleanup destroy_files = [&] {
    (void)posix_spawn_file_actions_destroy(&files);
  };
  for (const auto& [source, destination] :
       std::array<std::pair<int, int>, 3>{{{stdin_fd, STDIN_FILENO},
                                           {stdout_fd, STDOUT_FILENO},
                                           {stderr_fd, STDERR_FILENO}}}) {
    error = posix_spawn_file_actions_adddup2(&files, source, destination);
    if (error != 0) {
      return ErrnoStatus(error, "cannot prepare a process pipe");
    }
  }
  if (plan.cwd() != nullptr) {
    error = posix_spawn_file_actions_addchdir_np(&files, plan.cwd());
    if (error != 0) {
      return ErrnoStatus(error, "cannot prepare the process directory");
    }
  }
  posix_spawnattr_t attributes;
  error = posix_spawnattr_init(&attributes);
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare process attributes");
  }
  const absl::Cleanup destroy_attributes = [&] {
    (void)posix_spawnattr_destroy(&attributes);
  };
  error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
  if (error == 0) {
    error = posix_spawnattr_setpgroup(&attributes, 0);
  }
  if (error != 0) {
    return ErrnoStatus(error, "cannot prepare the process group");
  }

  // Search the child's PATH and cwd, including a deliberately empty PATH.
  // posix_spawnp searches the parent's environment instead.
  std::vector<std::string> candidates;
  if (std::strchr(plan.program(), '/') != nullptr) {
    candidates.emplace_back(plan.program());
  } else {
    std::string_view path = _PATH_DEFPATH;
    for (auto* entry = plan.envp(); *entry != nullptr; ++entry) {
      const std::string_view value(*entry);
      if (absl::StartsWith(value, "PATH=")) {
        path = value.substr(5);
        break;
      }
    }
    for (;;) {
      const auto separator = path.find(':');
      const auto directory = path.substr(0, separator);
      candidates.push_back(absl::StrCat(directory.empty() ? "." : directory,
                                        "/", plan.program()));
      if (separator == std::string_view::npos) {
        break;
      }
      path.remove_prefix(separator + 1);
    }
  }
  bool denied = false;
  for (auto& candidate : candidates) {
    pid_t pid = -1;
    error = posix_spawn(&pid, candidate.c_str(), &files, &attributes,
                        plan.argv(), plan.envp());
    if (error == ENOEXEC) {
      // execvp accepts executable shell text without a shebang.
      std::string shell = "/bin/sh";
      std::vector<char*> arguments{shell.data(), candidate.data()};
      for (auto* argument = plan.argv() + 1; *argument != nullptr; ++argument) {
        arguments.push_back(*argument);
      }
      arguments.push_back(nullptr);
      error = posix_spawn(&pid, shell.c_str(), &files, &attributes,
                          arguments.data(), plan.envp());
    }
    if (error == 0) {
      return pid;
    }
    denied |= error == EACCES;
    if (error != ENOENT && error != ENOTDIR && error != EACCES) {
      return ErrnoStatus(error, "cannot start the process");
    }
  }
  return ErrnoStatus(denied ? EACCES : ENOENT,
                     "cannot find the process program");
#else
  const pid_t pid = ::fork();
  if (pid < 0) {
    return ErrnoStatus(errno, "cannot fork");
  }
  if (pid == 0) {
    const int report_fd = report.write_end();
    const auto fail = [report_fd](int reason) {
      // A short write here is not something the child can do anything about,
      // and the parent treats a truncated report as "it failed, unclear why".
      const ssize_t ignored = ::write(report_fd, &reason, sizeof(reason));
      (void)ignored;
      ::_exit(127);
    };
    if (::dup2(stdin_fd, STDIN_FILENO) < 0) {
      fail(errno);
    }
    if (::dup2(stdout_fd, STDOUT_FILENO) < 0) {
      fail(errno);
    }
    if (::dup2(stderr_fd, STDERR_FILENO) < 0) {
      fail(errno);
    }
    if (plan.cwd() != nullptr && ::chdir(plan.cwd()) != 0) {
      fail(errno);
    }
    // Its own process group, so signalling the child does not signal this
    // process, and so a child that spawns children of its own can be stopped as
    // a group rather than leaving orphans behind.
    (void)::setpgid(0, 0);
    // After chdir -- the working directory has to be resolvable before the
    // ruleset takes effect -- and before exec, which is the only order in which
    // the restriction covers the program rather than this frame.
    if (const int reason = sandbox.Apply(); reason != 0) {
      fail(reason);
    }
    // A pointer assignment, which is safe here where an allocation would not
    // be: execvpe is not portable, and execvp reads this.
    environ = plan.envp();
    ::execvp(plan.program(), plan.argv());
    fail(errno);
  }
  return pid;
#endif
}

/**
 * Signals the child's process group, falling back to its PID while group
 * creation races with cancellation. The parent also sets the child's group;
 * never signal the parent's process group.
 */
void SignalChild(pid_t pid, int signal_number) {
  if (::killpg(pid, signal_number) == 0) {
    return;
  }
  if (errno == ESRCH) {
    // Not in its own group yet: signal the process itself, which is always
    // correct and is merely narrower than intended for a moment.
    (void)::kill(pid, signal_number);
  }
}

/// Reads the child's failure report, if it wrote one. Called once the write end
/// is closed in the parent, so a child that exec'd successfully reads as EOF.
std::optional<int> ReadSpawnFailure(int report_fd) {
  int reason = 0;
  const ssize_t got = ::read(report_fd, &reason, sizeof(reason));
  if (got == static_cast<ssize_t>(sizeof(reason))) {
    return reason;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// The run
// ---------------------------------------------------------------------------

/// What the poll loop needs to know about one of the child's output streams.
struct OutputStream {
  int fd = -1;
  Sink bytes;
  LineSplitter lines;
  bool open = true;
};

absl::Status RunSpawnProcess(const std::shared_ptr<Action>& action,
                             const CapabilitiesPtr& capabilities) {
  IgnoreSigpipeOnce();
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
    if (argument.find('\0') != std::string::npos) {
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
    settings.cwd = resolved.string();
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
  auto child_pid = std::make_shared<std::atomic<pid_t>>(-1);
  ABSL_ASSIGN_OR_RETURN(
      const std::shared_ptr<StopSignal> stop,
      StopSignal::Create(
          action, kControlPort,
          [child_pid](const nlohmann::json& command) -> absl::Status {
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
            const pid_t pid = child_pid->load(std::memory_order_acquire);
            if (pid <= 0) {
              return absl::FailedPreconditionError(
                  "there is no process to signal yet");
            }
            // The group where there is one, so a child that spawned children
            // of its own does not leave them running.
            SignalChild(pid, *number);
            return absl::OkStatus();
          }));

  const auto give_up = [&](const absl::Status& reason) -> absl::Status {
    stop->Join();
    outputs.Abort(reason).IgnoreError();
    return reason;
  };

  Pipe input;
  Pipe output;
  Pipe errors;
  Pipe report;
  for (Pipe* pipe : {&input, &output, &errors, &report}) {
    if (const absl::Status opened = pipe->Open(); !opened.ok()) {
      return give_up(opened);
    }
  }

  // Prepared before the fork, because everything it needs to allocate has to be
  // allocated before the fork. A policy with `required` fails here when
  // confinement is unavailable.
  absl::StatusOr<std::shared_ptr<Sandbox>> sandbox =
      Sandbox::Prepare(*capabilities, program);
  if (!sandbox.ok()) {
    return give_up(sandbox.status());
  }
  if (const absl::Status written =
          outputs["sandbox"].PutOnlyText((*sandbox)->Describe());
      !written.ok()) {
    return give_up(written);
  }

  ChildPlan plan(program, arguments, settings);
  plan.WrapIn(**sandbox);
  absl::StatusOr<pid_t> spawned =
      Spawn(plan, **sandbox, input.read_end(), output.write_end(),
            errors.write_end(), report);
  if (!spawned.ok()) {
    return give_up(spawned.status());
  }
  // The parent's half of the setpgid race described on SignalChild: whichever
  // of the two runs first wins, and the loser fails harmlessly.
  (void)::setpgid(*spawned, *spawned);
  child_pid->store(*spawned, std::memory_order_release);

  // The parent holds only its own ends. Closing the child's is what makes a
  // read return EOF when the child exits, rather than blocking forever on a
  // descriptor this process is still holding open.
  input.CloseRead();
  output.CloseWrite();
  errors.CloseWrite();
  report.CloseWrite();

  if (const std::optional<int> failure = ReadSpawnFailure(report.read_end());
      failure.has_value()) {
    int discarded = 0;
    (void)::waitpid(*spawned, &discarded, 0);
    return give_up(
        ErrnoStatus(*failure, absl::StrCat("cannot run '", program, "'")));
  }

  // Before any output, so a flow can order something else behind the process
  // having started.
  if (const absl::Status written =
          outputs["pid"].PutOnly(nlohmann::json(*spawned));
      !written.ok()) {
    return give_up(written);
  }

  // stdin is fed by a fiber of its own: feeding it means reading a port, which
  // blocks, and the same fiber cannot also be polling for output. The fiber
  // owns the pipe's write end and closes it when the content stream ends.
  absl::StatusOr<std::shared_ptr<AsyncNode>> content =
      action->GetInput("stdin");
  if (!content.ok()) {
    return give_up(content.status());
  }
  const std::shared_ptr<AsyncNode>& stdin_node = *content;
  a11::Task feeder =
      a11::SubmitTask([node = stdin_node, stdin_fd = input.ReleaseWrite(),
                       stop]() -> absl::Status {
        while (!stop->stopped()) {
          absl::StatusOr<std::optional<data::Chunk>> chunk =
              node->NextChunk().Await();
          if (!chunk.ok() || !chunk->has_value() || (*chunk)->IsNull()) {
            break;
          }
          absl::StatusOr<std::string> bytes = BytesOfChunk(**chunk);
          if (!bytes.ok()) {
            break;
          }
          const std::string& payload = *bytes;
          std::size_t at = 0;
          bool broken = false;
          while (at < payload.size() && !broken) {
            const ssize_t put =
                ::write(stdin_fd, payload.data() + at, payload.size() - at);
            if (put < 0) {
              if (errno == EINTR) {
                continue;
              }
              // EPIPE: the child stopped reading. Its business rather than an
              // error -- `head -1` of a long stream is a correct program.
              broken = true;
              break;
            }
            at += static_cast<std::size_t>(put);
          }
          if (broken) {
            break;
          }
        }
        ::close(stdin_fd);
        return absl::OkStatus();
      });

  OutputStream streams[2] = {
      {output.read_end(), outputs["stdout"],
       LineSplitter(outputs["stdout_lines"])},
      {errors.read_end(), outputs["stderr"],
       LineSplitter(outputs["stderr_lines"])},
  };

  absl::Status trouble = absl::OkStatus();
  std::uint64_t produced = 0;
  std::uint64_t output_lines = 0;
  bool line_limit_reached = false;
  bool output_truncated = false;
  bool termed = false;
  absl::Time term_at = absl::InfiniteFuture();
  // On the heap: a fiber's stack is measured in kilobytes, and 64 KiB of local
  // buffer would run off the end of it.
  std::string buffer(kPipeChunkBytes, '\0');

  while ((streams[0].open || streams[1].open) && trouble.ok()) {
    // Give this worker's fiber scheduler a turn. That is a deadlock, and it was
    // one: `SpawnProcessTest.StopsALongRunningProcessAndSaysHow` failed about
    // 40% of the time under load without this yield and not at all with it.
    thread::SleepFor(absl::ZeroDuration());
    if (stop->stopped() && !termed) {
      // Asked nicely first: a program that flushes its output on SIGTERM gets
      // the chance to, and the reading below carries on so that what it flushes
      // is not thrown away.
      termed = true;
      term_at = absl::Now();
      SignalChild(*spawned, SIGTERM);
      // And unblock the feeder, which may be parked waiting for content that
      // is not coming now.
      stdin_node->CancelReader();
    }
    if (termed && absl::Now() - term_at > settings.grace) {
      SignalChild(*spawned, SIGKILL);
      term_at = absl::InfiniteFuture();  // once is enough
    }

    struct pollfd waiting[2] = {};
    int count = 0;
    for (const OutputStream& stream : streams) {
      if (stream.open) {
        waiting[count].fd = stream.fd;
        waiting[count].events = POLLIN;
        ++count;
      }
    }
    const int ready =
        ::poll(waiting, static_cast<nfds_t>(count), kPollMilliseconds);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      trouble = ErrnoStatus(errno, "cannot wait for the process's output");
      break;
    }
    if (ready == 0) {
      continue;  // nothing said anything; round again to re-check the stop
    }

    for (int i = 0; i < count; ++i) {
      if ((waiting[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
        continue;
      }
      OutputStream* stream = nullptr;
      for (OutputStream& candidate : streams) {
        if (candidate.open && candidate.fd == waiting[i].fd) {
          stream = &candidate;
        }
      }
      if (stream == nullptr) {
        continue;
      }
      const ssize_t got = ::read(stream->fd, buffer.data(), buffer.size());
      if (got < 0) {
        if (errno == EINTR || errno == EAGAIN) {
          continue;
        }
        trouble = ErrnoStatus(errno, "cannot read the process's output");
        break;
      }
      if (got == 0) {
        stream->open = false;  // the child closed it, or exited
        if (const absl::Status flushed = stream->lines.Flush(); !flushed.ok()) {
          trouble = flushed;
        }
        continue;
      }
      const std::string_view piece(buffer.data(),
                                   static_cast<std::size_t>(got));
      if (line_limit_reached) {
        output_truncated = true;
        if (!termed) {
          termed = true;
          term_at = absl::Now();
          SignalChild(*spawned, SIGTERM);
          stdin_node->CancelReader();
        }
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
            SignalChild(*spawned, SIGTERM);
            stdin_node->CancelReader();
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
    }
  }

  if (!trouble.ok()) {
    // Whatever went wrong here, the child is this action's responsibility and
    // must not outlive it.
    SignalChild(*spawned, SIGKILL);
  }

  // The feeder is joined before the wait: both output pipes are at EOF by now,
  // so the child has finished writing, and anything still owed to its standard
  // input is owed to a process that is about to be reaped.
  stdin_node->CancelReader();
  feeder.Await().IgnoreError();

  int wait_status = 0;
  struct rusage usage{};
  const pid_t reaped = ::wait4(*spawned, &wait_status, 0, &usage);
  stop->Join();

  if (!trouble.ok()) {
    outputs.Abort(trouble).IgnoreError();
    return trouble;
  }
  if (reaped < 0) {
    const absl::Status failed =
        ErrnoStatus(errno, "cannot collect the process's exit status");
    outputs.Abort(failed).IgnoreError();
    return failed;
  }

  const bool signalled = WIFSIGNALED(wait_status);
  const int code =
      signalled ? 128 + WTERMSIG(wait_status) : WEXITSTATUS(wait_status);
  ABSL_RETURN_IF_ERROR(outputs["exit_code"].PutOnly(nlohmann::json(code)));
  // Report signal termination separately from the exit code.
  ABSL_RETURN_IF_ERROR(outputs["signal"].PutOnly(
      signalled ? nlohmann::json(SignalName(WTERMSIG(wait_status)))
                : nlohmann::json()));
  ABSL_RETURN_IF_ERROR(
      outputs["output_truncated"].PutOnly(nlohmann::json(output_truncated)));
  ABSL_RETURN_IF_ERROR(outputs["usage"].PutOnly(nlohmann::json{
      {"user_ms", static_cast<std::int64_t>(usage.ru_utime.tv_sec) * 1000 +
                      usage.ru_utime.tv_usec / 1000},
      {"system_ms", static_cast<std::int64_t>(usage.ru_stime.tv_sec) * 1000 +
                        usage.ru_stime.tv_usec / 1000},
      {"max_rss_bytes", static_cast<std::int64_t>(usage.ru_maxrss)},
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
  return registry.Register(std::string(kSpawnProcessAction),
                           SpawnProcessSchema(),
                           SpawnProcessHandler(std::move(capabilities)));
}

}  // namespace a11::sdk::flow
