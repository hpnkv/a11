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
 * @brief Index files, buffers, streams and trees without owning their
 * contents.
 *
 * IndexSource commits at EOF, preserving the previous document on input
 * failure. StreamIndexer preserves extraction and a bounded pending chunk
 * across work allowances. Tree workers reuse extraction storage and commit
 * documents under one writer lock. Successful documents survive unrelated
 * failures; missing IDs are removed only after a complete error-free
 * traversal. Native files produce observed coverage; only pinned immutable
 * providers authorize index pruning.
 */

#ifndef A11_SEARCH_INDEXING_H_
#define A11_SEARCH_INDEXING_H_
#include "a11/search/tree.h"

namespace a11::search {
/// Identity and coverage assigned by the host. Immutable means the same
/// nonempty revision always identifies exactly the same bytes; stat metadata
/// alone supports only observed coverage.
struct IndexDocument {
  DocumentId id = 0;
  std::string revision;
  IndexCoverage coverage = IndexCoverage::kObserved;
};

struct IndexProgress {
  io::Offset discovered = 0;
  io::Offset completed = 0;
  io::Offset indexed = 0;
  io::Offset bytes_read = 0;
  io::Offset issues = 0;
  io::Offset reused = 0;
};

using IndexProgressVisitor = std::function<absl::Status(const IndexProgress&)>;

struct IndexSourceOptions {
  io::TransferOptions input = {};
  IndexProgressVisitor progress = {};
  absl::Duration progress_interval = absl::Milliseconds(100);
};

struct IndexSourceResult {
  io::Offset bytes_read = 0;
  /// Commit occurred, even if a later final progress callback failed.
  bool indexed = false;
  StopReason stop = StopReason::kComplete;
  absl::Status status = {};

  bool complete() const {
    return indexed && status.ok() && stop == StopReason::kComplete;
  }
};

/// Transactional content-index prefab. Input can have unknown length and short
/// reads. Commits only at EOF; failure, cancellation and byte-budget exhaustion
/// preserve the previous document. A failing final progress callback can follow
/// a successful commit; indexed reports that state. The builder is exclusively
/// borrowed through return. An incremental producer can append chunks to
/// TrigramBuilder and commit at declared EOF, retaining its revision lease.
IndexSourceResult IndexSource(io::Source& source, TrigramBuilder& builder,
                              const IndexDocument& document,
                              const IndexSourceOptions& options = {});
/// Direct memory overload, without a read buffer or scheduler. Known input
/// length permits exact completion when it equals the byte bound.
IndexSourceResult IndexSource(io::Bytes bytes, TrigramBuilder& builder,
                              const IndexDocument& document,
                              const IndexSourceOptions& options = {});

/// Resumable indexing of one sequential source. Step consumes a supplied work
/// allowance and returns kWorkBudget with state intact when it runs out. Grant
/// more units and call Step again. No builder transaction stays open between
/// calls, so other documents can commit meanwhile. Commits only at EOF.
///
/// The source and input.control ancestors outlive this object. Calls serialize;
/// Step borrows the builder only until return. The read buffer is bounded by
/// input.buffer_bytes. max_workspace_bytes covers this buffer, the retained
/// revision and accounted extraction workspace. No worker or scheduler is
/// created. Dropping the object discards uncommitted work.
class StreamIndexer {
 public:
  StreamIndexer(
      io::Source& source, IndexDocument document,
      IndexSourceOptions options = {}, size_t max_unique_trigrams = 1000000,
      io::Offset max_workspace_bytes = std::numeric_limits<io::Offset>::max());
  ~StreamIndexer();
  StreamIndexer(StreamIndexer&&) noexcept;
  StreamIndexer& operator=(StreamIndexer&&) noexcept;
  /// If the builder has a work budget, it must be the same object as work.
  /// Other errors end this operation; a successful commit is never repeated.
  /// Results contain cumulative bytes, rather than bytes consumed by this call.
  /// The source is not rewound on work exhaustion. Retrying a failed final
  /// notification does not repeat a document commit.
  IndexSourceResult Step(TrigramBuilder& builder, IndexWorkBudget& work);
  /// Exact bytes already incorporated, excluding the retained unread chunk.
  io::Offset observed_bytes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// Native buffered-file indexing, including advisory pre/EOF mutation checks.
/// Coverage is observed; only a caller-pinned immutable source can grant
/// immutable coverage through IndexSource or a custom TreeProvider.
IndexSourceResult IndexFile(std::string path, DocumentId id,
                            TrigramBuilder& builder,
                            const IndexSourceOptions& options = {});

using IndexIdentity = DocumentIdentity;

/// Borrowed completion metadata, valid only within IndexEntryVisitor. bytes is
/// zero for reused revisions; reused still counts as a completed source.
struct IndexedEntry {
  const TreeEntry& entry;
  std::string_view relative_path;
  const IndexDocument& document;
  io::Offset bytes = 0;
  bool reused = false;
};

using IndexEntryVisitor = std::function<absl::Status(const IndexedEntry&)>;

struct IndexTreeOptions {
  WalkOptions traversal = {};
  io::TransferOptions input = {};
  io::Offset max_total_bytes = std::numeric_limits<io::Offset>::max();
  size_t max_document_trigrams = 1000000;
  /// Bounds each worker's read buffer, revision and extraction workspace.
  /// The builder's workspace limit additionally bounds extraction. Multiply
  /// by active workers for the aggregate; retained index storage is separate.
  io::Offset max_worker_memory_bytes = std::numeric_limits<io::Offset>::max();
  /// Borrowed shared resources. Null executes directly; no background work
  /// survives return. The provider permits concurrent OpenContent calls.
  BlockingPool* absl_nullable pool = nullptr;
  size_t workers = 0;  ///< Zero uses the supplied pool's concurrency.
  size_t max_pending_sources = 32;
  /// Accounted ID-registry and queued/active job metadata. Charges a fixed
  /// 1024 bytes, 32 per discovered ID, and 512 plus retained string bytes per
  /// job. Provider-owned enumeration state and traversal stacks are separate.
  io::Offset max_discovery_memory_bytes = 64 * 1024 * 1024;
  /// Uses provider IDs when absent. Otherwise allocates discovery-order IDs
  /// starting here. Retain completed mappings and supply identify for updates.
  DocumentId first_generated_id = 0;
  /// Stable caller projection, reused by TreeOptions::identify. Overrides
  /// provider IDs; generated discovery IDs require retaining the mapping.
  IndexIdentity identify = {};
  IndexEntryVisitor completed = {};
  IndexProgressVisitor progress = {};
  absl::Duration progress_interval = absl::Milliseconds(100);
  /// Removes unvisited IDs only after a complete error-free traversal. The
  /// caller supplies the previous collection, so unrelated documents survive.
  std::span<const DocumentId> previous_documents = {};
  /// Reuses equal immutable revisions without opening contents. Completed
  /// callbacks still run with reused=true and bytes=0; observed sources read.
  bool skip_unchanged = true;
};

struct IndexTreeResult {
  IndexProgress progress = {};
  StopReason stop = StopReason::kComplete;
  absl::Status status = {};
  bool incomplete = false;

  bool complete() const {
    return !incomplete && status.ok() && stop == StopReason::kComplete;
  }
};

/// Bounded lazy discovery plus parallel per-document preparation. Workers share
/// immutable prepared trigrams into the single-writer builder, without copying
/// source contents. Queued entries are unopened. All accepted work finishes
/// before return; callbacks serialize and provide backpressure. Successful
/// documents survive unrelated errors. Provider revisions grant immutable
/// coverage; empty revisions produce observed coverage that never prunes a
/// current source. Duplicate IDs report issues without replacing the first.
/// The provider, builder, pool, previous-ID span and Control ancestors remain
/// live through draining. The caller exclusively borrows the builder for the
/// operation. Failed traversal keeps old unseen IDs; successful per-document
/// commits are incremental and are not rolled back by a later source error.
IndexTreeResult IndexTree(TreeProvider& provider, TrigramBuilder& builder,
                          const IndexTreeOptions& options = {},
                          TreeFilter filter = {}, IssueVisitor issue = {});

struct IndexFilesOptions {
  FileSelection selection = {};
  IndexTreeOptions execution = {};
};

/// Filesystem index prefab with the same hidden/glob/hierarchical-ignore policy
/// as SearchFiles. Native observations remain explicitly non-authoritative.
IndexTreeResult IndexFiles(std::string root, TrigramBuilder& builder,
                           const IndexFilesOptions& options = {},
                           IssueVisitor issue = {});
}  // namespace a11::search
#endif  // A11_SEARCH_INDEXING_H_
