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
 * @brief Extract trigrams and publish immutable revision-aware content
 * indexes.
 *
 * The index owns identifiers, revision strings and keys, never source
 * contents. Builders are single-writer; snapshots and candidates support
 * concurrent reads. Trigrams identify candidates, so callers always verify
 * exact contents. Observed or stale coverage never excludes a current source.
 * Storage, workspace and work allowances are independently configurable and
 * account at coarse stages. Persistence publishes only fully validated
 * generations with explicit limits.
 */

#ifndef A11_SEARCH_INDEX_H_
#define A11_SEARCH_INDEX_H_

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <absl/status/status_macros.h>

#include "a11/search/index_budget.h"
#include "a11/search/query.h"

namespace a11::search {
/// Caller-assigned identity, stable across revisions of the same logical item.
/// Zero is valid. Reusing an ID for a different item requires replacing its
/// index entry and keeping the same identity mapping during exact verification.
using DocumentId = std::uint64_t;
/// Only immutable coverage can exclude a current document by revision.
/// Observed coverage remains useful for ranking and inspecting indexed bytes.
enum class IndexCoverage { kImmutable, kObserved };

namespace internal {
struct TrigramState;
}

/// Immutable candidates and coverage from one index generation. Uncovered and
/// stale revisions always return true. Revision strings identify authoritative
/// immutable contents; advisory timestamps must not be supplied as revisions.
class Candidates {
 public:
  /// False authorizes exclusion only for this generation's equal immutable
  /// revision. True still requires exact matching against the current source.
  bool MayContain(DocumentId id, std::string_view revision) const;

  bool filtered() const { return !unfiltered_; }

  /// Borrows sorted selected IDs. This list omits uncovered/stale sources;
  /// use MayContain when filtering a partially indexed collection. An empty
  /// list is not proof that the current collection has no matches.
  std::span<const DocumentId> indexed_candidates() const { return ids_; }

  /// Generation of the retained snapshot used for this selection.
  std::uint64_t generation() const;

 private:
  friend class TrigramSnapshot;
  std::shared_ptr<const internal::TrigramState> state_;
  std::vector<DocumentId> ids_;
  bool unfiltered_ = true;
};

struct IndexQueryOptions {
  io::Offset max_memory_bytes = std::numeric_limits<io::Offset>::max();
  IndexWorkBudget* absl_nullable work = nullptr;
};

struct IndexStorageLimits {
  size_t max_documents = 1000000;
  size_t max_document_trigrams = 1000000;
  size_t max_posting_entries = 64000000;
  size_t max_revision_bytes = 65536;
  /// Encoded-byte bound; EOF validation may probe one additional byte.
  io::Offset max_bytes = 1024ULL * 1024 * 1024;
  io::Offset max_workspace_bytes = std::numeric_limits<io::Offset>::max();
  io::Offset max_memory_bytes = std::numeric_limits<io::Offset>::max();
  IndexWorkBudget* absl_nullable work = nullptr;
};

/// Immutable thread-safe index snapshot. Content remains application-owned.
/// Keys are exact byte trigrams; postings contain sorted unique identifiers.
class TrigramSnapshot {
 public:
  TrigramSnapshot();
  /// Intersects postings for an exact byte literal. Fewer than three bytes
  /// admits every source. On selection failure this convenience overload
  /// conservatively returns unfiltered candidates; use the budgeted overload
  /// to observe cancellation, memory or computation failures.
  Candidates Select(io::Bytes literal) const;
  /// Budgeted candidate selection. Exhaustion returns ResourceExhausted;
  /// callers can fall back to scanning without excluding any source.
  absl::StatusOr<Candidates> Select(io::Bytes literal,
                                    const IndexQueryOptions& options,
                                    const io::Control& control = {}) const;
  /// Accounted storage, not process RSS: 512 bytes per generation, 256 per
  /// document, 128 per posting list, 32 per posting, plus revision bytes.
  io::Offset memory_bytes() const;
  /// Versioned delta-coded format with CRC32C. No content or object payloads.
  /// Emits version 2, including coverage. A sink failure can leave partial
  /// bytes; Checkpoint adds atomic file publication. CRC supplies corruption
  /// detection, without authentication or application revision validation.
  absl::Status Write(io::Sink& sink, const io::Control& control = {}) const;
  /// Accepts versions 1 and 2. Publishes only a complete validated generation;
  /// rejects truncation, invalid ordering/counts, checksum errors and trailing
  /// bytes. Parsing obeys the supplied encoded, storage and workspace bounds.
  static absl::StatusOr<TrigramSnapshot> Read(io::Source& source,
                                              IndexStorageLimits limits = {},
                                              const io::Control& control = {});
  /// Writes through an exclusive temporary, then replaces the destination.
  absl::Status Checkpoint(std::string path, const io::Control& control = {},
                          bool durable = true) const;
  /// Returns an owned list of covered IDs, sorted in increasing order.
  std::vector<DocumentId> document_ids() const;
  std::optional<IndexCoverage> coverage(DocumentId id) const;
  size_t documents() const;
  size_t immutable_documents() const;
  /// True only for an existing immutable document with this nonempty revision.
  /// Observed coverage never authorizes skipping a current source.
  bool MatchesRevision(DocumentId id, std::string_view revision) const;
  size_t posting_entries() const;
  /// Advances on Finish; identifies publication within an update lineage.
  /// It is not a globally unique identifier or a source revision.
  std::uint64_t generation() const;

 private:
  friend class TrigramBuilder;

  explicit TrigramSnapshot(std::shared_ptr<const internal::TrigramState> state)
      : state_(std::move(state)) {}

  std::shared_ptr<const internal::TrigramState> state_;
};

struct IndexLimits {
  size_t max_documents = 1000000;
  size_t max_document_trigrams = 1000000;
  size_t max_posting_entries = 64000000;
  /// Caps the resulting generation's accounted storage before mutation.
  /// Externally retained generations and allocator/RSS overhead are separate.
  io::Offset max_memory_bytes = std::numeric_limits<io::Offset>::max();
  /// Extraction charge is 1024 + 64 * retained unique-key highwater, plus the
  /// pending revision. Reset(true) on standalone extractors releases workspace.
  io::Offset max_workspace_bytes = std::numeric_limits<io::Offset>::max();
  /// Shared allowance for extraction, sorting, posting updates and finalizing.
  /// Keep this borrowed object live through builder operations.
  IndexWorkBudget* absl_nullable work = nullptr;
};

/// Immutable sorted unique trigrams, retaining no source bytes. Copies share
/// the compact prepared vector; applications can prepare documents in parallel.
class PreparedTrigrams {
 public:
  PreparedTrigrams(const PreparedTrigrams&) = default;
  PreparedTrigrams(PreparedTrigrams&&) noexcept = default;
  PreparedTrigrams& operator=(const PreparedTrigrams&) = default;
  PreparedTrigrams& operator=(PreparedTrigrams&&) noexcept = default;

  size_t size() const { return grams_ ? grams_->size() : 0; }

 private:
  friend class TrigramExtractor;
  friend class TrigramBuilder;

  explicit PreparedTrigrams(
      std::shared_ptr<const std::vector<std::uint32_t>> grams)
      : grams_(std::move(grams)) {}

  std::shared_ptr<const std::vector<std::uint32_t>> grams_;
};

/// Reusable single-writer extraction state for chunked and open-ended input.
/// Append retains only unique trigrams and the last two bytes. Snapshot sorts
/// the current exact observed prefix; it does not declare that a stream ended.
/// Failed appends require Reset. Reset retains allocation capacity by default.
class TrigramExtractor {
  friend class TrigramBuilder;

 public:
  explicit TrigramExtractor(
      size_t max_unique = 1000000,
      io::Offset max_memory_bytes = std::numeric_limits<io::Offset>::max());
  ~TrigramExtractor();
  TrigramExtractor(TrigramExtractor&&) noexcept;
  TrigramExtractor& operator=(TrigramExtractor&&) noexcept;
  absl::Status Append(io::Bytes bytes, const io::Control& control = {},
                      IndexWorkBudget* absl_nullable work = nullptr);
  absl::StatusOr<PreparedTrigrams> Snapshot(
      const io::Control& control = {},
      IndexWorkBudget* absl_nullable work = nullptr) const;
  io::Offset workspace_bytes() const;
  io::Offset observed_bytes() const;
  /// Changes the accounted workspace limit. Rejects a limit smaller than the
  /// retained charge; Reset(true) first releases retained allocation capacity.
  absl::Status SetWorkspaceLimit(io::Offset bytes);
  void Reset(bool release_storage = false);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// Single-writer builder. Snapshot construction shares unchanged posting lists.
/// A document transaction can receive arbitrary segments, including empty ones.
/// Failed/abandoned transactions leave the previous revision intact. Finish
/// publishes an immutable snapshot; applications synchronize snapshot handles.
class TrigramBuilder {
 public:
  explicit TrigramBuilder(IndexLimits limits = {});
  /// Checks storage and reserves directory-copy work before copying metadata.
  /// An insufficient allowance leaves a failed builder whose status-returning
  /// operations report the quota failure. Construct again after replenishment.
  explicit TrigramBuilder(const TrigramSnapshot& base, IndexLimits limits = {});
  ~TrigramBuilder();
  TrigramBuilder(TrigramBuilder&&) noexcept;
  TrigramBuilder& operator=(TrigramBuilder&&) noexcept;
  /// Starts replacement of one document. Immutable coverage requires a
  /// nonempty authoritative revision. Exactly one transaction may be active;
  /// its extracted bytes remain private until a successful Commit.
  absl::Status Begin(DocumentId id, std::string revision,
                     IndexCoverage coverage = IndexCoverage::kImmutable);
  /// Merges prepared documents without rereading bytes. Each document commits
  /// atomically; cancellation or a limit may leave an earlier prefix merged.
  absl::Status Merge(const TrigramSnapshot& prepared,
                     const io::Control& control = {});
  /// Inserts prepared keys without building temporary posting lists. The vector
  /// is shared with the resulting snapshots. No document transaction is active.
  absl::Status AddPrepared(DocumentId id, std::string revision,
                           const PreparedTrigrams& grams,
                           IndexCoverage coverage = IndexCoverage::kImmutable,
                           const io::Control& control = {},
                           IndexWorkBudget* absl_nullable work = nullptr);
  /// Extends the active transaction, preserving trigrams across chunk edges.
  /// A failed extraction requires Abort before beginning another document.
  absl::Status Append(io::Bytes bytes, const io::Control& control = {});
  /// Replaces the prior committed document atomically after checking quotas.
  /// Failure leaves the old revision intact and the transaction active; Abort
  /// discards its private state. Success ends the transaction.
  absl::Status Commit(const io::Control& control = {});
  /// Discards the active transaction, retaining reusable extraction capacity.
  /// Successful commits of other documents remain. Safe when none is active.
  void Abort();
  IndexWorkBudget* absl_nullable work_budget() const;
  io::Offset memory_bytes() const;
  io::Offset workspace_bytes() const;
  io::Offset workspace_limit() const;
  bool transaction_active() const;
  /// Inspects committed document state; pending extraction is excluded.
  bool MatchesRevision(DocumentId id, std::string_view revision) const;
  /// Removes a committed document; absent IDs succeed. No transaction may be
  /// active. Older snapshots and candidates retain their previous contents.
  absl::Status Remove(DocumentId id);
  /// Sorts staged postings and publishes a generation. Bulk insertion accepts
  /// arbitrary IDs without shifting whole posting lists on each insert.
  /// No transaction may be active. The builder remains usable after success;
  /// later mutations copy shared posting lists and preserve published readers.
  absl::StatusOr<TrigramSnapshot> Finish(const io::Control& control = {});

  /// Caller projections retain the object model and content ownership. Each
  /// call commits one projected object; a failed append leaves its old
  /// revision.
  template <class T, class Id, class Revision, class Content>
  absl::Status Add(const T& object, Id id, Revision revision, Content content,
                   const io::Control& control = {}) {
    ABSL_RETURN_IF_ERROR(Begin(id(object), revision(object)));
    auto status = Append(content(object), control);
    if (status.ok()) {
      status = Commit(control);
    }
    if (!status.ok()) {
      Abort();
    }
    return status;
  }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace a11::search
#endif  // A11_SEARCH_INDEX_H_
