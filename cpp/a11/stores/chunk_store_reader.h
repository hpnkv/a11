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
 * @brief
 *   A read cursor over a ChunkStore that pulls fragments out in order (or by
 *   arrival), buffering ahead per its options.
 */

#ifndef A11_STORES_CHUNK_STORE_READER_H_
#define A11_STORES_CHUNK_STORE_READER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/stores/chunk_store.h"

namespace a11::stores {
class ReferenceResolver;
class LogicalChunkStoreReader;

struct ResolvedReference {
  std::shared_ptr<ChunkStore> store;
  std::shared_ptr<ReferenceResolver> resolver;
};

/// Supplies a target store and the target's own resolution context.
class ReferenceResolver {
 public:
  virtual ~ReferenceResolver() = default;
  virtual absl::StatusOr<ResolvedReference> Resolve(
      const data::NodeRef& reference) = 0;
};

/**
 * @brief
 *   Tunables controlling how a ChunkStoreReader delivers and buffers
 *   fragments.
 *
 * Configures ordering, prefetch depth, the starting offset, whether fragments
 * are removed from the store as they are read, an optional cap on the total
 * number read, and whether ordered reads expand sticky mimetypes.
 */
struct ChunkStoreReaderOptions {
  /// Maximum number of fragments to prefetch into the buffer.
  std::uint64_t num_chunks_to_buffer = 32;
  /// Optional cap on the total number of fragments to read.
  std::optional<std::uint64_t> max_chunks_to_read = {};
  /// Sequence number at which reading begins.
  std::uint32_t offset = 0;
  /// Maximum active reference edges.
  std::uint32_t max_ref_depth = 8;
  /// Maximum sibling followers prefetched at one level.
  std::uint32_t max_ref_breadth = 2;
  /// Whether fragments are delivered strictly in sequence order.
  bool ordered = true;
  /// Whether fragments are removed from the store as they are read.
  bool pop_chunks = false;
  /// Exclusive sequential consumption releases metadata as well as payloads.
  /// Older reads then fail; requires pop_chunks, ordered, offset zero.
  bool preserve_popped_metadata = true;
  /// Whether ordered reads inherit the last explicitly set chunk mimetype.
  bool sticky_mimetype = false;
  /// Expand references in logical chunk and value reads.
  bool follow_node_refs = true;

  /** @brief
   *    Validate that the options are internally consistent.
   *
   *  @return
   *    OK if the options are valid, otherwise an error status.
   */
  absl::Status Validate() const;
};

/**
 * @brief
 *   An ordered, buffered read cursor over a ChunkStore.
 *
 * A reader pulls `data::NodeFragment` values out of a store, prefetching ahead
 * into a bounded buffer per its `ChunkStoreReaderOptions`. A background pump
 * fetches fragments; callers await Next() to consume them. Ordered,
 * non-popping readers starting at offset zero automatically notify
 * `ChunkStore::ConsumeThrough()` after delivering fragments when the store
 * uses `RetentionPolicy::kConsumeOnce`. It is a first-class object that can be
 * driven directly, though most code reaches one through a node. State is
 * reference-counted and held via shared_ptr.
 */
class ChunkStoreReader : public std::enable_shared_from_this<ChunkStoreReader> {
 public:
  /** @brief
   *    Create a reader over `store`.
   *
   *  @param store
   *    The store to read fragments from.
   *  @param options
   *    Tuning for ordering, buffering, offset, pop-on-read behavior, and
   *    sticky-mimetype expansion.
   *  @return
   *    A shared, ready-to-use reader, or an error status if the options are
   *    invalid.
   */
  static absl::StatusOr<std::shared_ptr<ChunkStoreReader>> Create(
      std::shared_ptr<ChunkStore> store, ChunkStoreReaderOptions options = {},
      std::shared_ptr<ReferenceResolver> resolver = nullptr);

  ~ChunkStoreReader();

  /** @brief
   *    Start the background read pump if it is not already running.
   *
   *  Reading normally starts the pump lazily; call this to begin buffering
   *  before the first Next().
   */
  void EnsureStarted();

  /** @brief
   *    Stop the background read pump.
   *
   *  Pending Next() awaitables are resolved and no further fragments are
   *  fetched.
   */
  void Cancel();

  /** @brief
   *    Get the reader's current status.
   *
   *  @return
   *    The status distinguishing a healthy stream from one that has failed or
   *    ended.
   */
  absl::Status GetStatus() const;

  /** @brief
   *    Await completion of the background read pump.
   *
   *  @return
   *    An awaitable that resolves once the reader has drained the store or
   *    been cancelled.
   */
  [[nodiscard]] a11::Task Done() const;

  /** @brief
   *    Get the next fragment from the store.
   *
   *  @param timeout
   *    The maximum duration to wait before giving up.
   *  @return
   *    An awaitable that resolves with the next fragment, or an empty optional
   *    at end of stream.
   */
  a11::Future<std::optional<data::NodeFragment>> Next(
      absl::Duration timeout = absl::InfiniteDuration());

  /** @brief
   *    Get up to `limit` fragments in one await.
   *
   *  Greedy but never patient: it returns everything already prefetched, up to
   *  `limit`, and only waits at all when nothing is buffered -- in which case
   *  it waits for exactly one fragment and returns that. So a caller draining
   *  a node that is already full pays one await per batch instead of one per
   *  fragment, and a caller reading a live stream still sees each value as
   *  soon as it arrives rather than waiting for a batch to fill.
   *
   *  This matters most above the binding: in Python every await costs an
   *  event-loop turn, so a per-fragment await caps a drain at a few thousand
   *  values a second no matter how fast the store is.
   *
   *  @param limit
   *    Maximum fragments to return. Must be positive.
   *  @param timeout
   *    The maximum duration to wait, and only ever waited when the buffer is
   *    empty.
   *  @return
   *    An awaitable resolving to between one and `limit` entries. A trailing
   *    empty optional marks end of stream, exactly as Next() does.
   */
  a11::Future<std::vector<std::optional<data::NodeFragment>>> NextMany(
      size_t limit, absl::Duration timeout = absl::InfiniteDuration());
  /// Read a leaf fragment after following references with this reader's policy.
  a11::Future<std::optional<data::NodeFragment>> NextLogical(
      absl::Duration timeout = absl::InfiniteDuration());
  /// Read available logical leaf fragments without waiting to fill the batch.
  a11::Future<std::vector<std::optional<data::NodeFragment>>> NextLogicalMany(
      size_t limit, absl::Duration timeout = absl::InfiniteDuration());
  /// Whether the logical source has supplied a final raw fragment.
  bool LogicalSawFinal() const;

  /// @return The store this reader draws fragments from.
  [[nodiscard]] std::shared_ptr<ChunkStore> store() const;
  /// @return The options this reader was created with.
  [[nodiscard]] ChunkStoreReaderOptions options() const;
  /// @return The number of prefetched fragments currently buffered.
  [[nodiscard]] size_t buffer_size() const;

 private:
  friend class LogicalChunkStoreReader;
  struct State;
  struct LogicalState;
  struct LogicalHolder;
  static absl::StatusOr<std::shared_ptr<ChunkStoreReader>> CreateInternal(
      std::shared_ptr<ChunkStore> store, ChunkStoreReaderOptions options,
      std::shared_ptr<ReferenceResolver> resolver, bool start_immediately);
  State* absl_nonnull state();
  const State* absl_nonnull state() const;
  absl::StatusOr<std::shared_ptr<LogicalChunkStoreReader>> GetLogical();
  LogicalHolder* absl_nonnull GetLogicalHolder();
  void CancelLogical();
  absl::Status GetLogicalStatus() const;
  std::optional<data::NodeFragment> TryTakeSimpleBuffered();
  std::optional<absl::StatusOr<std::optional<data::NodeFragment>>>
  TryNextSync();
  void NextDirect(absl::Duration timeout,
                  absl::AnyInvocable<void(
                      absl::StatusOr<std::optional<data::NodeFragment>>) &&>
                      on_done);

  explicit ChunkStoreReader(std::shared_ptr<ReferenceResolver> resolver)
      : resolver_(std::move(resolver)) {}

  std::shared_ptr<ReferenceResolver> resolver_;
  std::atomic<LogicalHolder*> logical_holder_ = nullptr;
};

/// State transferred when escalating an inline logical cursor to a full reader.
struct LogicalReaderResumeState {
  std::string mimetype;
  bool root_final = false;
};

/// Logical read cursor backed by one raw reader and a reference traversal.
class LogicalChunkStoreReader
    : public std::enable_shared_from_this<LogicalChunkStoreReader> {
 public:
  static absl::StatusOr<std::shared_ptr<LogicalChunkStoreReader>> Create(
      std::shared_ptr<ChunkStore> store, ChunkStoreReaderOptions options,
      std::shared_ptr<ReferenceResolver> resolver = nullptr);
  static absl::StatusOr<std::shared_ptr<LogicalChunkStoreReader>>
  CreateWithResumeState(std::shared_ptr<ChunkStore> store,
                        ChunkStoreReaderOptions options,
                        std::shared_ptr<ReferenceResolver> resolver,
                        LogicalReaderResumeState resume_state);

  ~LogicalChunkStoreReader() = default;

  void Cancel();
  absl::Status GetStatus() const;
  bool SawFinal() const;
  a11::Future<std::optional<data::NodeFragment>> Next(
      absl::Duration timeout = absl::InfiniteDuration());
  a11::Future<std::vector<std::optional<data::NodeFragment>>> NextMany(
      size_t limit, absl::Duration timeout = absl::InfiniteDuration());

 private:
  friend struct ChunkStoreReader::LogicalState;
  ChunkStoreReader::LogicalState* absl_nonnull state();
  const ChunkStoreReader::LogicalState* absl_nonnull state() const;

  LogicalChunkStoreReader() = default;
};

}  // namespace a11::stores

#endif  // A11_STORES_CHUNK_STORE_READER_H_
