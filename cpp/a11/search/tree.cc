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

#include "a11/search/tree.h"

#include <algorithm>
#include <array>
#include <deque>
#include <filesystem>
#include <limits>
#include <utility>

#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/status/status_macros.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>

#include "a11/exception_guard.h"
#include "a11/io/file.h"
#include "a11/io/internal/source_adapter.h"
#include "a11/search/internal/scan.h"
#include "a11/search/internal/tree_search.h"
#include "thread/boost_primitives.h"

namespace a11::search {
namespace {

struct Job {
  TreeEntry entry;
  std::string path;
  TreeFilter directory_filter;
};

class SubtreeProvider final : public TreeProvider {
 public:
  SubtreeProvider(TreeProvider& provider, TreeEntry root)
      : provider_(provider), root_(std::move(root)) {}

  absl::StatusOr<TreeEntry> Root() override { return root_; }

  absl::StatusOr<std::unique_ptr<TreeCursor>> Children(
      const TreeEntry& entry) override {
    return provider_.Children(entry);
  }

  absl::StatusOr<std::unique_ptr<io::Source>> OpenContent(
      const TreeEntry& entry) override {
    return provider_.OpenContent(entry);
  }

 private:
  TreeProvider& provider_;
  TreeEntry root_;
};

struct Shared {
  thread::Mutex mu;
  thread::CondVar cv;
  std::deque<Job> jobs ABSL_GUARDED_BY(mu);
  size_t workers ABSL_GUARDED_BY(mu) = 0;
  bool done ABSL_GUARDED_BY(mu) = false;
  thread::Mutex output_mu;
  TreeResult result ABSL_GUARDED_BY(output_mu);
  io::Offset reserved_bytes ABSL_GUARDED_BY(output_mu) = 0;
  absl::Time next_progress ABSL_GUARDED_BY(output_mu) = absl::InfinitePast();
  thread::PermanentEvent stop;
};
}  // namespace

TreeResult SearchTree(TreeProvider& provider, const Query& query,
                      TreeVisitor visit, const TreeOptions& options,
                      TreeFilter filter, IssueVisitor issue) {
  return internal::SearchTreeWithFork(provider, query, std::move(visit),
                                      options, std::move(filter),
                                      std::move(issue), {});
}

namespace internal {
TreeResult SearchTreeWithFork(TreeProvider& provider, const Query& query,
                              TreeVisitor visit, const TreeOptions& options,
                              TreeFilter filter, IssueVisitor issue,
                              std::function<TreeFilter()> fork) {
  Shared shared;
  if (options.max_depth == 0 || options.max_depth > 256 ||
      options.max_pending_sources == 0) {
    TreeResult result;
    result.status = absl::InvalidArgumentError("Invalid traversal bounds");
    result.stop = StopReason::kError;
    return result;
  }
  const auto initial = options.scan.control.Check();
  if (!initial.ok() || options.scan.max_matches == 0) {
    TreeResult result;
    result.status = initial;
    result.stop = initial.ok() ? StopReason::kResultLimit : StopReason::kError;
    return result;
  }
  auto visitor =
      exception_guard::WrapNoexcept(std::move(visit), "tree visitor");
  auto selected =
      exception_guard::WrapNoexcept(std::move(filter), "tree filter");
  auto issues =
      exception_guard::WrapNoexcept(std::move(issue), "search issue visitor");
  auto progress = exception_guard::WrapNoexcept(options.progress,
                                                "search progress visitor");
  auto context = exception_guard::WrapNoexcept(options.scan.context.visit,
                                               "tree line context");
  auto publish =
      [&](bool final) ABSL_EXCLUSIVE_LOCKS_REQUIRED(shared.output_mu) {
        if (!progress || (!final && absl::Now() < shared.next_progress)) {
          return;
        }
        shared.next_progress = absl::Now() + options.progress_interval;
        const auto status =
            progress({shared.result.discovered, shared.result.files_scanned,
                      shared.result.bytes_read, shared.result.matches,
                      shared.result.issues});
        if (!status.ok()) {
          shared.result.status = status;
          shared.result.stop = StopReason::kError;
          if (!shared.stop.HasBeenNotified()) {
            shared.stop.Notify();
          }
        }
      };
  auto identify = exception_guard::WrapNoexcept(options.identify,
                                                "search document identity");
  std::optional<Candidates> candidates;
  {
    thread::MutexLock lock(&shared.output_mu);
    shared.result.strategy = query.strategy();
  }
  if (options.index != nullptr && options.index->immutable_documents() != 0 &&
      query.index_literal()) {
    auto index_candidates = options.index->Select(
        *query.index_literal(), options.index_options, options.scan.control);
    if (index_candidates.ok()) {
      candidates.emplace(std::move(*index_candidates));
      thread::MutexLock lock(&shared.output_mu);
      shared.result.strategy = Strategy::kIndexedCandidates;
    } else if (!IndexBudgetFailure(index_candidates.status())) {
      thread::MutexLock lock(&shared.output_mu);
      shared.result.status = index_candidates.status();
      shared.result.stop = StopReason::kError;
      return shared.result;
    }
  }
  auto fail = [&](absl::Status status, StopReason reason = StopReason::kError) {
    thread::MutexLock lock(&shared.output_mu);
    if (shared.result.status.ok() &&
        shared.result.stop == StopReason::kComplete) {
      shared.result.status = std::move(status);
      shared.result.stop = reason;
    }
    if (!shared.stop.HasBeenNotified()) {
      shared.stop.Notify();
    }
  };
  auto report = [&](const TreeEntry& entry, std::string_view path,
                    const absl::Status& status) {
    thread::MutexLock lock(&shared.output_mu);
    ++shared.result.issues;
    shared.result.incomplete = true;
    if (issues) {
      auto reported =
          issues({entry.identity, path, status, absl::IsAborted(status)});
      if (!reported.ok()) {
        shared.result.status = reported;
        shared.result.stop = StopReason::kError;
        if (!shared.stop.HasBeenNotified()) {
          shared.stop.Notify();
        }
      }
    }
  };
  auto scan = [&](const Job& job, internal::ScanScratch& scratch) {
    if (shared.stop.HasBeenNotified()) {
      return;
    }
    std::optional<DocumentId> document_id = job.entry.index_id;
    if (candidates && identify) {
      absl::StatusOr<DocumentId> projected = DocumentId{0};
      {
        thread::MutexLock lock(&shared.output_mu);
        projected = identify(job.entry, job.path);
      }
      if (!projected.ok()) {
        report(job.entry, job.path, projected.status());
        return;
      }
      document_id = *projected;
    }
    if (candidates && document_id &&
        !candidates->MayContain(*document_id, job.entry.revision)) {
      thread::MutexLock lock(&shared.output_mu);
      ++shared.result.files_pruned;
      return;
    }
    auto opened = provider.OpenContent(job.entry);
    if (!opened.ok()) {
      report(job.entry, job.path, opened.status());
      return;
    }
    if (*opened == nullptr) {
      report(job.entry, job.path,
             absl::DataLossError("Provider returned null content"));
      return;
    }
    ScanOptions scan_options = options.scan;
    scan_options.control.cancel = &shared.stop;
    scan_options.control.parent = &options.scan.control;
    if (context) {
      scan_options.context.visit =
          [&](const ContextLine& line) -> absl::StatusOr<bool> {
        thread::MutexLock lock(&shared.output_mu);
        if (shared.stop.HasBeenNotified()) {
          return false;
        }
        auto next = context(line);
        if (!next.ok() || !*next) {
          if (!next.ok()) {
            shared.result.status = next.status();
            shared.result.stop = StopReason::kError;
          } else {
            shared.result.stop = StopReason::kVisitor;
          }
          if (!shared.stop.HasBeenNotified()) {
            shared.stop.Notify();
          }
        }
        return next;
      };
    }
    {
      thread::MutexLock lock(&shared.output_mu);
      scan_options.max_matches =
          options.scan.max_matches - shared.result.matches;
    }
    // Aggregate match accounting takes place only at result boundaries.
    scan_options.mode = options.scan.mode == ResultMode::kExists
                            ? ResultMode::kMatches
                            : options.scan.mode;
    scan_options.context_bytes = options.scan.mode == ResultMode::kCount
                                     ? 0
                                     : options.scan.context_bytes;
    scan_options.captures =
        options.scan.mode == ResultMode::kMatches && options.scan.captures;
    const bool tracked =
        static_cast<bool>(progress) ||
        options.max_total_bytes != std::numeric_limits<io::Offset>::max();
    io::internal::SourceAdapter source(
        [&](io::MutableBytes bytes) -> absl::StatusOr<size_t> {
          const auto status = options.scan.control.Check();
          if (!status.ok()) {
            fail(status);
            return status;
          }
          size_t request = bytes.size();
          if (tracked) {
            thread::MutexLock lock(&shared.output_mu);
            const auto remaining =
                options.max_total_bytes - shared.reserved_bytes;
            if (remaining == 0) {
              shared.result.stop = StopReason::kByteBudget;
              shared.result.incomplete = true;
              if (!shared.stop.HasBeenNotified()) {
                shared.stop.Notify();
              }
              return absl::ResourceExhaustedError("Tree byte budget exhausted");
            }
            request =
                static_cast<size_t>(std::min<io::Offset>(request, remaining));
            shared.reserved_bytes += request;
          }
          auto read = (*opened)->Read(bytes.first(request));
          if (tracked) {
            thread::MutexLock lock(&shared.output_mu);
            const size_t n = read.ok() && *read <= request ? *read : 0;
            shared.reserved_bytes -= request - n;
            shared.result.bytes_read += n;
            publish(false);
          }
          return read;
        });
    auto result = internal::ScanWithScratch(
        source, query,
        [&](const Event& event) -> absl::StatusOr<bool> {
          thread::MutexLock lock(&shared.output_mu);
          if (shared.stop.HasBeenNotified()) {
            return false;
          }
          if (shared.result.matches >= options.scan.max_matches) {
            shared.result.stop = StopReason::kResultLimit;
            if (!shared.stop.HasBeenNotified()) {
              shared.stop.Notify();
            }
            return false;
          }
          ++shared.result.matches;
          if (visitor && options.scan.mode != ResultMode::kCount &&
              options.scan.mode != ResultMode::kExists) {
            auto next = visitor({job.entry, job.path, event});
            if (!next.ok()) {
              shared.result.status = next.status();
              shared.result.stop = StopReason::kError;
              if (!shared.stop.HasBeenNotified()) {
                shared.stop.Notify();
              }
              return false;
            }
            if (!*next) {
              shared.result.stop = StopReason::kVisitor;
              if (!shared.stop.HasBeenNotified()) {
                shared.stop.Notify();
              }
              return false;
            }
          }
          if (shared.result.matches == options.scan.max_matches ||
              options.scan.mode == ResultMode::kExists) {
            shared.result.stop = StopReason::kResultLimit;
            if (!shared.stop.HasBeenNotified()) {
              shared.stop.Notify();
            }
            return false;
          }
          return true;
        },
        scan_options, job.entry.identity, scratch);
    {
      thread::MutexLock lock(&shared.output_mu);
      ++shared.result.files_scanned;
      if (!tracked) {
        shared.result.bytes_read += result.bytes_read;
      }
      if (options.scan.mode == ResultMode::kCount) {
        const auto remaining = options.scan.max_matches - shared.result.matches;
        shared.result.matches += std::min(remaining, result.matches);
        if (shared.result.matches == options.scan.max_matches) {
          shared.result.stop = StopReason::kResultLimit;
          if (!shared.stop.HasBeenNotified()) {
            shared.stop.Notify();
          }
        }
      }
      if (result.stop == StopReason::kBinary ||
          result.stop == StopReason::kByteBudget) {
        shared.result.incomplete = true;
      }
    }
    if (!result.status.ok() && !shared.stop.HasBeenNotified()) {
      report(job.entry, job.path, result.status);
    }
  };
  auto check = [&] {
    const auto status = options.scan.control.Check();
    if (!status.ok()) {
      fail(status);
    }
    return !shared.stop.HasBeenNotified();
  };
  WalkOptions traversal{options.scan.control, options.max_sources,
                        options.max_depth};
  traversal.control.cancel = &shared.stop;
  traversal.control.parent = &options.scan.control;
  auto walk_issue = [&](const Issue& problem) -> absl::Status {
    TreeEntry entry;
    entry.identity = problem.identity;
    report(entry, problem.relative_path, problem.status);
    return {};
  };
  size_t accepted = 0;
  using Scratch = internal::ScanScratch;
  // Admission and subtree processing share one bounded queue. Worker loops
  // start after both callbacks are installed.
  std::function<void(Job, Scratch&)> enqueue;
  auto discover = [&](const TreeEntry& entry, std::string_view path,
                      const decltype(selected)& choose,
                      Scratch& scratch) -> absl::StatusOr<WalkDecision> {
    if (!check()) {
      return WalkDecision::kStop;
    }
    {
      thread::MutexLock lock(&shared.output_mu);
      if (shared.result.discovered == options.max_sources) {
        return absl::ResourceExhaustedError("Tree entry budget exhausted");
      }
      ++shared.result.discovered;
    }
    if (choose) {
      auto included = choose(entry, path);
      if (!included.ok()) {
        report(entry, path, included.status());
        return WalkDecision::kPrune;
      }
      if (!*included) {
        return WalkDecision::kPrune;
      }
    }
    if (entry.kind == EntryKind::kFile) {
      enqueue({entry, std::string(path), {}}, scratch);
    }
    return WalkDecision::kContinue;
  };
  auto process = [&](const Job& job, Scratch& scratch) {
    if (!job.directory_filter) {
      scan(job, scratch);
      return;
    }
    auto choose = exception_guard::WrapNoexcept(job.directory_filter,
                                                "subtree file filter");
    if (options.max_depth == 1) {
      const auto decision = discover(job.entry, job.path, choose, scratch);
      if (!decision.ok()) {
        fail(decision.status());
      } else if (*decision == WalkDecision::kContinue) {
        report(
            job.entry, job.path,
            absl::ResourceExhaustedError("Tree depth or cycle bound reached"));
      }
      return;
    }
    SubtreeProvider subtree(provider, job.entry);
    auto bounds = traversal;
    --bounds.max_depth;
    const auto walked = WalkTree(
        subtree,
        [&](const TreeEntry& entry, std::string_view path) {
          const std::string relative =
              path.empty() ? job.path : job.path + "/" + std::string(path);
          return discover(entry, relative, choose, scratch);
        },
        bounds,
        [&](const Issue& problem) {
          const auto relative =
              problem.relative_path.empty()
                  ? job.path
                  : job.path + "/" + std::string(problem.relative_path);
          return walk_issue({problem.identity, relative, problem.status,
                             problem.invalidates_matches});
        });
    if (!walked.status.ok() && !shared.stop.HasBeenNotified()) {
      fail(walked.status);
    }
  };
  enqueue = [&](Job job, Scratch& scratch) {
    if (accepted == 0) {
      process(job, scratch);
      return;
    }
    if (fork && options.pool->IsWorker()) {
      {
        thread::MutexLock lock(&shared.mu);
        if (shared.stop.HasBeenNotified()) {
          return;
        }
        if (shared.jobs.size() < options.max_pending_sources) {
          shared.jobs.push_back(std::move(job));
          shared.cv.SignalAll();
          return;
        }
      }
      // Directory workers make progress when their own output queue fills.
      process(job, scratch);
      return;
    }
    thread::MutexLock lock(&shared.mu);
    while (shared.jobs.size() >= options.max_pending_sources &&
           !shared.stop.HasBeenNotified()) {
      shared.cv.WaitWithTimeout(&shared.mu, absl::Milliseconds(10));
      const auto status = options.scan.control.Check();
      if (!status.ok()) {
        fail(status);
        break;
      }
    }
    if (!shared.stop.HasBeenNotified()) {
      shared.jobs.push_back(std::move(job));
      shared.cv.SignalAll();
    }
  };
  auto worker = [&] {
    Scratch scratch;
    while (true) {
      std::array<Job, 4> jobs{};
      size_t count = 0;
      {
        thread::MutexLock lock(&shared.mu);
        while (shared.jobs.empty() && !shared.done) {
          shared.cv.Wait(&shared.mu);
        }
        if (shared.jobs.empty()) {
          break;
        }
        // Small file batches amortize queue wakeups; subtrees keep one worker.
        const size_t limit = shared.jobs.front().directory_filter ? 1 : 4;
        while (count < limit && !shared.jobs.empty() &&
               (count == 0 || !shared.jobs.front().directory_filter)) {
          jobs[count++] = std::move(shared.jobs.front());
          shared.jobs.pop_front();
        }
        shared.cv.SignalAll();
      }
      for (size_t i = 0; i < count; ++i) {
        process(jobs[i], scratch);
      }
    }
    thread::MutexLock lock(&shared.mu);
    --shared.workers;
    shared.cv.SignalAll();
  };
  if (options.pool != nullptr && !options.pool->IsWorker() &&
      options.ordering == Ordering::kUnordered) {
    const size_t count = std::min(
        options.pool->concurrency(),
        options.workers == 0 ? options.pool->concurrency() : options.workers);
    for (size_t i = 0; i < count; ++i) {
      {
        thread::MutexLock lock(&shared.mu);
        ++shared.workers;
      }
      auto status = options.pool->TryPost(worker);
      if (!status.ok()) {
        thread::MutexLock lock(&shared.mu);
        --shared.workers;
        break;
      }
      ++accepted;
    }
  }
  Scratch inline_scratch;
  const auto walked = WalkTree(
      provider,
      [&](const TreeEntry& entry,
          std::string_view path) -> absl::StatusOr<WalkDecision> {
        if (accepted != 0 && fork && entry.kind == EntryKind::kDirectory &&
            !path.empty()) {
          enqueue({entry, std::string(path), fork()}, inline_scratch);
          return WalkDecision::kPrune;
        }
        return discover(entry, path, selected, inline_scratch);
      },
      traversal, walk_issue);
  if (!walked.status.ok() && !shared.stop.HasBeenNotified()) {
    fail(walked.status);
  }

  {
    thread::MutexLock lock(&shared.mu);
    shared.done = true;
    if (shared.stop.HasBeenNotified()) {
      shared.jobs.clear();
    }
    shared.cv.SignalAll();
    while (shared.workers != 0) {
      shared.cv.WaitWithTimeout(&shared.mu, absl::Milliseconds(10));
      const auto status = options.scan.control.Check();
      if (!status.ok()) {
        fail(status);
        shared.jobs.clear();
        shared.cv.SignalAll();
      }
    }
  }
  thread::MutexLock lock(&shared.output_mu);
  if (shared.result.status.ok() &&
      shared.result.stop == StopReason::kComplete) {
    const auto status = options.scan.control.Check();
    if (!status.ok()) {
      shared.result.status = status;
      shared.result.stop = StopReason::kError;
    }
  }
  publish(true);
  return shared.result;
}

}  // namespace internal

struct MemoryTree::Impl {
  struct Node {
    TreeEntry entry;
    std::vector<std::string> children;
    std::shared_ptr<const std::string> bytes;
  };

  std::string root;
  absl::flat_hash_map<std::string, Node> nodes;
};

namespace {
class MemoryCursor final : public TreeCursor {
 public:
  explicit MemoryCursor(
      std::function<absl::StatusOr<std::optional<TreeEntry>>()> next)
      : next_(std::move(next)) {}

  absl::StatusOr<std::optional<TreeEntry>> Next() override { return next_(); }

 private:
  std::function<absl::StatusOr<std::optional<TreeEntry>>()> next_;
};

class RetainedMemory final : public io::Source {
 public:
  explicit RetainedMemory(std::shared_ptr<const std::string> bytes)
      : bytes_(std::move(bytes)), source_(*bytes_) {}

  absl::StatusOr<size_t> Read(io::MutableBytes bytes) override {
    return source_.Read(bytes);
  }

 private:
  std::shared_ptr<const std::string> bytes_;
  io::MemorySource source_;
};
}  // namespace

MemoryTree::MemoryTree(std::string root_id) : impl_(std::make_unique<Impl>()) {
  impl_->root = root_id;
  impl_->nodes.emplace(
      root_id,
      Impl::Node{{root_id, "", EntryKind::kDirectory, {}, {}}, {}, {}});
}

MemoryTree::~MemoryTree() = default;

absl::Status MemoryTree::AddDirectory(std::string_view parent, std::string id,
                                      std::string name) {
  auto found = impl_->nodes.find(parent);
  if (found == impl_->nodes.end() ||
      found->second.entry.kind != EntryKind::kDirectory) {
    return absl::NotFoundError("Missing parent directory");
  }
  if (impl_->nodes.find(id) != impl_->nodes.end()) {
    return absl::AlreadyExistsError("Duplicate tree identity");
  }
  found->second.children.push_back(id);
  auto identity = id;
  impl_->nodes.emplace(
      std::move(id),
      Impl::Node{
          {std::move(identity), std::move(name), EntryKind::kDirectory, {}, {}},
          {},
          {}});
  return absl::OkStatus();
}

absl::Status MemoryTree::AddFile(std::string_view parent, std::string id,
                                 std::string name,
                                 std::shared_ptr<const std::string> bytes,
                                 std::optional<DocumentId> index_id,
                                 std::string revision) {
  if (!bytes) {
    return absl::InvalidArgumentError("Null memory content");
  }
  auto found = impl_->nodes.find(parent);
  if (found == impl_->nodes.end() ||
      found->second.entry.kind != EntryKind::kDirectory) {
    return absl::NotFoundError("Missing parent directory");
  }
  if (impl_->nodes.find(id) != impl_->nodes.end()) {
    return absl::AlreadyExistsError("Duplicate tree identity");
  }
  found->second.children.push_back(id);
  auto identity = id;
  impl_->nodes.emplace(
      std::move(id),
      Impl::Node{{std::move(identity), std::move(name), EntryKind::kFile,
                  index_id, std::move(revision)},
                 {},
                 std::move(bytes)});
  return absl::OkStatus();
}

absl::StatusOr<TreeEntry> MemoryTree::Root() {
  return impl_->nodes.at(impl_->root).entry;
}

absl::StatusOr<std::unique_ptr<TreeCursor>> MemoryTree::Children(
    const TreeEntry& entry) {
  auto node = impl_->nodes.find(entry.identity);
  if (node == impl_->nodes.end()) {
    return absl::NotFoundError("Missing tree node");
  }
  return std::make_unique<MemoryCursor>(
      [this, ids = &node->second.children,
       position =
           size_t{0}]() mutable -> absl::StatusOr<std::optional<TreeEntry>> {
        if (position == ids->size()) {
          return std::nullopt;
        }
        return impl_->nodes.at((*ids)[position++]).entry;
      });
}

absl::StatusOr<std::unique_ptr<io::Source>> MemoryTree::OpenContent(
    const TreeEntry& entry) {
  auto node = impl_->nodes.find(entry.identity);
  if (node == impl_->nodes.end() || !node->second.bytes) {
    return absl::NotFoundError("Missing tree content");
  }
  if (entry.revision != node->second.entry.revision) {
    return absl::AbortedError("Memory revision changed");
  }
  return std::make_unique<RetainedMemory>(node->second.bytes);
}
}  // namespace a11::search
