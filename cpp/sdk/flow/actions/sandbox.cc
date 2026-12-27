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

#include "sdk/flow/actions/sandbox.h"
#if defined(_WIN32)
#include "sdk/flow/actions/sandbox_windows.h"
#endif

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>
#include <absl/strings/str_replace.h>
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

namespace a11::sdk::flow {
namespace {

#if defined(__linux__) && !defined(__ANDROID__)

// Declare the versioned Landlock ABI locally and probe it at runtime.

#ifndef SYS_landlock_create_ruleset
#if defined(__x86_64__)
constexpr long kLandlockCreateRuleset = 444;
constexpr long kLandlockAddRule = 445;
constexpr long kLandlockRestrictSelf = 446;
#elif defined(__aarch64__)
constexpr long kLandlockCreateRuleset = 444;
constexpr long kLandlockAddRule = 445;
constexpr long kLandlockRestrictSelf = 446;
#else
constexpr long kLandlockCreateRuleset = -1;
constexpr long kLandlockAddRule = -1;
constexpr long kLandlockRestrictSelf = -1;
#endif
#else
constexpr long kLandlockCreateRuleset = SYS_landlock_create_ruleset;
constexpr long kLandlockAddRule = SYS_landlock_add_rule;
constexpr long kLandlockRestrictSelf = SYS_landlock_restrict_self;
#endif

constexpr std::uint32_t kCreateRulesetVersion = 1U << 0;

struct LandlockRulesetAttr {
  std::uint64_t handled_access_fs;
  std::uint64_t handled_access_net;
};

struct LandlockPathBeneathAttr {
  std::uint64_t allowed_access;
  std::int32_t parent_fd;
} __attribute__((packed));

// Filesystem rights in Landlock ABI versions 1 through 5.
constexpr std::uint64_t kAccessFsExecute = 1ULL << 0;
constexpr std::uint64_t kAccessFsWriteFile = 1ULL << 1;
constexpr std::uint64_t kAccessFsReadFile = 1ULL << 2;
constexpr std::uint64_t kAccessFsReadDir = 1ULL << 3;
constexpr std::uint64_t kAccessFsRemoveDir = 1ULL << 4;
constexpr std::uint64_t kAccessFsRemoveFile = 1ULL << 5;
constexpr std::uint64_t kAccessFsMakeChar = 1ULL << 6;
constexpr std::uint64_t kAccessFsMakeDir = 1ULL << 7;
constexpr std::uint64_t kAccessFsMakeReg = 1ULL << 8;
constexpr std::uint64_t kAccessFsMakeSock = 1ULL << 9;
constexpr std::uint64_t kAccessFsMakeFifo = 1ULL << 10;
constexpr std::uint64_t kAccessFsMakeBlock = 1ULL << 11;
constexpr std::uint64_t kAccessFsMakeSym = 1ULL << 12;
constexpr std::uint64_t kAccessFsRefer = 1ULL << 13;     // ABI 2
constexpr std::uint64_t kAccessFsTruncate = 1ULL << 14;  // ABI 3
constexpr std::uint64_t kAccessFsIoctlDev = 1ULL << 15;  // ABI 5

constexpr std::uint64_t kAccessNetBindTcp = 1ULL << 0;  // ABI 4
constexpr std::uint64_t kAccessNetConnectTcp = 1ULL << 1;

constexpr int kRuleTypePathBeneath = 1;

/// The rights this library asks the kernel to arbitrate, given @p abi.
///
/// Include only rights supported by the running ABI; unsupported rights fail
/// ruleset creation.
std::uint64_t HandledFilesystemRights(int abi) {
  std::uint64_t handled =
      kAccessFsExecute | kAccessFsWriteFile | kAccessFsReadFile |
      kAccessFsReadDir | kAccessFsRemoveDir | kAccessFsRemoveFile |
      kAccessFsMakeChar | kAccessFsMakeDir | kAccessFsMakeReg |
      kAccessFsMakeSock | kAccessFsMakeFifo | kAccessFsMakeBlock |
      kAccessFsMakeSym;
  if (abi >= 2) {
    handled |= kAccessFsRefer;
  }
  if (abi >= 3) {
    handled |= kAccessFsTruncate;
  }
  if (abi >= 5) {
    handled |= kAccessFsIoctlDev;
  }
  return handled;
}

/// The rights Landlock accepts on a rule whose target is not a directory.
///
/// Landlock rejects directory rights on regular files. Use this subset for
/// runtime files such as `/etc/ld.so.cache`, `/dev/null` and the program.
std::uint64_t FileRights(int abi) {
  std::uint64_t rights =
      kAccessFsExecute | kAccessFsWriteFile | kAccessFsReadFile;
  if (abi >= 3) {
    rights |= kAccessFsTruncate;
  }
  if (abi >= 5) {
    rights |= kAccessFsIoctlDev;
  }
  return rights;
}

std::uint64_t ReadRights(int abi) {
  std::uint64_t rights = kAccessFsReadFile | kAccessFsReadDir;
  (void)abi;
  return rights;
}

std::uint64_t WriteRights(int abi) {
  std::uint64_t rights = kAccessFsWriteFile | kAccessFsMakeReg |
                         kAccessFsMakeDir | kAccessFsRemoveFile |
                         kAccessFsRemoveDir | kAccessFsMakeSym |
                         kAccessFsMakeFifo | kAccessFsMakeSock;
  if (abi >= 2) {
    // Without this a rename or a link across two directories in the ruleset is
    // refused, which is what `write_file`'s atomic temp-and-rename does.
    rights |= kAccessFsRefer;
  }
  if (abi >= 3) {
    rights |= kAccessFsTruncate;
  }
  return rights;
}

long CreateRuleset(const LandlockRulesetAttr* attributes, std::size_t size,
                   std::uint32_t flags) {
  if (kLandlockCreateRuleset < 0) {
    errno = ENOSYS;
    return -1;
  }
  return ::syscall(kLandlockCreateRuleset, attributes, size, flags);
}

long AddRule(int ruleset_fd, int rule_type, const void* attributes,
             std::uint32_t flags) {
  return ::syscall(kLandlockAddRule, ruleset_fd, rule_type, attributes, flags);
}

int ProbeAbiVersion() {
  const long version = CreateRuleset(nullptr, 0, kCreateRulesetVersion);
  return version < 0 ? 0 : static_cast<int>(version);
}

#endif

#if defined(__APPLE__) && TARGET_OS_OSX

/// Quotes a path for a Seatbelt profile literal.
///
/// Escapes quotes and backslashes so a path cannot change the profile source.
std::string QuoteForProfile(std::string_view path) {
  return absl::StrCat(
      "\"", absl::StrReplaceAll(path, {{"\\", "\\\\"}, {"\"", "\\\""}}), "\"");
}

#endif

}  // namespace

const SandboxAvailability& Availability() {
  static const SandboxAvailability probed = []() {
    SandboxAvailability found;
#if defined(__linux__) && !defined(__ANDROID__)
    found.abi_version = ProbeAbiVersion();
    if (found.abi_version <= 0) {
      found.why_not =
          "this kernel has no Landlock (it arrived in 5.13), or it is disabled";
      return found;
    }
    found.kind = SandboxKind::kLandlock;
    found.confines_reads = true;
    found.confines_writes = true;
    // Network confinement requires ABI 4 or later.
    found.confines_network = found.abi_version >= 4;
#elif defined(__APPLE__) && TARGET_OS_OSX
    if (::access("/usr/bin/sandbox-exec", X_OK) != 0) {
      found.why_not = "/usr/bin/sandbox-exec is not there";
      return found;
    }
    found.kind = SandboxKind::kSeatbelt;
    // Reads are *not* confined here.
    found.confines_reads = false;
    found.confines_writes = true;
    found.confines_network = true;
#elif defined(_WIN32)
    found = internal::ProbeWindowsSandbox();
#else
    found.why_not = "no native sandbox mechanism is available on this platform";
#endif
    return found;
  }();
  return probed;
}

Sandbox::Sandbox(const Capabilities& capabilities, std::string_view program)
    : pending_(
          PendingPrepare{.capabilities = &capabilities, .program = program}) {}

Sandbox::~Sandbox() {
#if defined(__linux__) && !defined(__ANDROID__)
  if (ruleset_fd_ >= 0) {
    ::close(ruleset_fd_);
    ruleset_fd_ = -1;
  }
#endif
}

absl::StatusOr<std::shared_ptr<Sandbox>> Sandbox::Prepare(
    const Capabilities& capabilities, std::string_view program) {
  return CreateShared(capabilities, program);
}

absl::Status Sandbox::Initialize() {
  const PendingPrepare params = *pending_;
  pending_.reset();
  const Capabilities& capabilities = *params.capabilities;
  const std::string_view program = params.program;
  const ProcessPolicy& process = capabilities.process;
  const FilesystemPolicy& filesystem = capabilities.filesystem;

  const bool wanted = process.sandbox != SandboxRequest::kNever;
  if (!wanted) {
    description_ = "not requested";
    return absl::OkStatus();
  }
  // No filesystem roots are available for an unrestricted policy.
  if (filesystem.unrestricted || filesystem.roots.empty()) {
    if (process.sandbox == SandboxRequest::kRequired) {
      return absl::FailedPreconditionError(
          "the process policy requires a sandbox, but the filesystem policy "
          "names no roots to confine the child to; set roots, or set "
          "sandbox: preferred");
    }
    description_ = "no roots to confine to";
    return absl::OkStatus();
  }

  const SandboxAvailability& available = Availability();
  if (available.kind == SandboxKind::kNone) {
    if (process.sandbox == SandboxRequest::kRequired) {
      // `required` must not fall back from
      // kernel enforcement to library checks.
      return absl::FailedPreconditionError(absl::StrCat(
          "the process policy requires a sandbox and this system cannot "
          "provide one: ",
          available.why_not));
    }
    description_ = absl::StrCat("unavailable: ", available.why_not);
    return absl::OkStatus();
  }

#if defined(_WIN32)
  ABSL_ASSIGN_OR_RETURN(restriction_,
                        internal::PrepareWindowsSandbox(capabilities, program));
  kind_ = SandboxKind::kProcessContainer;
  description_ = absl::StrCat(
      "Windows ProcessContainer over ", filesystem.roots.size(), " roots, ",
      filesystem.writable ? "workspace read/write" : "workspace read-only",
      ", ",
      capabilities.network.enabled ? "network allowed" : "network refused");
  return absl::OkStatus();
#elif defined(__linux__) && !defined(__ANDROID__)
  const int abi = available.abi_version;
  LandlockRulesetAttr attributes{};
  attributes.handled_access_fs = HandledFilesystemRights(abi);
  if (abi >= 4 && !capabilities.network.enabled) {
    attributes.handled_access_net = kAccessNetBindTcp | kAccessNetConnectTcp;
  }
  const std::size_t attribute_size =
      abi >= 4 ? sizeof(attributes) : sizeof(attributes.handled_access_fs);
  const long ruleset = CreateRuleset(&attributes, attribute_size, 0);
  if (ruleset < 0) {
    return absl::UnavailableError(absl::StrCat(
        "cannot create a Landlock ruleset: ", std::strerror(errno)));
  }
  ruleset_fd_ = static_cast<int>(ruleset);

  const auto allow = [this, abi](std::string_view path,
                                 std::uint64_t rights) -> absl::Status {
    const int directory_fd =
        ::open(std::string(path).c_str(), O_PATH | O_CLOEXEC | O_DIRECTORY);
    const bool directory = directory_fd >= 0;
    // A root that is not there cannot be granted, and is not a reason to refuse
    // to run: the policy already refuses paths under it.
    const int file_fd =
        directory ? directory_fd
                  : ::open(std::string(path).c_str(), O_PATH | O_CLOEXEC);
    if (file_fd < 0) {
      return absl::OkStatus();
    }
    LandlockPathBeneathAttr rule{};
    rule.allowed_access = rights & HandledFilesystemRights(abi);
    if (!directory) {
      rule.allowed_access &= FileRights(abi);
    }
    if (rule.allowed_access == 0) {
      // Nothing left to grant, and an empty rule is itself an EINVAL.
      ::close(file_fd);
      return absl::OkStatus();
    }
    rule.parent_fd = file_fd;
    const long added = AddRule(ruleset_fd_, kRuleTypePathBeneath, &rule, 0);
    const int reason = errno;
    ::close(file_fd);
    if (added < 0) {
      return absl::UnavailableError(
          absl::StrCat("cannot allow '", path,
                       "' through Landlock: ", std::strerror(reason)));
    }
    return absl::OkStatus();
  };

  for (const std::string& root : filesystem.roots) {
    std::uint64_t rights = ReadRights(abi);
    if (filesystem.writable) {
      rights |= WriteRights(abi);
    }
    ABSL_RETURN_IF_ERROR(allow(root, rights));
  }
  for (const std::string& root : process.read_roots) {
    ABSL_RETURN_IF_ERROR(allow(root, ReadRights(abi)));
  }
  for (const std::string& root : process.write_roots) {
    ABSL_RETURN_IF_ERROR(allow(root, ReadRights(abi) | WriteRights(abi)));
  }
  // Permit read and execute access to the program and its runtime libraries.
  for (const std::string_view essential :
       {"/usr", "/lib", "/lib64", "/bin", "/sbin", "/etc/ld.so.cache",
        "/etc/ld.so.preload", "/proc/self", "/dev/null", "/dev/urandom",
        "/dev/zero"}) {
    ABSL_RETURN_IF_ERROR(allow(
        essential, kAccessFsReadFile | kAccessFsReadDir | kAccessFsExecute));
  }
  ABSL_RETURN_IF_ERROR(
      allow("/dev/null", kAccessFsReadFile | kAccessFsWriteFile));
  if (!program.empty() && program.front() == '/') {
    ABSL_RETURN_IF_ERROR(allow(program, kAccessFsReadFile | kAccessFsExecute));
  }
  kind_ = SandboxKind::kLandlock;
  description_ =
      absl::StrCat("landlock abi ", abi, " over ", filesystem.roots.size(),
                   filesystem.roots.size() == 1 ? " root" : " roots",
                   filesystem.writable ? " (read/write)" : " (read-only)",
                   available.confines_network && !capabilities.network.enabled
                       ? ", tcp refused"
                       : ", network not confined");
  return absl::OkStatus();

#elif defined(__APPLE__) && TARGET_OS_OSX
  // Built before the fork, and passed as argv: sandbox_init() allocates, and
  // the child of a fork in a threaded process must not.
  std::vector<std::string> lines;
  lines.emplace_back("(version 1)");
  // Apple's own base profile, and the reason reads are not confined here.
  lines.emplace_back("(import \"bsd.sb\")");
  lines.emplace_back("(deny default)");
  lines.emplace_back("(allow process-exec)");
  lines.emplace_back("(allow process-fork)");
  lines.emplace_back("(allow signal (target self))");
  // Denied before anything is allowed back, so a root that happens to contain a
  // socket does not become a way out.
  if (!capabilities.network.enabled) {
    lines.emplace_back("(deny network*)");
  } else {
    lines.emplace_back("(allow network-outbound)");
    lines.emplace_back("(allow system-socket)");
  }

  std::vector<std::string> subpaths;
  subpaths.reserve(filesystem.roots.size() + process.write_roots.size());
  for (const std::string& root : filesystem.roots) {
    subpaths.push_back(absl::StrCat("(subpath ", QuoteForProfile(root), ")"));
  }
  std::vector<std::string> writable_subpaths;
  if (filesystem.writable) {
    writable_subpaths = subpaths;
  }
  for (const std::string& root : process.write_roots) {
    const std::string clause =
        absl::StrCat("(subpath ", QuoteForProfile(root), ")");
    subpaths.push_back(clause);
    writable_subpaths.push_back(clause);
  }
  for (const std::string& root : process.read_roots) {
    subpaths.push_back(absl::StrCat("(subpath ", QuoteForProfile(root), ")"));
  }
  const std::string roots = absl::StrJoin(subpaths, " ");
  lines.push_back(absl::StrCat("(allow file-read* ", roots, ")"));
  if (!writable_subpaths.empty()) {
    lines.push_back(absl::StrCat("(allow file-write* ",
                                 absl::StrJoin(writable_subpaths, " "), ")"));
  }
  // Its own output, which is the one thing the child is certainly meant to do.
  lines.emplace_back("(allow file-write* (literal \"/dev/null\"))");
  lines.emplace_back(
      "(allow file-read* file-write* (literal \"/dev/stdout\") "
      "(literal \"/dev/stderr\") (literal \"/dev/stdin\"))");
  if (!program.empty() && program.front() == '/') {
    lines.push_back(absl::StrCat("(allow file-read* (literal ",
                                 QuoteForProfile(program), "))"));
  }
  // bsd.sb permits dynamic runtimes. Deny sensitive user data explicitly.
  if (const char* home = std::getenv("HOME");
      home != nullptr && *home != '\0') {
    std::vector<std::string> denied;
    for (const std::string_view suffix :
         {"/.ssh",
          "/.gnupg",
          "/.aws",
          "/.azure",
          "/.config/gcloud",
          "/.gcloud",
          "/.kube",
          "/.docker",
          "/.password-store",
          "/.1password",
          "/.op",
          "/.local/share/keyrings",
          "/Library/Keychains",
          "/Library/Messages",
          "/Library/Mail",
          "/Library/Cookies",
          "/Library/Application Support/Google/Chrome",
          "/Library/Application Support/Chromium",
          "/Library/Application Support/Firefox",
          "/Library/Application Support/Microsoft Edge",
          "/Library/Application Support/Arc",
          "/Library/Application Support/BraveSoftware",
          "/Library/Safari",
          "/.bash_history",
          "/.zsh_history",
          "/.python_history",
          "/.netrc",
          "/.git-credentials",
          "/.env",
          "/.envrc"}) {
      denied.push_back(absl::StrCat(
          "(subpath ", QuoteForProfile(absl::StrCat(home, suffix)), ")"));
    }
    lines.push_back(
        absl::StrCat("(deny file-read* ", absl::StrJoin(denied, " "), ")"));
  }
  profile_ = absl::StrJoin(lines, "\n");
  kind_ = SandboxKind::kSeatbelt;
  description_ = absl::StrCat(
      "seatbelt over ", filesystem.roots.size(),
      filesystem.roots.size() == 1 ? " root" : " roots", ": ",
      filesystem.writable ? "writes confined" : "workspace read-only", ", ",
      process.write_roots.size(), " writable scratch roots",
      capabilities.network.enabled ? ", network allowed" : ", network refused",
      // Include the macOS read limitation in the action's description.
      ", general reads not confined; sensitive user data refused (macOS)");
  return absl::OkStatus();
#else
  return absl::OkStatus();
#endif
}

int Sandbox::Apply() const {
#if defined(__linux__) && !defined(__ANDROID__)
  if (kind_ != SandboxKind::kLandlock || ruleset_fd_ < 0) {
    return 0;
  }
  // Both of these are bare syscalls against things prepared before the fork,
  // which is what makes this frame safe to be in after one.
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return errno;
  }
  if (::syscall(kLandlockRestrictSelf, ruleset_fd_, 0) != 0) {
    return errno;
  }
  return 0;
#else
  // Elsewhere confinement is applied by what is exec'd, not by this frame.
  return 0;
#endif
}

std::vector<std::string> Sandbox::WrapCommand(
    std::string_view program, const std::vector<std::string>& arguments) const {
  if (kind_ != SandboxKind::kSeatbelt) {
    return arguments;
  }
  std::vector<std::string> wrapped;
  wrapped.reserve(arguments.size() + 3);
  wrapped.emplace_back("-p");
  wrapped.push_back(profile_);
  wrapped.emplace_back(program);
  for (const std::string& argument : arguments) {
    wrapped.push_back(argument);
  }
  return wrapped;
}

std::string Sandbox::WrapProgram(std::string_view program) const {
  if (kind_ != SandboxKind::kSeatbelt) {
    return std::string(program);
  }
  return "/usr/bin/sandbox-exec";
}

std::string Sandbox::Describe() const {
  return description_;
}

}  // namespace a11::sdk::flow
