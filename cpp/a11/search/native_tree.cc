/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cerrno>
#include <filesystem>
#include <utility>

#include <absl/status/status_macros.h>
#include <absl/strings/match.h>

#include "a11/io/file.h"
#include "a11/io/internal/windows_path.h"
#include "a11/search/tree.h"

#if defined(__unix__) || defined(__APPLE__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace a11::search {
namespace {
class CheckedFile final : public io::Source {
 public:
  CheckedFile(io::File file, io::FileInfo info)
      : file_(std::move(file)), before_(info) {}

  absl::StatusOr<size_t> Read(io::MutableBytes bytes) override {
    ABSL_ASSIGN_OR_RETURN(size_t n, file_.ReadAt(position_, bytes));
    position_ += n;
    if (n == 0) {
      ABSL_ASSIGN_OR_RETURN(auto now, file_.Stat());
      if (now != before_) {
        return absl::AbortedError("Source changed during search");
      }
    }
    return n;
  }

 private:
  io::Offset position_ = 0;
  io::File file_;
  io::FileInfo before_;
};
#if !defined(__unix__) && !defined(__APPLE__)
absl::StatusOr<std::filesystem::path> NativePath(std::string_view path) {
#if defined(_WIN32)
  ABSL_ASSIGN_OR_RETURN(auto wide, io::internal::ToWindowsPath(path));
  return std::filesystem::path(std::move(wide));
#else
  return std::filesystem::path(path);
#endif
}

absl::StatusOr<std::string> Utf8Path(const std::filesystem::path& path) {
#if defined(_WIN32)
  return io::internal::FromWindowsPath(path.native());
#else
  return path.string();
#endif
}

// The generic path adapter follows native ancestor path semantics. Each final
// file open rejects symlinks and special files before reading its contents.
class NativeCursor final : public TreeCursor {
 public:
  explicit NativeCursor(std::filesystem::directory_iterator iterator)
      : iterator_(std::move(iterator)) {}

  absl::StatusOr<std::optional<TreeEntry>> Next() override {
    if (pending_) {
      auto status = *pending_;
      pending_.reset();
      return status;
    }
    if (iterator_ == std::filesystem::directory_iterator{}) {
      return std::nullopt;
    }
    const auto entry = *iterator_;
    std::error_code error;
    const auto kind = entry.symlink_status(error);
    if (error) {
      return absl::ErrnoToStatus(error.value(), "directory entry stat");
    }
    TreeEntry result;
    ABSL_ASSIGN_OR_RETURN(result.identity, Utf8Path(entry.path()));
    ABSL_ASSIGN_OR_RETURN(result.name, Utf8Path(entry.path().filename()));
    result.kind = std::filesystem::is_symlink(kind)     ? EntryKind::kSymlink
                  : std::filesystem::is_directory(kind) ? EntryKind::kDirectory
                  : std::filesystem::is_regular_file(kind) ? EntryKind::kFile
                                                           : EntryKind::kOther;
#if defined(_WIN32)
    const auto attributes = GetFileAttributesW(entry.path().c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      result.kind = EntryKind::kSymlink;
    }
#endif
    iterator_.increment(error);
    if (error) {
      pending_ = absl::ErrnoToStatus(error.value(), "directory enumeration");
    }
    return result;
  }

 private:
  std::filesystem::directory_iterator iterator_;
  std::optional<absl::Status> pending_;
};

class NativeProvider final : public TreeProvider {
 public:
  explicit NativeProvider(std::string root) : root_(std::move(root)) {}

  absl::StatusOr<TreeEntry> Root() override {
    std::error_code error;
    ABSL_ASSIGN_OR_RETURN(auto path, NativePath(root_));
    const auto kind = std::filesystem::symlink_status(path, error);
    if (error) {
      return absl::ErrnoToStatus(error.value(), "root stat");
    }
    ABSL_ASSIGN_OR_RETURN(auto name, Utf8Path(path.filename()));
    return TreeEntry{
        root_,
        std::move(name),
        std::filesystem::is_symlink(kind)        ? EntryKind::kSymlink
        : std::filesystem::is_directory(kind)    ? EntryKind::kDirectory
        : std::filesystem::is_regular_file(kind) ? EntryKind::kFile
                                                 : EntryKind::kOther,
        {},
        {}};
  }

  absl::StatusOr<std::unique_ptr<TreeCursor>> Children(
      const TreeEntry& entry) override {
    std::error_code error;
    ABSL_ASSIGN_OR_RETURN(auto path, NativePath(entry.identity));
    auto iterator = std::filesystem::directory_iterator(path, error);
    if (error) {
      return absl::ErrnoToStatus(error.value(), "open directory");
    }
    return std::make_unique<NativeCursor>(std::move(iterator));
  }

  absl::StatusOr<std::unique_ptr<io::Source>> OpenContent(
      const TreeEntry& entry) override {
    ABSL_ASSIGN_OR_RETURN(auto file, io::File::Open(entry.identity));
    ABSL_ASSIGN_OR_RETURN(auto info, file.Stat());
    return std::make_unique<CheckedFile>(std::move(file), info);
  }

 private:
  std::string root_;
};
#endif
}  // namespace

#if defined(__unix__) || defined(__APPLE__)
namespace {
absl::Status NativeError(std::string_view operation) {
  return absl::ErrnoToStatus(errno, operation);
}

EntryKind Kind(mode_t mode) {
  return S_ISREG(mode)   ? EntryKind::kFile
         : S_ISDIR(mode) ? EntryKind::kDirectory
         : S_ISLNK(mode) ? EntryKind::kSymlink
                         : EntryKind::kOther;
}

absl::Status ValidateRelative(std::string_view path) {
  if (absl::StrContains(path, '\0') || path.starts_with('/')) {
    return absl::InvalidArgumentError("Invalid relative identity");
  }
  while (!path.empty()) {
    const size_t slash = path.find('/');
    const auto component = path.substr(0, slash);
    if (component.empty() || component == "." || component == "..") {
      return absl::InvalidArgumentError("Invalid path component");
    }
    if (slash == std::string_view::npos) {
      break;
    }
    path.remove_prefix(slash + 1);
  }
  return absl::OkStatus();
}

class PosixCursor final : public TreeCursor {
 public:
  PosixCursor(DIR* absl_nonnull directory, std::string prefix)
      : directory_(directory), prefix_(std::move(prefix)) {}

  ~PosixCursor() override { ::closedir(directory_); }

  absl::StatusOr<std::optional<TreeEntry>> Next() override {
    while (true) {
      errno = 0;
      const dirent* entry = ::readdir(directory_);
      if (entry == nullptr) {
        if (errno != 0) {
          return NativeError("readdir");
        }
        return std::nullopt;
      }
      std::string name(entry->d_name);
      if (name == "." || name == "..") {
        continue;
      }
      std::optional<EntryKind> kind;
#if defined(DT_UNKNOWN)
      // Final opens validate type again; unknown entry types still use stat.
      if (entry->d_type != DT_UNKNOWN) {
        kind = entry->d_type == DT_REG   ? EntryKind::kFile
               : entry->d_type == DT_DIR ? EntryKind::kDirectory
               : entry->d_type == DT_LNK ? EntryKind::kSymlink
                                         : EntryKind::kOther;
      }
#endif
      if (!kind) {
        struct stat info{};
        if (::fstatat(::dirfd(directory_), name.c_str(), &info,
                      AT_SYMLINK_NOFOLLOW) < 0) {
          return NativeError("directory entry stat");
        }
        kind = Kind(info.st_mode);
      }
      return TreeEntry{prefix_.empty() ? name : prefix_ + "/" + name,
                       std::move(name),
                       *kind,
                       {},
                       {}};
    }
  }

 private:
  DIR* absl_nonnull directory_;
  std::string prefix_;
};

class PosixProvider final : public TreeProvider {
 public:
  PosixProvider(io::File root, TreeEntry entry)
      : root_(std::move(root)), entry_(std::move(entry)) {}

  absl::StatusOr<TreeEntry> Root() override { return entry_; }

  absl::StatusOr<std::unique_ptr<TreeCursor>> Children(
      const TreeEntry& entry) override {
    ABSL_ASSIGN_OR_RETURN(auto file, Directory(entry.identity));
    DIR* directory = ::fdopendir(file.descriptor());
    if (directory == nullptr) {
      return NativeError("fdopendir");
    }
    // fdopendir owns the descriptor after success; the cursor closes its DIR.
    (void)file.Release();
    return std::make_unique<PosixCursor>(directory, entry.identity);
  }

  absl::StatusOr<std::unique_ptr<io::Source>> OpenContent(
      const TreeEntry& entry) override {
    io::File file;
    if (entry_.kind == EntryKind::kFile && entry.identity == entry_.identity) {
      const int fd = ::fcntl(root_.descriptor(), F_DUPFD_CLOEXEC, 0);
      if (fd < 0) {
        return NativeError("duplicate root file");
      }
      file = io::File::Adopt(fd, io::OpenMode::kRead);
    } else {
      ABSL_RETURN_IF_ERROR(ValidateRelative(entry.identity));
      const size_t slash = entry.identity.rfind('/');
      const auto parent =
          slash == std::string::npos
              ? std::string_view{}
              : std::string_view(entry.identity).substr(0, slash);
      const auto name = slash == std::string::npos
                            ? entry.identity
                            : entry.identity.substr(slash + 1);
      ABSL_ASSIGN_OR_RETURN(auto directory, Directory(parent));
      int fd;
      do {
        fd = ::openat(directory.descriptor(), name.c_str(),
                      O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
      } while (fd < 0 && errno == EINTR);
      if (fd < 0) {
        return NativeError("openat file");
      }
      file = io::File::Adopt(fd, io::OpenMode::kRead);
      struct stat info{};
      if (::fstat(fd, &info) < 0) {
        return NativeError("opened file stat");
      }
      if (!S_ISREG(info.st_mode)) {
        return absl::FailedPreconditionError("Expected a regular file");
      }
    }
    ABSL_ASSIGN_OR_RETURN(auto info, file.Stat());
    return std::make_unique<CheckedFile>(std::move(file), info);
  }

 private:
  absl::StatusOr<io::File> Directory(std::string_view identity) const {
    ABSL_RETURN_IF_ERROR(ValidateRelative(identity));
    int fd;
    do {
      fd =
          ::openat(root_.descriptor(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
      return NativeError("open root directory");
    }
    auto file = io::File::Adopt(fd, io::OpenMode::kRead);
    while (!identity.empty()) {
      const size_t slash = identity.find('/');
      const std::string component(identity.substr(0, slash));
      do {
        fd = ::openat(file.descriptor(), component.c_str(),
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
      } while (fd < 0 && errno == EINTR);
      if (fd < 0) {
        return NativeError("openat directory");
      }
      file = io::File::Adopt(fd, io::OpenMode::kRead);
      if (slash == std::string_view::npos) {
        break;
      }
      identity.remove_prefix(slash + 1);
    }
    return file;
  }

  io::File root_;
  TreeEntry entry_;
};
}  // namespace
#endif
absl::StatusOr<std::unique_ptr<TreeProvider>> NativeTree(std::string root) {
  if (root.empty() || absl::StrContains(root, '\0')) {
    return absl::InvalidArgumentError("Invalid tree root");
  }
#if defined(__unix__) || defined(__APPLE__)
  int fd;
  do {
    fd = ::open(root.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return NativeError("open tree root");
  }
  auto file = io::File::Adopt(fd, io::OpenMode::kRead);
  struct stat info{};
  if (::fstat(fd, &info) < 0) {
    return NativeError("root stat");
  }
  if (!S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode)) {
    return absl::FailedPreconditionError(
        "Expected a directory or regular file");
  }
  const std::string name = std::filesystem::path(root).filename().string();
  TreeEntry entry{S_ISDIR(info.st_mode) ? std::string{} : name,
                  name,
                  Kind(info.st_mode),
                  {},
                  {}};
  return std::make_unique<PosixProvider>(std::move(file), std::move(entry));
#else
  return std::make_unique<NativeProvider>(std::move(root));
#endif
}
}  // namespace a11::search
