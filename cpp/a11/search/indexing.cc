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

#include "a11/search/indexing.h"

#include <algorithm>
#include <deque>

#include <absl/cleanup/cleanup.h>
#include <absl/container/flat_hash_set.h>
#include <absl/status/status_macros.h>
#include <absl/time/clock.h>

#include "a11/concurrency/notification.h"
#include "a11/concurrency/wait_group.h"
#include "a11/exception_guard.h"
#include "a11/io/internal/source_adapter.h"
#include "a11/search/internal/index_budget.h"

namespace a11::search {
namespace {
StopReason FailureReason(const absl::Status& status) {
  auto kind = IndexBudgetFailure(status);
  return kind ? (*kind == IndexBudgetKind::kWork ? StopReason::kWorkBudget
                                                 : StopReason::kMemoryBudget)
              : StopReason::kError;
}

struct DocumentTransaction {
  TrigramBuilder& builder;

  ~DocumentTransaction() { builder.Abort(); }
};

class Discard final : public io::Sink {
 public:
  absl::StatusOr<size_t> Write(io::Bytes bytes) override {
    return bytes.size();
  }
};
}  // namespace

IndexSourceResult IndexSource(io::Source& source, TrigramBuilder& builder,
                              const IndexDocument& document,
                              const IndexSourceOptions& options) {
  IndexSourceResult result;
  result.status = options.input.control.Check();
  if (!result.status.ok()) {
    result.stop = FailureReason(result.status);
    return result;
  }
  result.status =
      builder.Begin(document.id, document.revision, document.coverage);
  if (!result.status.ok()) {
    result.stop = FailureReason(result.status);
    return result;
  }
  DocumentTransaction transaction{builder};
  auto progress =
      exception_guard::WrapNoexcept(options.progress, "index source progress");
  absl::Time next = absl::InfinitePast();
  Discard discard;
  auto copied = io::Transfer(
      source, discard, options.input, [&](io::Bytes bytes) -> absl::Status {
        ABSL_RETURN_IF_ERROR(builder.Append(bytes, options.input.control));
        result.bytes_read += bytes.size();
        if (progress && absl::Now() >= next) {
          next = absl::Now() + options.progress_interval;
          return progress({1, 0, 0, result.bytes_read, 0});
        }
        return {};
      });
  result.bytes_read = copied.bytes_read;
  result.status = copied.status;
  if (!result.status.ok()) {
    result.stop = FailureReason(result.status);
  } else if (!copied.eof) {
    result.stop = StopReason::kByteBudget;
  } else {
    result.status = builder.Commit(options.input.control);
    result.indexed = result.status.ok();
    if (!result.status.ok()) {
      result.stop = FailureReason(result.status);
    }
  }
  if (progress) {
    auto status = progress({1, 1, result.indexed ? 1U : 0U, result.bytes_read,
                            result.status.ok() ? 0U : 1U});
    if (!status.ok() && result.status.ok()) {
      result.status = std::move(status);
      result.stop = FailureReason(result.status);
    }
  }
  return result;
}

IndexSourceResult IndexSource(io::Bytes bytes, TrigramBuilder& builder,
                              const IndexDocument& document,
                              const IndexSourceOptions& options) {
  IndexSourceResult result;
  if (bytes.size() > options.input.max_bytes) {
    result.stop = StopReason::kByteBudget;
    return result;
  }
  result.status = options.input.control.Check();
  if (result.status.ok()) {
    result.status =
        builder.Begin(document.id, document.revision, document.coverage);
  }
  if (!result.status.ok()) {
    result.stop = FailureReason(result.status);
    return result;
  }
  DocumentTransaction transaction{builder};
  result.status = builder.Append(bytes, options.input.control);
  result.bytes_read = bytes.size();
  if (result.status.ok()) {
    result.status = builder.Commit(options.input.control);
  }
  result.indexed = result.status.ok();
  if (!result.status.ok()) {
    result.stop = FailureReason(result.status);
  }
  if (options.progress) {
    auto progress = exception_guard::WrapNoexcept(options.progress,
                                                  "index buffer progress");
    auto status = progress({1, 1, result.indexed ? 1U : 0U, result.bytes_read,
                            result.status.ok() ? 0U : 1U});
    if (!status.ok() && result.status.ok()) {
      result.status = std::move(status);
      result.stop = FailureReason(result.status);
    }
  }
  return result;
}

struct StreamIndexer::Impl {
  Impl(io::Source& input, IndexDocument metadata, IndexSourceOptions settings,
       size_t maximum, io::Offset workspace)
      : source(input),
        document(std::move(metadata)),
        options(std::move(settings)),
        extractor(maximum, workspace),
        memory_limit(workspace),
        progress(exception_guard::WrapNoexcept(options.progress,
                                               "stream index progress")) {}

  io::Source& source;
  IndexDocument document;
  IndexSourceOptions options;
  TrigramExtractor extractor;
  io::Offset memory_limit;
  std::vector<char> buffer;
  size_t begin = 0;
  size_t end = 0;
  bool eof = false;
  bool terminal = false;
  std::optional<PreparedTrigrams> prepared;
  IndexSourceResult result;
  absl::AnyInvocable<absl::Status(const IndexProgress&) const noexcept>
      progress;
  absl::Time next_progress = absl::InfinitePast();
};

StreamIndexer::StreamIndexer(io::Source& source, IndexDocument document,
                             IndexSourceOptions options,
                             size_t max_unique_trigrams,
                             io::Offset max_workspace_bytes)
    : impl_(std::make_unique<Impl>(source, std::move(document),
                                   std::move(options), max_unique_trigrams,
                                   max_workspace_bytes)) {}

StreamIndexer::~StreamIndexer() = default;
StreamIndexer::StreamIndexer(StreamIndexer&&) noexcept = default;
StreamIndexer& StreamIndexer::operator=(StreamIndexer&&) noexcept = default;

io::Offset StreamIndexer::observed_bytes() const {
  return impl_->extractor.observed_bytes();
}

IndexSourceResult StreamIndexer::Step(TrigramBuilder& builder,
                                      IndexWorkBudget& work) {
  auto& state = *impl_;
  if (state.terminal) {
    return state.result;
  }
  auto finish = [&](absl::Status status,
                    StopReason reason = StopReason::kComplete) {
    state.result.status = std::move(status);
    state.result.stop =
        state.result.status.ok() ? reason : FailureReason(state.result.status);
    state.terminal = state.result.stop != StopReason::kWorkBudget;
    return state.result;
  };
  auto notify = [&](bool final) -> absl::Status {
    if (state.progress && (final || absl::Now() >= state.next_progress)) {
      state.next_progress = absl::Now() + state.options.progress_interval;
      return state.progress({1, final ? 1U : 0U, state.result.indexed ? 1U : 0U,
                             state.result.bytes_read, 0});
    }
    return {};
  };
  if (builder.transaction_active() ||
      (builder.work_budget() != nullptr && builder.work_budget() != &work)) {
    return finish(absl::InvalidArgumentError(
        "Stream index requires an idle builder and the same work budget"));
  }
  if (state.options.input.buffer_bytes == 0 ||
      state.options.input.buffer_bytes > 64 * 1024 * 1024) {
    return finish(absl::InvalidArgumentError("Invalid stream index buffer"));
  }
  if (internal::SaturatingAdd(
          internal::SaturatingAdd(state.options.input.buffer_bytes,
                                  state.document.revision.size()),
          state.extractor.workspace_bytes()) > state.memory_limit) {
    return finish(internal::BudgetExceeded(IndexBudgetKind::kMemory));
  }
  auto limited = state.extractor.SetWorkspaceLimit(
      state.memory_limit - state.options.input.buffer_bytes -
      state.document.revision.size());
  if (!limited.ok()) {
    return finish(limited);
  }
  if (state.buffer.empty()) {
    state.buffer.resize(state.options.input.buffer_bytes);
  }
  while (!state.eof) {
    auto status = state.options.input.control.Check();
    if (!status.ok()) {
      return finish(status);
    }
    const auto available = work.usage().remaining;
    if (available == 0) {
      return finish(internal::BudgetExceeded(IndexBudgetKind::kWork));
    }
    if (state.begin == state.end) {
      if (state.result.bytes_read == state.options.input.max_bytes) {
        return finish({}, StopReason::kByteBudget);
      }
      const auto size = static_cast<size_t>(std::min<io::Offset>(
          state.buffer.size(),
          state.options.input.max_bytes - state.result.bytes_read));
      auto read = state.source.Read(io::MutableBytes(state.buffer).first(size));
      if (!read.ok()) {
        return finish(read.status());
      }
      if (*read > size) {
        return finish(absl::DataLossError("Stream index source overread"));
      }
      if (*read == 0) {
        state.eof = true;
        break;
      }
      state.result.bytes_read += *read;
      state.begin = 0;
      state.end = *read;
    }
    const auto count = static_cast<size_t>(
        std::min<io::Offset>(state.end - state.begin, available));
    status = state.extractor.Append(
        io::Bytes(state.buffer.data() + state.begin, count),
        state.options.input.control, &work);
    if (!status.ok()) {
      return finish(status);
    }
    state.begin += count;
    if (internal::SaturatingAdd(
            internal::SaturatingAdd(state.buffer.size(),
                                    state.document.revision.size()),
            state.extractor.workspace_bytes()) > state.memory_limit) {
      return finish(internal::BudgetExceeded(IndexBudgetKind::kMemory));
    }
    status = notify(false);
    if (!status.ok()) {
      return finish(status);
    }
  }
  if (!state.prepared) {
    // Retain prepared keys if publication needs another work allowance.
    auto prepared =
        state.extractor.Snapshot(state.options.input.control, &work);
    if (!prepared.ok()) {
      return finish(prepared.status());
    }
    state.prepared.emplace(std::move(*prepared));
  }
  auto status = builder.AddPrepared(state.document.id, state.document.revision,
                                    *state.prepared, state.document.coverage,
                                    state.options.input.control, &work);
  if (!status.ok()) {
    return finish(status);
  }
  state.result.indexed = true;
  return finish(notify(true));
}

IndexSourceResult IndexFile(std::string path, DocumentId id,
                            TrigramBuilder& builder,
                            const IndexSourceOptions& options) {
  auto provider = NativeTree(std::move(path));
  if (!provider.ok()) {
    return {0, false, StopReason::kError, provider.status()};
  }
  auto root = (*provider)->Root();
  if (!root.ok()) {
    return {0, false, StopReason::kError, root.status()};
  }
  auto source = (*provider)->OpenContent(*root);
  if (!source.ok()) {
    return {0, false, StopReason::kError, source.status()};
  }
  if (!*source) {
    return {0, false, StopReason::kError,
            absl::DataLossError("Null index source")};
  }
  return IndexSource(**source, builder, {id, {}, IndexCoverage::kObserved},
                     options);
}

IndexTreeResult IndexTree(TreeProvider& provider, TrigramBuilder& builder,
                          const IndexTreeOptions& options, TreeFilter filter,
                          IssueVisitor issue) {
  struct Job {
    TreeEntry entry;
    std::string path;
    IndexDocument document;
    io::Offset metadata_charge = 0;
  };

  struct Shared {
    thread::Mutex mu;
    thread::CondVar cv;
    std::deque<Job> queue ABSL_GUARDED_BY(mu);
    bool done ABSL_GUARDED_BY(mu) = false;
    io::Offset reserved ABSL_GUARDED_BY(mu) = 0;
    io::Offset metadata ABSL_GUARDED_BY(mu) = 1024;
    IndexTreeResult result ABSL_GUARDED_BY(mu);
    absl::Time next_progress ABSL_GUARDED_BY(mu) = absl::InfinitePast();
    a11::WaitGroup workers_wg;
    a11::Notification stop;
    thread::PermanentEvent stop_event;

    void RequestStop() noexcept {
      if (stop.Notify()) {
        stop_event.Notify();
        cv.SignalAll();
      }
    }

    [[nodiscard]] bool Stopped() const noexcept {
      return stop.HasBeenNotified();
    }
  } shared;

  if (options.max_discovery_memory_bytes < 1024) {
    IndexTreeResult limited;
    limited.status = internal::BudgetExceeded(IndexBudgetKind::kMemory);
    limited.stop = StopReason::kMemoryBudget;
    limited.incomplete = true;
    return limited;
  }
  if (options.max_pending_sources == 0 || options.max_document_trigrams == 0) {
    IndexTreeResult invalid;
    invalid.status = absl::InvalidArgumentError("Invalid indexing bounds");
    invalid.stop = StopReason::kError;
    return invalid;
  }
  auto identities = exception_guard::WrapNoexcept(options.identify,
                                                  "index identity projection");
  auto completed =
      exception_guard::WrapNoexcept(options.completed, "indexed entry visitor");
  auto progress =
      exception_guard::WrapNoexcept(options.progress, "index tree progress");
  auto selected =
      exception_guard::WrapNoexcept(std::move(filter), "index tree filter");
  auto issues =
      exception_guard::WrapNoexcept(std::move(issue), "index issue visitor");
  auto publish = [&](bool final) ABSL_EXCLUSIVE_LOCKS_REQUIRED(shared.mu) {
    if (progress && (final || absl::Now() >= shared.next_progress)) {
      shared.next_progress = absl::Now() + options.progress_interval;
      auto status = progress(shared.result.progress);
      if (!status.ok()) {
        if (shared.result.status.ok()) {
          shared.result.status = std::move(status);
        }
        shared.result.stop = FailureReason(shared.result.status);
        shared.RequestStop();
      }
    }
  };
  auto fail_locked = [&](absl::Status status, StopReason reason)
                         ABSL_EXCLUSIVE_LOCKS_REQUIRED(shared.mu) {
                           if (shared.result.status.ok() &&
                               shared.result.stop == StopReason::kComplete) {
                             shared.result.status = std::move(status);
                             shared.result.stop = reason;
                           }
                           shared.result.incomplete = true;
                           shared.RequestStop();
                           shared.cv.SignalAll();
                         };
  auto fail = [&](absl::Status status, StopReason reason) {
    thread::MutexLock lock(&shared.mu);
    fail_locked(std::move(status), reason);
  };
  auto report = [&](const TreeEntry& entry, std::string_view path,
                    const absl::Status& status) {
    thread::MutexLock lock(&shared.mu);
    ++shared.result.progress.issues;
    shared.result.incomplete = true;
    if (issues) {
      auto reported = issues({entry.identity, path, status, false});
      if (!reported.ok()) {
        shared.result.status = std::move(reported);
        shared.result.stop = FailureReason(shared.result.status);
        shared.RequestStop();
      }
    }
    publish(false);
  };
  auto check = [&] {
    auto status = options.traversal.control.Check();
    if (status.ok()) {
      status = options.input.control.Check();
    }
    if (!status.ok()) {
      fail(status, FailureReason(status));
    }
    return !shared.Stopped();
  };
  const auto extraction_limit = std::min(
      builder.workspace_limit(),
      options.max_worker_memory_bytes > options.input.buffer_bytes
          ? options.max_worker_memory_bytes - options.input.buffer_bytes
          : 0);
  auto process = [&](const Job& job, TrigramExtractor& extractor) {
    absl::Cleanup finished = [&] {
      thread::MutexLock lock(&shared.mu);
      ++shared.result.progress.completed;
      shared.metadata -= job.metadata_charge;
      publish(false);
    };
    if (!check()) {
      return;
    }
    extractor.Reset();
    if (job.document.revision.size() > extraction_limit ||
        extraction_limit - job.document.revision.size() < 1024) {
      fail(internal::BudgetExceeded(IndexBudgetKind::kMemory),
           StopReason::kMemoryBudget);
      return;
    }
    const auto document_limit = extraction_limit - job.document.revision.size();
    if (extractor.workspace_bytes() > document_limit) {
      extractor.Reset(true);
    }
    auto limited = extractor.SetWorkspaceLimit(document_limit);
    if (!limited.ok()) {
      fail(limited, FailureReason(limited));
      return;
    }
    auto source = provider.OpenContent(job.entry);
    if (!source.ok() || !*source) {
      report(job.entry, job.path,
             source.ok() ? absl::DataLossError("Null index source")
                         : source.status());
      return;
    }
    io::internal::SourceAdapter budgeted(
        [&](io::MutableBytes bytes) -> absl::StatusOr<size_t> {
          if (!check()) {
            return absl::CancelledError("Tree indexing stopped");
          }
          size_t allowed = 0;
          {
            thread::MutexLock lock(&shared.mu);
            while (shared.result.progress.bytes_read + shared.reserved ==
                       options.max_total_bytes &&
                   shared.reserved != 0 && !shared.Stopped()) {
              const thread::WaitResult wait_result = shared.cv.WaitCancelable(
                  &shared.mu, absl::Now() + absl::Milliseconds(10));
              if (wait_result == thread::WaitResult::kCancelled) {
                fail_locked(absl::CancelledError("Tree indexing stopped"),
                            StopReason::kError);
                break;
              }
            }
            if (shared.Stopped()) {
              return absl::CancelledError("Tree indexing stopped");
            }
            allowed = static_cast<size_t>(std::min<io::Offset>(
                bytes.size(), options.max_total_bytes -
                                  shared.result.progress.bytes_read -
                                  shared.reserved));
            if (allowed == 0) {
              shared.result.stop = StopReason::kByteBudget;
              shared.result.incomplete = true;
              shared.RequestStop();
              shared.cv.SignalAll();
              return absl::ResourceExhaustedError(
                  "Tree indexing byte budget exhausted");
            }
            shared.reserved += allowed;
          }
          auto read = (*source)->Read(bytes.first(allowed));
          {
            thread::MutexLock lock(&shared.mu);
            shared.reserved -= allowed;
            if (read.ok() && *read <= allowed) {
              shared.result.progress.bytes_read += *read;
            }
            shared.cv.SignalAll();
            publish(false);
          }
          if (read.ok() && *read > allowed) {
            return absl::DataLossError("Index source overread");
          }
          return read;
        });
    extractor.Reset();
    io::TransferOptions input = options.input;
    input.control.cancel = &shared.stop_event;
    input.control.parent = &options.input.control;
    Discard discard;
    const auto copied = io::Transfer(
        budgeted, discard, input, [&](io::Bytes bytes) -> absl::Status {
          ABSL_RETURN_IF_ERROR(
              extractor.Append(bytes, input.control, builder.work_budget()));
          if (internal::SaturatingAdd(extractor.workspace_bytes(),
                                      job.document.revision.size()) >
              extraction_limit) {
            return internal::BudgetExceeded(IndexBudgetKind::kMemory);
          }
          return absl::OkStatus();
        });
    IndexSourceResult indexed{
        copied.bytes_read, copied.eof && copied.status.ok(),
        copied.status.ok()
            ? (copied.eof ? StopReason::kComplete : StopReason::kByteBudget)
            : StopReason::kError,
        copied.status};
    if (!indexed.complete()) {
      if (IndexBudgetFailure(indexed.status)) {
        fail(indexed.status, FailureReason(indexed.status));
        return;
      }
      if (!indexed.status.ok() && !shared.Stopped()) {
        report(job.entry, job.path, indexed.status);
      }
      if (indexed.stop == StopReason::kByteBudget) {
        report(job.entry, job.path,
               absl::ResourceExhaustedError(
                   "Document indexing byte budget exhausted"));
      } else {
        thread::MutexLock lock(&shared.mu);
        if (shared.result.progress.bytes_read == options.max_total_bytes &&
            shared.result.status.ok()) {
          shared.result.stop = StopReason::kByteBudget;
          shared.result.incomplete = true;
          shared.RequestStop();
        }
      }
    } else {
      auto snapshot = extractor.Snapshot(input.control, builder.work_budget());
      if (!snapshot.ok()) {
        if (IndexBudgetFailure(snapshot.status())) {
          fail(snapshot.status(), FailureReason(snapshot.status()));
        } else {
          report(job.entry, job.path, snapshot.status());
        }
        return;
      }
      absl::Status merged;
      bool callback_failed = false;
      {
        thread::MutexLock lock(&shared.mu);
        merged = builder.AddPrepared(job.document.id, job.document.revision,
                                     *snapshot, job.document.coverage,
                                     input.control);
        if (merged.ok()) {
          ++shared.result.progress.indexed;
          if (completed) {
            merged = completed(
                {job.entry, job.path, job.document, indexed.bytes_read});
            callback_failed = !merged.ok();
          }
        }
      }
      if (!merged.ok() && !shared.Stopped()) {
        if (callback_failed || absl::IsResourceExhausted(merged)) {
          fail(merged, FailureReason(merged));
        } else {
          report(job.entry, job.path, merged);
        }
      }
    }
  };
  auto worker = [&] {
    absl::Cleanup worker_done = [&] {
      shared.workers_wg.Done();
    };
    TrigramExtractor extractor(options.max_document_trigrams, extraction_limit);
    while (true) {
      std::optional<Job> job;
      {
        thread::MutexLock lock(&shared.mu);
        while (shared.queue.empty() && !shared.done) {
          shared.cv.Wait(&shared.mu);
        }
        if (shared.queue.empty()) {
          break;
        }
        job.emplace(std::move(shared.queue.front()));
        shared.queue.pop_front();
        shared.cv.SignalAll();
      }
      process(*job, extractor);
    }
  };
  bool has_workers = false;
  if (options.pool != nullptr && !options.pool->IsWorker()) {
    const size_t workers = std::min(
        options.pool->concurrency(),
        options.workers == 0 ? options.pool->concurrency() : options.workers);
    for (size_t i = 0; i < workers; ++i) {
      shared.workers_wg.Add(1);
      auto admitted = options.pool->TryPost(worker);
      if (!admitted.ok()) {
        shared.workers_wg.Done();
        break;
      }
      has_workers = true;
    }
  }
  absl::flat_hash_set<DocumentId> seen;
  DocumentId generated = options.first_generated_id;
  std::optional<TrigramExtractor> inline_extractor;
  const auto walked = WalkTree(
      provider,
      [&](const TreeEntry& entry,
          std::string_view path) -> absl::StatusOr<WalkDecision> {
        if (!check()) {
          return WalkDecision::kStop;
        }
        if (builder.work_budget() != nullptr) {
          auto allowed = builder.work_budget()->Consume(1);
          if (!allowed.ok()) {
            fail(allowed, FailureReason(allowed));
            return WalkDecision::kStop;
          }
        }
        {
          thread::MutexLock lock(&shared.mu);
          ++shared.result.progress.discovered;
        }
        if (selected) {
          auto allowed = selected(entry, path);
          if (!allowed.ok()) {
            report(entry, path, allowed.status());
            return WalkDecision::kPrune;
          }
          if (!*allowed) {
            return WalkDecision::kPrune;
          }
        }
        if (entry.kind != EntryKind::kFile) {
          return WalkDecision::kContinue;
        }
        DocumentId id = 0;
        if (identities) {
          auto projected = identities(entry, path);
          if (!projected.ok()) {
            report(entry, path, projected.status());
            return WalkDecision::kPrune;
          }
          id = *projected;
        } else if (entry.index_id) {
          id = *entry.index_id;
        } else {
          while (seen.find(generated) != seen.end()) {
            if (generated == std::numeric_limits<DocumentId>::max()) {
              return absl::OutOfRangeError("Generated document IDs exhausted");
            }
            ++generated;
          }
          id = generated;
        }
        if (seen.find(id) != seen.end()) {
          report(entry, path,
                 absl::AlreadyExistsError("Duplicate index document ID"));
          return WalkDecision::kPrune;
        }
        bool reused = false;
        absl::Status reuse_status;
        {
          thread::MutexLock lock(&shared.mu);
          reused = options.skip_unchanged &&
                   builder.MatchesRevision(id, entry.revision);
          if (reused) {
            if (shared.metadata > options.max_discovery_memory_bytes - 32) {
              reuse_status = internal::BudgetExceeded(IndexBudgetKind::kMemory);
            } else {
              shared.metadata += 32;
              ++shared.result.progress.completed;
              ++shared.result.progress.reused;
              if (completed) {
                const IndexDocument document{id, entry.revision,
                                             IndexCoverage::kImmutable};
                reuse_status = completed({entry, path, document, 0, true});
              }
              publish(false);
            }
          }
        }
        if (reused) {
          if (!reuse_status.ok()) {
            fail(reuse_status, FailureReason(reuse_status));
            return WalkDecision::kStop;
          }
          seen.insert(id);
          return WalkDecision::kContinue;
        }
        auto charge = internal::SaturatingAdd(512, entry.identity.size());
        charge = internal::SaturatingAdd(charge, entry.name.size());
        charge = internal::SaturatingAdd(charge, entry.revision.size());
        charge = internal::SaturatingAdd(charge, entry.revision.size());
        charge = internal::SaturatingAdd(charge, path.size());
        bool available = false;
        {
          thread::MutexLock lock(&shared.mu);
          const auto total = internal::SaturatingAdd(
              shared.metadata, internal::SaturatingAdd(32, charge));
          available = total <= options.max_discovery_memory_bytes;
          if (available) {
            shared.metadata = total;
          }
        }
        if (!available) {
          fail(internal::BudgetExceeded(IndexBudgetKind::kMemory),
               StopReason::kMemoryBudget);
          return WalkDecision::kStop;
        }
        seen.insert(id);
        Job job{entry,
                std::string(path),
                {id, entry.revision,
                 entry.revision.empty() ? IndexCoverage::kObserved
                                        : IndexCoverage::kImmutable},
                charge};
        if (has_workers) {
          thread::MutexLock lock(&shared.mu);
          while (shared.queue.size() >= options.max_pending_sources &&
                 !shared.Stopped()) {
            const thread::WaitResult wait_result = shared.cv.WaitCancelable(
                &shared.mu, absl::Now() + absl::Milliseconds(10));
            if (wait_result == thread::WaitResult::kCancelled) {
              fail_locked(absl::CancelledError("Operation cancelled"),
                          StopReason::kError);
              break;
            }
            auto control_status = options.traversal.control.Check();
            if (control_status.ok()) {
              control_status = options.input.control.Check();
            }
            if (!control_status.ok()) {
              fail_locked(control_status, FailureReason(control_status));
              break;
            }
          }
          if (shared.Stopped()) {
            return WalkDecision::kStop;
          }
          shared.queue.push_back(std::move(job));
          shared.cv.SignalAll();
          return WalkDecision::kContinue;
        }
        if (!inline_extractor) {
          inline_extractor.emplace(options.max_document_trigrams,
                                   extraction_limit);
        }
        process(job, *inline_extractor);
        return WalkDecision::kContinue;
      },
      options.traversal,
      [&](const Issue& problem) -> absl::Status {
        TreeEntry entry;
        entry.identity = problem.identity;
        report(entry, problem.relative_path, problem.status);
        return {};
      });
  if (!walked.status.ok()) {
    fail(walked.status, StopReason::kError);
  }
  {
    thread::MutexLock lock(&shared.mu);
    shared.done = true;
    if (shared.Stopped()) {
      shared.queue.clear();
    }
    shared.cv.SignalAll();
  }
  while (!shared.workers_wg.Wait(absl::Now() + absl::Milliseconds(10))) {
    const auto status = options.traversal.control.Check();
    if (!status.ok()) {
      thread::MutexLock lock(&shared.mu);
      fail_locked(status, FailureReason(status));
      shared.queue.clear();
      shared.cv.SignalAll();
    }
  }
  bool complete = false;
  {
    thread::MutexLock lock(&shared.mu);
    complete = shared.result.complete();
  }
  if (complete && !walked.stopped) {
    for (DocumentId id : options.previous_documents) {
      if (seen.find(id) == seen.end()) {
        auto status = builder.Remove(id);
        if (!status.ok()) {
          fail(status, FailureReason(status));
          break;
        }
      }
    }
  }
  {
    thread::MutexLock lock(&shared.mu);
    publish(true);
    return shared.result;
  }
}

IndexTreeResult IndexFiles(std::string root, TrigramBuilder& builder,
                           const IndexFilesOptions& options,
                           IssueVisitor issue) {
  auto provider = NativeTree(std::move(root));
  if (!provider.ok()) {
    IndexTreeResult result;
    result.status = provider.status();
    result.stop = FailureReason(result.status);
    return result;
  }
  auto filter = NativeFileFilter(**provider, options.selection,
                                 options.execution.traversal.control);
  if (!filter.ok()) {
    IndexTreeResult result;
    result.status = filter.status();
    result.stop = FailureReason(result.status);
    return result;
  }
  return IndexTree(**provider, builder, options.execution, std::move(*filter),
                   std::move(issue));
}
}  // namespace a11::search
