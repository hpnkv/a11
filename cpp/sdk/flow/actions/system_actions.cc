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

#include "sdk/flow/actions/system_actions.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/escaping.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#if defined(_WIN32)
#include <io.h>
#include <windows.h>

#include "a11/internal/windows_error.h"
#include "a11/process/internal/pipe.h"
#else
#include <poll.h>
#include <unistd.h>
#include <uvw/poll.h>
#endif

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/nodes/async_node.h"
#include "a11/uuid.h"
#include "a11/uv/loop.h"
#include "sdk/flow/actions/options.h"
#include "sdk/flow/actions/policy.h"
#include "sdk/flow/actions/ports.h"
#include "sdk/flow/actions/stop.h"
#include "thread/concurrency.h"

namespace a11::sdk::flow {
namespace {

using ::a11::actions::Action;
using ::a11::actions::ActionHandler;
using ::a11::actions::ActionSchema;
using ::a11::nodes::AsyncNode;

/// Largest single draw of randomness. A caller wanting more than this wants a
/// stream cipher, not this action.
constexpr std::int64_t kMaxRandomBytes = 1024 * 1024;

absl::Status ErrnoStatus(int code, std::string_view what) {
  return absl::UnavailableError(absl::StrCat(what, ": ", std::strerror(code)));
}

// ---------------------------------------------------------------------------
// read_stdin
// ---------------------------------------------------------------------------

#if !defined(_WIN32)
class StdinReadiness {
 public:
  ~StdinReadiness() { Close().IgnoreError(); }

  absl::StatusOr<bool> Wait(const std::shared_ptr<StopSignal>& stop, size_t) {
    if (stop->stopped()) {
      return false;
    }
    struct pollfd input{};
    input.fd = STDIN_FILENO;
    input.events = POLLIN;
    int ready;
    do {
      ready = ::poll(&input, 1, 0);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0 || (input.revents & POLLNVAL) != 0) {
      return ErrnoStatus(ready < 0 ? errno : EBADF,
                         "cannot wait for standard input");
    }
    // Regular files and /dev/null are immediately readable, and may not be
    // supported by the platform's asynchronous descriptor watcher.
    if (ready > 0) {
      return true;
    }
    const auto result = std::make_shared<Completion>();
    ABSL_RETURN_IF_ERROR(OnLoop([this, result]() -> absl::Status {
      if (handle_ == nullptr) {
        original_flags_ = ::fcntl(STDIN_FILENO, F_GETFL);
        if (original_flags_ < 0) {
          return ErrnoStatus(errno, "cannot inspect standard input");
        }
        handle_ = uv::UvExecutor::Instance()
                      .loop()
                      ->uninitialized_resource<uvw::poll_handle>(STDIN_FILENO);
        if (const int initialized = handle_->init(); initialized != 0) {
          handle_.reset();
          return uv::UvError(initialized, "cannot watch standard input");
        }
      }
      handle_->on<uvw::poll_event>(
          [result](const uvw::poll_event&, uvw::poll_handle& handle) {
            handle.stop();
            result->done.Notify();
          });
      handle_->on<uvw::error_event>([result](const uvw::error_event& error,
                                             uvw::poll_handle& handle) {
        handle.stop();
        result->status = uv::UvError(error.code(), "standard input readiness");
        result->done.Notify();
      });
      const int started =
          handle_->start(uvw::poll_handle::poll_event_flags::READABLE);
      return started == 0 ? absl::OkStatus()
                          : uv::UvError(started, "cannot watch standard input");
    }));
    const int selected = thread::Select(
        {thread::OnCancel(), stop->OnStop(), result->done.OnEvent()});
    if (selected == 0) {
      stop->Stop(StopReason::kCancelled);
    }
    if (selected != 2) {
      return false;
    }
    ABSL_RETURN_IF_ERROR(result->status);
    return true;
  }

  absl::Status Close() {
    if (handle_ == nullptr && original_flags_ < 0) {
      return absl::OkStatus();
    }
    auto handle = std::move(handle_);
    const int flags = std::exchange(original_flags_, -1);
    if (handle == nullptr) {
      return OnLoop([flags] { return RestoreFlags(flags); });
    }
    const auto closed = std::make_shared<Completion>();
    ABSL_RETURN_IF_ERROR(
        uv::UvExecutor::Instance().Post([handle, closed, flags] {
          handle->stop();
          handle->on<uvw::close_event>(
              [closed, flags](const uvw::close_event&, uvw::poll_handle&) {
                closed->status = RestoreFlags(flags);
                closed->done.Notify();
              });
          handle->close();
        }));
    thread::Select({closed->done.OnEvent()});
    return closed->status;
  }

 private:
  struct Completion {
    thread::PermanentEvent done;
    absl::Status status;
  };

  // Resource setup and teardown must finish even if the waiting fiber is
  // cancelled; callbacks retain their completion state until notification.
  static absl::Status OnLoop(std::function<absl::Status()> operation) {
    const auto completed = std::make_shared<Completion>();
    ABSL_RETURN_IF_ERROR(uv::UvExecutor::Instance().Post(
        [completed, operation = std::move(operation)] {
          completed->status = operation();
          completed->done.Notify();
        }));
    thread::Select({completed->done.OnEvent()});
    return completed->status;
  }

  static absl::Status RestoreFlags(int original) {
    if (original < 0) {
      return absl::OkStatus();
    }
    const int current = ::fcntl(STDIN_FILENO, F_GETFL);
    if (current < 0 ||
        ::fcntl(STDIN_FILENO, F_SETFL,
                (current & ~O_NONBLOCK) | (original & O_NONBLOCK)) < 0) {
      return ErrnoStatus(errno, "cannot restore standard input mode");
    }
    return absl::OkStatus();
  }

  std::shared_ptr<uvw::poll_handle> handle_;
  int original_flags_ = -1;
};
#else
constexpr int STDIN_FILENO = 0;
constexpr int STDOUT_FILENO = 1;
constexpr int STDERR_FILENO = 2;

absl::StatusOr<int> DuplicateStream(int descriptor) {
  HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(descriptor));
  HANDLE duplicate = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(),
                       &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
    return a11::internal::WindowsError("Retain standard stream");
  }
  const int result = _open_osfhandle(reinterpret_cast<intptr_t>(duplicate),
                                     _O_BINARY | _O_NOINHERIT);
  if (result < 0) {
    CloseHandle(duplicate);
    return absl::ResourceExhaustedError(
        "Cannot allocate standard stream descriptor");
  }
  return result;
}

class StdinReadiness {
 public:
  ~StdinReadiness() { Close().IgnoreError(); }

  absl::StatusOr<bool> Wait(const std::shared_ptr<StopSignal>& stop,
                            size_t count) {
    if (stop->stopped()) {
      return false;
    }
    if (uv_guess_handle(STDIN_FILENO) == UV_FILE) {
      return true;
    }
    if (!stream_) {
      ABSL_ASSIGN_OR_RETURN(const int descriptor,
                            DuplicateStream(STDIN_FILENO));
      ABSL_ASSIGN_OR_RETURN(stream_,
                            process::internal::Pipe::Adopt(descriptor, true));
    }
    auto pending = stream_->Read(std::min<size_t>(count, 65536));
    const int selected = thread::Select(
        {thread::OnCancel(), stop->OnStop(), pending.OnReadyCase()});
    if (selected != 2) {
      if (selected == 0) {
        stop->Stop(StopReason::kCancelled);
      }
      ABSL_RETURN_IF_ERROR(Close());
      return false;
    }
    ABSL_ASSIGN_OR_RETURN(bytes_, pending.Await());
    return true;
  }

  absl::StatusOr<size_t> Read(std::span<char> destination) {
    if (!stream_) {
      DWORD count = 0;
      HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(STDIN_FILENO));
      if (!ReadFile(handle, destination.data(),
                    static_cast<DWORD>(destination.size()), &count, nullptr)) {
        if (GetLastError() == ERROR_HANDLE_EOF ||
            GetLastError() == ERROR_BROKEN_PIPE) {
          return 0;
        }
        return a11::internal::WindowsError("Read standard input");
      }
      return static_cast<size_t>(count);
    }
    std::copy(bytes_.begin(), bytes_.end(), destination.begin());
    return bytes_.size();
  }

  absl::Status Close() {
    if (!stream_) {
      return absl::OkStatus();
    }
    auto closed = stream_->Close();
    thread::Select({closed.OnReadyCase()});
    stream_.reset();
    return closed.Await().status();
  }

 private:
  std::unique_ptr<process::internal::Pipe> stream_;
  std::string bytes_;
};

class StandardWriter {
 public:
  ~StandardWriter() { Close().IgnoreError(); }

  absl::StatusOr<size_t> Write(int descriptor, std::string_view bytes,
                               const std::shared_ptr<StopSignal>& stop) {
    if (uv_guess_handle(descriptor) == UV_FILE) {
      DWORD count = 0;
      HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(descriptor));
      if (!WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()),
                     &count, nullptr)) {
        return a11::internal::WindowsError("Write standard output");
      }
      return static_cast<size_t>(count);
    }
    if (!stream_) {
      ABSL_ASSIGN_OR_RETURN(const int owned, DuplicateStream(descriptor));
      ABSL_ASSIGN_OR_RETURN(stream_,
                            process::internal::Pipe::Adopt(owned, false));
    }
    const size_t count = std::min<size_t>(65536, bytes.size());
    auto pending = stream_->Write(std::string(bytes.substr(0, count)));
    const int selected = thread::Select(
        {thread::OnCancel(), stop->OnStop(), pending.OnReadyCase()});
    if (selected != 2) {
      if (selected == 0) {
        stop->Stop(StopReason::kCancelled);
      }
      ABSL_RETURN_IF_ERROR(Close());
      return stop->Check();
    }
    ABSL_RETURN_IF_ERROR(pending.Await().status());
    return count;
  }

  absl::Status Close() {
    if (!stream_) {
      return absl::OkStatus();
    }
    auto closed = stream_->Close();
    thread::Select({closed.OnReadyCase()});
    stream_.reset();
    return closed.Await().status();
  }

 private:
  std::unique_ptr<process::internal::Pipe> stream_;
};
#endif

absl::Status RunReadStdin(const std::shared_ptr<Action>& action) {
  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> raw_options,
                        ReadJsonInput(action, "options"));
  ABSL_ASSIGN_OR_RETURN(
      const Options options,
      Options::Parse(raw_options.has_value() ? &*raw_options : nullptr));
  ABSL_ASSIGN_OR_RETURN(const std::vector<std::string> omitted, options.Omit());
  ABSL_ASSIGN_OR_RETURN(
      const std::int64_t chunk_bytes,
      options.IntInRange("chunk_bytes",
                         static_cast<std::int64_t>(kDefaultChunkBytes), 1,
                         8 * 1024 * 1024));

  ABSL_ASSIGN_OR_RETURN(OutputPorts outputs, OpenOutputs(action, options));
  ABSL_ASSIGN_OR_RETURN(const std::shared_ptr<StopSignal> stop,
                        StopSignal::CreateSource(action, kControlPort));

  const Sink bytes = outputs["bytes"];
  const Sink lines = outputs["lines"];
  // Publish terminal status before waiting for input.
  if (const absl::Status written = outputs["is_tty"].PutOnly(
          nlohmann::json(uv_guess_handle(STDIN_FILENO) == UV_TTY));
      !written.ok()) {
    stop->Join();
    outputs.Abort(written).IgnoreError();
    return written;
  }

  std::string buffer(static_cast<std::size_t>(chunk_bytes), '\0');
  LineSplitter line_splitter(lines);
  absl::Status trouble = absl::OkStatus();

  StdinReadiness readiness;
  while (trouble.ok()) {
    // A continuously readable input still shares its worker with control and
    // cleanup fibers.
    thread::SleepFor(absl::ZeroDuration());
    const auto ready = readiness.Wait(stop, buffer.size());
    if (!ready.ok()) {
      trouble = ready.status();
      break;
    }
    if (!*ready) {
      break;
    }
#if defined(_WIN32)
    const auto got =
        readiness.Read(std::span<char>(buffer.data(), buffer.size()));
    if (!got.ok()) {
      trouble = got.status();
      break;
    }
    const size_t count = *got;
#else
    const ssize_t got = ::read(STDIN_FILENO, buffer.data(), buffer.size());
    if (got < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      trouble = ErrnoStatus(errno, "cannot read standard input");
      break;
    }
    const size_t count = static_cast<size_t>(got);
#endif
    if (count == 0) {
      break;
    }
    const std::string_view piece(buffer.data(), count);
    if (bytes.present()) {
      trouble = bytes.PutBytes(std::string(piece));
      if (!trouble.ok()) {
        break;
      }
    }
    trouble = line_splitter.Feed(piece);
    if (!trouble.ok()) {
      break;
    }
  }

  trouble.Update(readiness.Close());
  if (trouble.ok()) {
    trouble = line_splitter.Flush();
  }

  absl::Status exit = stop->ExitStatus();
  stop->Join();
  if (!trouble.ok()) {
    outputs.Abort(trouble).IgnoreError();
    return trouble;
  }
  if (!exit.ok()) {
    outputs.Abort(exit).IgnoreError();
    return exit;
  }
  return outputs.Finish();
}

// ---------------------------------------------------------------------------
// write_stdout / write_stderr
// ---------------------------------------------------------------------------

absl::Status RunWriteStream(const std::shared_ptr<Action>& action, int fd,
                            std::string_view name) {
  // No options port: the only output is a byte count, so there is nothing an
  // encoding or an omission would change.
  ABSL_ASSIGN_OR_RETURN(OutputPorts outputs, OutputPorts::Open(action));
  ABSL_ASSIGN_OR_RETURN(const std::shared_ptr<StopSignal> stop,
                        StopSignal::Create(action));
  ABSL_ASSIGN_OR_RETURN(const std::shared_ptr<AsyncNode> content,
                        action->GetInput("content"));

#if defined(_WIN32)
  StandardWriter writer;
#endif
  std::uint64_t written = 0;
  absl::Status trouble = absl::OkStatus();
  while (trouble.ok()) {
    auto pending = content->NextChunk();
    const int selected = thread::Select(
        {thread::OnCancel(), pending.OnReadyCase(), stop->OnStop()});
    if (selected == 0 || (selected == 2 && !pending.IsReady())) {
      trouble = selected == 0
                    ? absl::CancelledError("Standard stream write cancelled")
                    : stop->Check();
      content->CancelReader();
      thread::Select({pending.OnReadyCase()});
      pending.Await().IgnoreError();
      break;
    }
    absl::StatusOr<std::optional<data::Chunk>> chunk = pending.Await();
    if (!chunk.ok()) {
      trouble = chunk.status();
      break;
    }
    if (!chunk->has_value() || (*chunk)->IsNull()) {
      break;
    }
    // A source can close its stream at the shared deadline while the writer
    // resumes from its last write. Observe that completion before checking
    // the deadline; remaining payload still requires a live write budget.
    if (const absl::Status stopped = stop->Check(); !stopped.ok()) {
      trouble = stopped;
      break;
    }
    absl::StatusOr<std::string> bytes = BytesOfChunk(**chunk);
    if (!bytes.ok()) {
      trouble = bytes.status();
      break;
    }
    const std::string& payload = *bytes;
    std::size_t at = 0;
    while (at < payload.size()) {
#if defined(_WIN32)
      const auto put =
          writer.Write(fd, std::string_view(payload).substr(at), stop);
      if (!put.ok()) {
        trouble = put.status();
        break;
      }
      const size_t count = *put;
#else
      const ssize_t put = ::write(fd, payload.data() + at, payload.size() - at);
      if (put < 0) {
        if (errno == EINTR) {
          continue;
        }
        trouble = ErrnoStatus(errno, absl::StrCat("cannot write to ", name));
        break;
      }
      const size_t count = static_cast<size_t>(put);
#endif
      if (count == 0) {
        trouble =
            absl::UnavailableError("Standard output write made no progress");
        break;
      }
      at += count;
    }
    written += at;
  }

  stop->Join();
  if (!trouble.ok()) {
    outputs.Abort(trouble).IgnoreError();
    return trouble;
  }
  ABSL_RETURN_IF_ERROR(
      outputs["bytes_written"].PutOnly(nlohmann::json(written)));
  return outputs.Finish();
}

// ---------------------------------------------------------------------------
// env_get
// ---------------------------------------------------------------------------

absl::Status RunEnvGet(const std::shared_ptr<Action>& action,
                       const CapabilitiesPtr& capabilities) {
  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> raw_names,
                        ReadJsonInput(action, "names"));
  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> raw_options,
                        ReadJsonInput(action, "options"));
  // An environment variable is a byte string too -- a PATH entry can hold a
  // filename that is not valid UTF-8 -- so this action takes the encoding
  // setting like the rest of them.
  ABSL_ASSIGN_OR_RETURN(
      const Options options,
      Options::Parse(raw_options.has_value() ? &*raw_options : nullptr));
  ABSL_ASSIGN_OR_RETURN(OutputPorts outputs, OpenOutputs(action, options));

  std::vector<std::string> names;
  if (raw_names.has_value() && raw_names->is_string()) {
    names.push_back(raw_names->get<std::string>());
  } else if (raw_names.has_value() && raw_names->is_array()) {
    for (const nlohmann::json& element : *raw_names) {
      if (!element.is_string()) {
        return absl::InvalidArgumentError(
            "names must be a string or a list of strings");
      }
      names.push_back(element.get<std::string>());
    }
  } else {
    // No "give me everything": a flow that can ask for the whole environment
    // can take credentials it was never told about, and one that has to name
    // what it wants is one a reader can audit.
    return absl::InvalidArgumentError(
        "env_get needs the names to read; there is no way to ask for the whole "
        "environment");
  }

  nlohmann::json values = nlohmann::json::object();
  nlohmann::json missing = nlohmann::json::array();
  for (const std::string& name : names) {
    ABSL_RETURN_IF_ERROR(CheckEnvironment(capabilities->environment, name));
    const char* value = std::getenv(name.c_str());
    if (value == nullptr) {
      missing.push_back(name);
      continue;
    }
    values[name] = std::string(value);
  }
  ABSL_RETURN_IF_ERROR(outputs["values"].PutOnly(values));
  // Distinguish unset variables from variables set to an empty string.
  ABSL_RETURN_IF_ERROR(outputs["missing"].PutOnly(missing));
  return outputs.Finish();
}

// ---------------------------------------------------------------------------
// random_bytes / new_uuid
// ---------------------------------------------------------------------------

/// Reads @p count bytes from the operating system's cryptographic generator.
absl::StatusOr<std::string> SystemRandom(std::size_t count) {
  std::string bytes(count, '\0');
  const int result =
      uv_random(nullptr, nullptr, bytes.data(), bytes.size(), 0, nullptr);
  if (result != 0) {
    return uv::UvError(result, "Read system random source");
  }
  return bytes;
}

absl::Status RunRandomBytes(const std::shared_ptr<Action>& action) {
  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> raw_options,
                        ReadJsonInput(action, "options"));
  ABSL_ASSIGN_OR_RETURN(
      const Options options,
      Options::Parse(raw_options.has_value() ? &*raw_options : nullptr));
  ABSL_ASSIGN_OR_RETURN(const std::int64_t count,
                        options.IntInRange("count", 32, 1, kMaxRandomBytes));
  // `format` selects the random-byte representation; `encoding` selects the
  // output chunk codec.
  ABSL_ASSIGN_OR_RETURN(
      const std::string format,
      options.Enum("format", "hex", {"hex", "base64", "base64url", "raw"}));
  ABSL_ASSIGN_OR_RETURN(OutputPorts outputs, OpenOutputs(action, options));
  ABSL_ASSIGN_OR_RETURN(std::string drawn,
                        SystemRandom(static_cast<std::size_t>(count)));

  if (format == "raw") {
    ABSL_RETURN_IF_ERROR(
        outputs["bytes"].Put(BytesChunk(std::move(drawn)), /*final=*/true));
    ABSL_RETURN_IF_ERROR(outputs["bytes"].Close());
    ABSL_RETURN_IF_ERROR(outputs["text"].PutOnly(nlohmann::json()));
    return outputs.Finish();
  }
  std::string encoded;
  if (format == "hex") {
    encoded = absl::BytesToHexString(drawn);
  } else if (format == "base64") {
    encoded = absl::Base64Escape(drawn);
  } else {
    encoded = absl::WebSafeBase64Escape(drawn);
  }
  ABSL_RETURN_IF_ERROR(
      outputs["bytes"].Put(BytesChunk(std::move(drawn)), /*final=*/true));
  ABSL_RETURN_IF_ERROR(outputs["bytes"].Close());
  ABSL_RETURN_IF_ERROR(outputs["text"].PutOnlyText(encoded));
  return outputs.Finish();
}

absl::Status RunNewUuid(const std::shared_ptr<Action>& action) {
  ABSL_ASSIGN_OR_RETURN(const std::optional<nlohmann::json> raw_options,
                        ReadJsonInput(action, "options"));
  ABSL_ASSIGN_OR_RETURN(
      const Options options,
      Options::Parse(raw_options.has_value() ? &*raw_options : nullptr));
  ABSL_ASSIGN_OR_RETURN(const std::int64_t count,
                        options.IntInRange("count", 1, 1, 100000));
  ABSL_ASSIGN_OR_RETURN(OutputPorts outputs, OpenOutputs(action, options));

  const Sink ids = outputs["ids"];
  for (std::int64_t i = 0; i < count; ++i) {
    ABSL_RETURN_IF_ERROR(ids.PutText(a11::NewUuid(), i + 1 == count));
  }
  return outputs.Finish();
}

// ---------------------------------------------------------------------------
// Handler plumbing
// ---------------------------------------------------------------------------

ActionHandler Plain(absl::Status (*run)(const std::shared_ptr<Action>&)) {
  return [run](std::shared_ptr<Action> action) {
    return a11::SubmitTask(
        [run, action = std::move(action)]() { return run(action); });
  };
}

std::string_view kOmitHelp() {
  return SharedOptionsHelp();
}

}  // namespace

// ---------------------------------------------------------------------------
// Schemas
// ---------------------------------------------------------------------------

ActionSchema ReadStdinSchema() {
  ActionSchema schema;
  schema.name = std::string(kReadStdinAction);
  schema.description =
      "Read standard input as streamed bytes and lines. Output readers "
      "control upstream pacing. `is_tty` is emitted before input reads begin.";
  schema.inputs.emplace(
      "options",
      Port("options", JsonType(),
           absl::StrCat("Optional: chunk_bytes (65536), and ", kOmitHelp()),
           /*required=*/false, /*unary=*/true));
  schema.inputs.emplace(
      std::string(kControlPort),
      Port(kControlPort, JsonType(),
           R"(Control commands; a {"command": "stop"} stops reading.)",
           /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "bytes", Port("bytes", kOctetStream, "Standard input, as it arrives.",
                    /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "lines",
      Port("lines", kTextPlain,
           "Standard input, one value per line, without its line ending.",
           /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "is_tty",
      Port("is_tty", "bool",
           "Whether standard input is a terminal, written before any reading.",
           /*required=*/false, /*unary=*/true));
  AddDeadlineHeader(schema, "Reading ends gracefully once it is reached.");
  return schema;
}

namespace {

ActionSchema WriteStreamSchema(std::string_view name, std::string_view which) {
  ActionSchema schema;
  schema.name = std::string(name);
  schema.description =
      absl::StrCat("Write streamed content to this process's ", which,
                   ". Writes apply backpressure to the input stream.");
  schema.inputs.emplace(
      "content", Port("content", kOctetStream, "What to write, in order.",
                      /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "bytes_written",
      Port("bytes_written", "integer", "How many bytes were written.",
           /*required=*/false, /*unary=*/true));
  AddDeadlineHeader(schema, "The write fails once it is reached.");
  return schema;
}

}  // namespace

ActionSchema WriteStdoutSchema() {
  return WriteStreamSchema(kWriteStdoutAction, "standard output");
}

ActionSchema WriteStderrSchema() {
  return WriteStreamSchema(kWriteStderrAction, "standard error");
}

ActionSchema EnvGetSchema() {
  ActionSchema schema;
  schema.name = std::string(kEnvGetAction);
  schema.description =
      "Read explicitly named environment variables permitted by the host. "
      "Absent names appear on missing; an empty value remains present.";
  schema.inputs.emplace(
      "names",
      Port("names", JsonType(),
           "The variable names to read, as a string or a list of strings.",
           /*required=*/true, /*unary=*/true));
  schema.inputs.emplace("options",
                        Port("options", JsonType(),
                             absl::StrCat("Optional: ", SharedOptionsHelp()),
                             /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "values", Port("values", JsonType(),
                     "An object of the names that were set to their values.",
                     /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "missing",
      Port("missing", JsonType(),
           "The names that were not set at all -- which is a different thing "
           "from being set to an empty string.",
           /*required=*/false, /*unary=*/true));
  AddDeadlineHeader(schema, "The call fails once it is reached.");
  return schema;
}

ActionSchema RandomBytesSchema() {
  ActionSchema schema;
  schema.name = std::string(kRandomBytesAction);
  schema.description =
      "Generate cryptographically secure random bytes. Use the bytes output "
      "for tokens and nonces; text supplies the selected encoding. The host "
      "may omit this action from its registry.";
  schema.inputs.emplace(
      "options",
      Port("options", JsonType(),
           "Optional: count (32 bytes) and format (hex, base64, base64url or "
           "raw -- raw writes only `bytes`). Named `format` because `encoding` "
           "already means json-or-msgpack on every action here.",
           /*required=*/false, /*unary=*/true));
  schema.outputs.emplace("bytes",
                         Port("bytes", kOctetStream, "The bytes themselves.",
                              /*required=*/false, /*unary=*/false));
  schema.outputs.emplace(
      "text", Port("text", kTextPlain,
                   "The bytes in the requested format, or nothing when raw.",
                   /*required=*/false, /*unary=*/true));
  AddDeadlineHeader(schema, "The call fails once it is reached.");
  return schema;
}

ActionSchema NewUuidSchema() {
  ActionSchema schema;
  schema.name = std::string(kNewUuidAction);
  schema.description =
      "Generate unique identifiers. They are identifiers, not secrets; use "
      "random_bytes for tokens and nonces.";
  schema.inputs.emplace("options",
                        Port("options", JsonType(), "Optional: count (1).",
                             /*required=*/false, /*unary=*/true));
  schema.outputs.emplace(
      "ids", Port("ids", kTextPlain, "The identifiers, one per value.",
                  /*required=*/false, /*unary=*/false));
  AddDeadlineHeader(schema, "The call fails once it is reached.");
  return schema;
}

// ---------------------------------------------------------------------------
// Handlers and registration
// ---------------------------------------------------------------------------

ActionHandler ReadStdinHandler() {
  return Plain(&RunReadStdin);
}

ActionHandler WriteStdoutHandler() {
  return [](std::shared_ptr<Action> action) {
    return a11::SubmitTask([action = std::move(action)]() {
      return RunWriteStream(action, STDOUT_FILENO, "standard output");
    });
  };
}

ActionHandler WriteStderrHandler() {
  return [](std::shared_ptr<Action> action) {
    return a11::SubmitTask([action = std::move(action)]() {
      return RunWriteStream(action, STDERR_FILENO, "standard error");
    });
  };
}

ActionHandler EnvGetHandler(CapabilitiesPtr capabilities) {
  return
      [capabilities = std::move(capabilities)](std::shared_ptr<Action> action) {
        return a11::SubmitTask(
            [capabilities, action = std::move(action)]() -> absl::Status {
              if (capabilities == nullptr) {
                return absl::FailedPreconditionError(
                    "this action was registered without a policy");
              }
              return RunEnvGet(action, capabilities);
            });
      };
}

ActionHandler RandomBytesHandler() {
  return Plain(&RunRandomBytes);
}

ActionHandler NewUuidHandler() {
  return Plain(&RunNewUuid);
}

absl::Status RegisterStandardStreamActions(actions::ActionRegistry& registry) {
  ABSL_RETURN_IF_ERROR(registry.Register(
      std::string(kReadStdinAction), ReadStdinSchema(), ReadStdinHandler()));
  ABSL_RETURN_IF_ERROR(registry.Register(std::string(kWriteStdoutAction),
                                         WriteStdoutSchema(),
                                         WriteStdoutHandler()));
  return registry.Register(std::string(kWriteStderrAction), WriteStderrSchema(),
                           WriteStderrHandler());
}

absl::Status RegisterRandomActions(actions::ActionRegistry& registry) {
  ABSL_RETURN_IF_ERROR(registry.Register(std::string(kRandomBytesAction),
                                         RandomBytesSchema(),
                                         RandomBytesHandler()));
  return registry.Register(std::string(kNewUuidAction), NewUuidSchema(),
                           NewUuidHandler());
}

absl::Status RegisterEnvironmentActions(actions::ActionRegistry& registry,
                                        CapabilitiesPtr capabilities) {
  if (capabilities == nullptr) {
    return absl::InvalidArgumentError("a policy is required");
  }
  if (!capabilities->environment.any_name &&
      capabilities->environment.names.empty()) {
    return absl::InvalidArgumentError(
        "the environment policy names no variables and does not allow any, so "
        "env_get could only ever refuse");
  }
  return registry.Register(std::string(kEnvGetAction), EnvGetSchema(),
                           EnvGetHandler(std::move(capabilities)));
}

}  // namespace a11::sdk::flow
