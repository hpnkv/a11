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

#include "a11/search/git_tree.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include <absl/status/status_macros.h>
#include <git2.h>

namespace a11::search {
namespace {
absl::Status GitError(int code, std::string_view operation) {
  const auto* error = git_error_last();
  auto status = code == GIT_ENOTFOUND      ? absl::StatusCode::kNotFound
                : code == GIT_EINVALIDSPEC ? absl::StatusCode::kInvalidArgument
                                           : absl::StatusCode::kDataLoss;
  return absl::Status(status, std::string(operation) + ": " +
                                  (error != nullptr && error->message != nullptr
                                       ? error->message
                                       : "Git object unavailable"));
}

std::string Oid(const git_oid* id) {
  char buffer[GIT_OID_HEXSZ + 1]{};
  git_oid_tostr(buffer, sizeof(buffer), id);
  return buffer;
}

absl::StatusOr<git_oid> Parse(std::string_view text) {
  if (text.size() != GIT_OID_HEXSZ) {
    return absl::InvalidArgumentError("Expected full Git object identity");
  }
  git_oid id{};
  const int code = git_oid_fromstrn(&id, text.data(), text.size());
  if (code < 0) {
    return GitError(code, "parse object identity");
  }
  return id;
}

struct Repository {
  git_repository* value = nullptr;

  ~Repository() {
    git_repository_free(value);
    git_libgit2_shutdown();
  }
};

class Cursor final : public TreeCursor {
 public:
  Cursor(std::shared_ptr<Repository> repository, git_tree* tree)
      : repository_(std::move(repository)), tree_(tree) {}

  ~Cursor() override { git_tree_free(tree_); }

  absl::StatusOr<std::optional<TreeEntry>> Next() override {
    if (at_ == git_tree_entrycount(tree_)) {
      return std::nullopt;
    }
    const auto* entry = git_tree_entry_byindex(tree_, at_++);
    const auto mode = git_tree_entry_filemode(entry);
    const auto kind =
        mode == GIT_FILEMODE_TREE   ? EntryKind::kDirectory
        : mode == GIT_FILEMODE_LINK ? EntryKind::kSymlink
        : mode == GIT_FILEMODE_BLOB || mode == GIT_FILEMODE_BLOB_EXECUTABLE
            ? EntryKind::kFile
            : EntryKind::kOther;
    auto identity = Oid(git_tree_entry_id(entry));
    return TreeEntry{identity,
                     git_tree_entry_name(entry),
                     kind,
                     {},
                     kind == EntryKind::kFile ? identity : std::string{}};
  }

 private:
  std::shared_ptr<Repository> repository_;
  git_tree* tree_;
  size_t at_ = 0;
};

class BlobSource final : public io::Source, public io::RandomAccess {
 public:
  BlobSource(std::shared_ptr<Repository> repository, git_blob* blob)
      : repository_(std::move(repository)), blob_(blob) {}

  ~BlobSource() override { git_blob_free(blob_); }

  absl::StatusOr<size_t> Read(io::MutableBytes bytes) override {
    ABSL_ASSIGN_OR_RETURN(auto n, ReadAt(position_, bytes));
    position_ += n;
    return n;
  }

  absl::StatusOr<size_t> ReadAt(io::Offset offset,
                                io::MutableBytes bytes) const override {
    const auto length = git_blob_rawsize(blob_);
    if (offset >= length) {
      return 0;
    }
    const size_t n = static_cast<size_t>(
        std::min<io::Offset>(bytes.size(), length - offset));
    if (n) {
      std::memcpy(bytes.data(),
                  static_cast<const char*>(git_blob_rawcontent(blob_)) + offset,
                  n);
    }
    return n;
  }

 private:
  std::shared_ptr<Repository> repository_;
  git_blob* blob_;
  io::Offset position_ = 0;
};

class StreamSource final : public io::Source {
 public:
  StreamSource(std::shared_ptr<Repository> repository, git_odb_stream* stream,
               size_t length)
      : repository_(std::move(repository)),
        stream_(stream),
        remaining_(length) {}

  ~StreamSource() override { git_odb_stream_free(stream_); }

  absl::StatusOr<size_t> Read(io::MutableBytes bytes) override {
    const size_t want =
        std::min({bytes.size(), remaining_, static_cast<size_t>(INT_MAX)});
    if (!want) {
      return 0;
    }
    const int n = git_odb_stream_read(stream_, bytes.data(), want);
    if (n < 0) {
      return GitError(n, "read blob stream");
    }
    if (n == 0 || static_cast<size_t>(n) > want) {
      return absl::DataLossError("Invalid Git stream progress");
    }
    remaining_ -= static_cast<size_t>(n);
    return static_cast<size_t>(n);
  }

 private:
  std::shared_ptr<Repository> repository_;
  git_odb_stream* stream_;
  size_t remaining_;
};

class Provider final : public TreeProvider {
 public:
  Provider(std::shared_ptr<Repository> repository, std::string root,
           GitTreeOptions options)
      : repository_(std::move(repository)),
        root_(std::move(root)),
        options_(options) {}

  absl::StatusOr<TreeEntry> Root() override {
    return TreeEntry{root_, "tree", EntryKind::kDirectory, {}, {}};
  }

  absl::StatusOr<std::unique_ptr<TreeCursor>> Children(
      const TreeEntry& entry) override {
    ABSL_ASSIGN_OR_RETURN(auto id, Parse(entry.identity));
    git_tree* tree = nullptr;
    const int code = git_tree_lookup(&tree, repository_->value, &id);
    if (code < 0) {
      return GitError(code, "open tree");
    }
    return std::make_unique<Cursor>(repository_, tree);
  }

  absl::StatusOr<std::unique_ptr<io::Source>> OpenContent(
      const TreeEntry& entry) override {
    if (entry.kind != EntryKind::kFile || entry.identity != entry.revision) {
      return absl::InvalidArgumentError("Git blob identity/revision mismatch");
    }
    ABSL_ASSIGN_OR_RETURN(auto id, Parse(entry.identity));
    git_odb* raw = nullptr;
    int code = git_repository_odb(&raw, repository_->value);
    if (code < 0) {
      return GitError(code, "open object database");
    }
    std::unique_ptr<git_odb, decltype(&git_odb_free)> odb(raw, git_odb_free);
    size_t length = 0;
    git_object_t type = GIT_OBJECT_INVALID;
    code = git_odb_read_header(&length, &type, odb.get(), &id);
    if (code < 0) {
      return GitError(code, "read object header");
    }
    if (type != GIT_OBJECT_BLOB) {
      return absl::InvalidArgumentError("Expected Git blob");
    }
    const size_t materialized_length = length;
    git_odb_stream* stream = nullptr;
    code = git_odb_open_rstream(&stream, &length, &type, odb.get(), &id);
    if (code == 0) {
      return std::make_unique<StreamSource>(repository_, stream, length);
    }
    if (code != GIT_PASSTHROUGH && code != GIT_ENOTFOUND && code != GIT_ERROR) {
      return GitError(code, "open blob stream");
    }
    if (materialized_length > options_.max_materialized_blob_bytes) {
      return absl::ResourceExhaustedError(
          "Packed Git blob exceeds materialization budget");
    }
    git_blob* blob = nullptr;
    code = git_blob_lookup(&blob, repository_->value, &id);
    if (code < 0) {
      return GitError(code, "open blob");
    }
    return std::make_unique<BlobSource>(repository_, blob);
  }

 private:
  std::shared_ptr<Repository> repository_;
  std::string root_;
  GitTreeOptions options_;
};
}  // namespace

absl::StatusOr<std::unique_ptr<TreeProvider>> GitTree(std::string path,
                                                      std::string revision,
                                                      GitTreeOptions options) {
  if (path.empty() || path.find('\0') != std::string::npos ||
      revision.empty() || revision.find('\0') != std::string::npos) {
    return absl::InvalidArgumentError("Invalid Git repository or revision");
  }
  const int initialized = git_libgit2_init();
  if (initialized < 0) {
    return GitError(initialized, "initialize libgit2");
  }
  auto repository = std::make_shared<Repository>();
  int code = git_repository_open_ext(&repository->value, path.c_str(),
                                     GIT_REPOSITORY_OPEN_NO_SEARCH, nullptr);
  if (code < 0) {
    return GitError(code, "open repository");
  }
  git_object* object = nullptr;
  code = git_revparse_single(&object, repository->value, revision.c_str());
  if (code < 0) {
    return GitError(code, "resolve revision");
  }
  std::unique_ptr<git_object, decltype(&git_object_free)> resolved(
      object, git_object_free);
  git_object* tree = nullptr;
  code = git_object_peel(&tree, object, GIT_OBJECT_TREE);
  if (code < 0) {
    return GitError(code, "resolve tree");
  }
  const std::string root = Oid(git_object_id(tree));
  git_object_free(tree);
  return std::make_unique<Provider>(std::move(repository), root, options);
}
}  // namespace a11::search
