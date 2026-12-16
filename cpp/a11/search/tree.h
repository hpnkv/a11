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

/**
 * @file
 * @brief Traverse and search caller-provided trees with bounded execution.
 *
 * Provider identities are opaque. Native and memory adapters use the same
 * traversal and exact search. Discovery is lazy; pruning avoids opening
 * content. Workers and queues are bounded and all accepted tasks finish before
 * return. Callbacks serialize and apply backpressure. A source error preserves
 * results from other sources and marks the operation incomplete. Revisions
 * must name immutable contents before an index may exclude a current source.
 */

#ifndef A11_SEARCH_TREE_H_
#define A11_SEARCH_TREE_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "a11/concurrency/blocking_pool.h"
#include "a11/search/index.h"
#include "a11/search/scan.h"

namespace a11::search {
enum class EntryKind { kFile, kDirectory, kSymlink, kOther };

struct TreeEntry {
  /// Stable opaque provider key, used for cycle checks and content access.
  /// Distinct from the display component name and generated relative path.
  std::string identity;
  std::string name;
  EntryKind kind = EntryKind::kFile;
  std::optional<DocumentId> index_id;  ///< Optional stable application ID.
  /// Nonempty only for authoritative immutable contents, checked by
  /// OpenContent.
  std::string revision;
};

class TreeCursor {
 public:
  virtual ~TreeCursor() = default;
  /// Returns one owned descriptor, nullopt at terminal EOF, or a source error.
  /// Calls serialize. Partially unavailable enumeration reports a status,
  /// without presenting its available prefix as a complete directory.
  virtual absl::StatusOr<std::optional<TreeEntry>> Next() = 0;
};

/// Providers do not throw. Enumeration runs on one caller; OpenContent may run
/// concurrently. Entry identities are opaque to the traversal algorithm.
/// Indexed revisions must identify exactly the bytes returned by OpenContent.
/// Keep the provider live through traversal, workers and returned source use.
/// Custom sources return Aborted when a pinned revision cannot be supplied.
class TreeProvider {
 public:
  virtual ~TreeProvider() = default;
  /// Returns an owned root descriptor; the root may itself be a file.
  virtual absl::StatusOr<TreeEntry> Root() = 0;
  /// Opens lazy enumeration of one directory, without opening file contents.
  virtual absl::StatusOr<std::unique_ptr<TreeCursor>> Children(
      const TreeEntry& directory) = 0;
  /// Returns an owned sequential source, pinned to file.revision when nonempty.
  /// An unavailable or changed revision returns a status, not empty content.
  virtual absl::StatusOr<std::unique_ptr<io::Source>> OpenContent(
      const TreeEntry& file) = 0;
};

/// Callback-only borrowed entry, display path and match. Copy identities/ranges
/// or explicitly retain source storage before returning from the callback.
struct TreeMatch {
  const TreeEntry& entry;
  std::string_view relative_path;
  const Event& event;
};

struct Issue {
  std::string_view identity;
  std::string_view relative_path;
  absl::Status status = {};
  /// Aborted means previously emitted rows for this source are invalid.
  bool invalidates_matches = false;
};

using TreeVisitor = std::function<absl::StatusOr<bool>(const TreeMatch&)>;
using IssueVisitor = std::function<absl::Status(const Issue&)>;
using TreeFilter =
    std::function<absl::StatusOr<bool>(const TreeEntry&, std::string_view)>;

using DocumentIdentity = std::function<absl::StatusOr<DocumentId>(
    const TreeEntry&, std::string_view)>;

enum class WalkDecision { kContinue, kPrune, kStop };
using WalkVisitor = std::function<absl::StatusOr<WalkDecision>(
    const TreeEntry&, std::string_view)>;

struct WalkOptions {
  io::Control control = {};
  io::Offset max_entries = 1000000;
  size_t max_depth = 64;
};

struct WalkResult {
  io::Offset visited = 0;
  io::Offset issues = 0;
  bool stopped = false;
  absl::Status status = {};

  bool complete() const { return status.ok() && !stopped && issues == 0; }
};

/// Lazy depth-first enumeration. Pruning a directory avoids opening it. Cursor
/// and cycle/depth failures report issues and preserve other subtrees. Visitor
/// and issue views expire on return. This direct path creates no worker tasks.
WalkResult WalkTree(TreeProvider& provider, WalkVisitor visit,
                    const WalkOptions& options = {}, IssueVisitor issue = {});

struct TreeProgress {
  io::Offset discovered = 0;
  io::Offset files_scanned = 0;
  io::Offset bytes_read = 0;
  io::Offset matches = 0;
  io::Offset issues = 0;
};

using ProgressVisitor = std::function<absl::Status(const TreeProgress&)>;
/// Discovery preserves provider traversal order through serial execution;
/// unordered permits interleaved file results on caller-owned workers. Native
/// filesystem enumeration order is not a lexical sorting guarantee.
enum class Ordering { kDiscovery, kUnordered };

struct TreeOptions {
  ScanOptions scan = {};
  /// Borrowed pool for unordered execution. Null uses direct serial scanning.
  a11::BlockingPool* absl_nullable pool = nullptr;
  size_t workers = 0;  ///< Zero chooses the supplied pool's concurrency.
  /// Bounds queued files and, for native parallel discovery, subtrees. Each
  /// worker additionally holds up to four files or one subtree, its traversal
  /// stack and scan scratch. File contents open one at a time per worker.
  size_t max_pending_sources = 32;
  io::Offset max_total_bytes = std::numeric_limits<io::Offset>::max();
  /// Serialized snapshots, at most once per interval and at final completion.
  ProgressVisitor progress = {};
  absl::Duration progress_interval = absl::Milliseconds(100);
  io::Offset max_sources = 1000000;
  size_t max_depth = 64;
  Ordering ordering = Ordering::kDiscovery;
  /// Borrowed immutable generation. Missing/stale/observed coverage falls back
  /// to scanning. Use the same ID projection for indexing and searching.
  const TrigramSnapshot* absl_nullable index = nullptr;
  IndexQueryOptions index_options = {};
  /// Optional catalog projection, shared with indexing prefabs. Used only when
  /// an index can exclude sources; callbacks serialize with result delivery.
  DocumentIdentity identify = {};
};

struct TreeResult {
  io::Offset discovered = 0;
  io::Offset files_scanned = 0;
  io::Offset files_pruned = 0;
  io::Offset issues = 0;
  io::Offset bytes_read = 0;
  io::Offset matches = 0;
  StopReason stop = StopReason::kComplete;
  absl::Status status = {};
  bool incomplete = false;
  Strategy strategy = Strategy::kRe2;

  bool complete() const {
    return !incomplete && status.ok() && stop == StopReason::kComplete;
  }
};

/// Serialized, lazy depth-first provider discovery, bounded pending sources
/// and serialized callbacks. Parallel scans use caller-owned blocking workers.
/// Discovery ordering uses the direct serial path. Every accepted worker
/// finishes before return. Source failures emit issues and retain other
/// sources' useful results. Global max_matches counts provisional matches;
/// source errors mark incomplete. Callback views expire on return; callbacks
/// may run on different workers and must not reenter this operation. A slow
/// callback blocks further result delivery and bounds queued work naturally.
/// Each worker reuses read/record buffers until this operation drains. Record
/// length is limited by max_record_bytes; allocation capacity can be larger.
TreeResult SearchTree(TreeProvider& provider, const Query& query,
                      TreeVisitor visit = {}, const TreeOptions& options = {},
                      TreeFilter filter = {}, IssueVisitor issue = {});

/// Native regular files and directories. Symlinks and special files are
/// skipped. Root/ancestor path access follows OS policy; this factory grants no
/// sandbox. Native scans detect observed size/identity/timestamp changes before
/// EOF and report Aborted. Metadata checks remain advisory against concurrent
/// mutation.
absl::StatusOr<std::unique_ptr<TreeProvider>> NativeTree(std::string root);

struct FileSelection {
  bool hidden = false;
  bool gitignore = true;
  /// Slash-separated, root-relative byte globs. Exclusions win; include rules
  /// select files while retaining directory traversal needed to reach them.
  std::vector<std::string> include;
  std::vector<std::string> exclude;
};

/// Prepared native-filesystem policy for WalkTree, SearchTree and IndexTree.
/// Calls are serialized in depth-first order; the provider outlives the filter.
/// Reentering its root resets hierarchical state and reloads ignore files.
absl::StatusOr<TreeFilter> NativeFileFilter(TreeProvider& provider,
                                            FileSelection selection = {},
                                            io::Control control = {});

struct FilesystemOptions {
  TreeOptions execution;
  bool hidden = false;
  /// Reads .gitignore in each visited directory. Parent rules precede children;
  /// excluded directories are pruned, including their possible negations.
  bool gitignore = true;
  std::vector<std::string> include;
  std::vector<std::string> exclude;
};

/// Programmatic recursive content search. File type filters compose as globs.
/// Gitignore supports anchored/basename patterns, **, classes, negation and
/// directory rules; repository/global Git configuration is not consulted.
/// Unordered execution on a supplied pool can enumerate top-level subtrees
/// concurrently. Workers share immutable inherited rules and keep descendant
/// rule stacks private. Discovery ordering retains serialized enumeration.
TreeResult SearchFiles(std::string root, const Query& query,
                       TreeVisitor visit = {},
                       const FilesystemOptions& options = {},
                       IssueVisitor issue = {});

/// Construction-only mutation, followed by concurrent read-only use. Identities
/// can differ from names. Demonstrates object trees without native paths.
class MemoryTree final : public TreeProvider {
 public:
  explicit MemoryTree(std::string root_id = "root");
  ~MemoryTree() override;
  absl::Status AddDirectory(std::string_view parent, std::string id,
                            std::string name);
  /// Retains shared content without copying. Every alias preserves its bytes
  /// until all readers finish. A supplied revision asserts immutable content;
  /// empty revisions give observed coverage. Duplicate identities are rejected.
  absl::Status AddFile(std::string_view parent, std::string id,
                       std::string name,
                       std::shared_ptr<const std::string> bytes,
                       std::optional<DocumentId> index_id = {},
                       std::string revision = {});
  absl::StatusOr<TreeEntry> Root() override;
  absl::StatusOr<std::unique_ptr<TreeCursor>> Children(
      const TreeEntry& entry) override;
  absl::StatusOr<std::unique_ptr<io::Source>> OpenContent(
      const TreeEntry& entry) override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace a11::search
#endif  // A11_SEARCH_TREE_H_
