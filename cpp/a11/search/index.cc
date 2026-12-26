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

#include "a11/search/index.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <utility>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/status/status_macros.h>

#include "a11/search/internal/index_budget.h"
#include "a11/search/internal/index_state.h"

namespace a11::search {

namespace {
std::uint32_t Gram(unsigned char a, unsigned char b, unsigned char c) {
  return (static_cast<std::uint32_t>(a) << 16U) |
         (static_cast<std::uint32_t>(b) << 8U) | c;
}
}  // namespace

TrigramSnapshot::TrigramSnapshot()
    : state_(std::make_shared<internal::TrigramState>()) {}

std::vector<DocumentId> TrigramSnapshot::document_ids() const {
  std::vector<DocumentId> ids;
  ids.reserve(state_->documents.size());
  for (const auto& [id, document] : state_->documents) {
    ids.push_back(id);
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

std::optional<IndexCoverage> TrigramSnapshot::coverage(DocumentId id) const {
  const auto found = state_->documents.find(id);
  return found == state_->documents.end()
             ? std::nullopt
             : std::optional<IndexCoverage>(found->second.coverage);
}

size_t TrigramSnapshot::documents() const {
  return state_->documents.size();
}

size_t TrigramSnapshot::immutable_documents() const {
  return state_->immutable_documents;
}

bool TrigramSnapshot::MatchesRevision(DocumentId id,
                                      std::string_view revision) const {
  const auto found = state_->documents.find(id);
  return !revision.empty() && found != state_->documents.end() &&
         found->second.coverage == IndexCoverage::kImmutable &&
         found->second.revision == revision;
}

size_t TrigramSnapshot::posting_entries() const {
  return state_->posting_entries;
}

std::uint64_t TrigramSnapshot::generation() const {
  return state_->generation;
}

std::uint64_t Candidates::generation() const {
  return state_ ? state_->generation : 0;
}

bool Candidates::MayContain(DocumentId id, std::string_view revision) const {
  if (unfiltered_ || !state_) {
    return true;
  }
  const auto doc = state_->documents.find(id);
  // Exclusion requires coverage of these exact immutable bytes, not just an ID.
  if (doc == state_->documents.end() ||
      doc->second.coverage == IndexCoverage::kObserved || revision.empty() ||
      doc->second.revision != revision) {
    return true;
  }
  return std::binary_search(ids_.begin(), ids_.end(), id);
}

Candidates TrigramSnapshot::Select(io::Bytes literal) const {
  auto checked = Select(literal, IndexQueryOptions{});
  if (checked.ok()) {
    return std::move(*checked);
  }
  Candidates unfiltered;
  unfiltered.state_ = state_;
  return unfiltered;
}

absl::StatusOr<Candidates> TrigramSnapshot::Select(
    io::Bytes literal, const IndexQueryOptions& options,
    const io::Control& control) const {
  ABSL_RETURN_IF_ERROR(control.Check());
  Candidates selected;
  selected.state_ = state_;
  if (literal.size() < 3) {
    return selected;
  }
  const auto base_memory = internal::SaturatingAdd(
      1024, internal::SaturatingMultiply(literal.size(), 32));
  if (base_memory > options.max_memory_bytes) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  if (options.work != nullptr) {
    ABSL_RETURN_IF_ERROR(options.work->Consume(literal.size()));
  }
  selected.unfiltered_ = false;
  std::vector<const std::vector<DocumentId>*> lists;
  absl::flat_hash_set<std::uint32_t> seen;
  for (size_t i = 2; i < literal.size(); ++i) {
    const auto gram = Gram(static_cast<unsigned char>(literal[i - 2]),
                           static_cast<unsigned char>(literal[i - 1]),
                           static_cast<unsigned char>(literal[i]));
    if (!seen.insert(gram).second) {
      continue;
    }
    auto posting = state_->postings.find(gram);
    if (posting == state_->postings.end()) {
      return selected;
    }
    lists.push_back(posting->second.get());
  }
  if (options.work != nullptr) {
    ABSL_RETURN_IF_ERROR(
        options.work->Consume(internal::SortWork(lists.size())));
  }
  ABSL_RETURN_IF_ERROR(control.Check());
  std::sort(lists.begin(), lists.end(),
            [](auto* a, auto* b) { return a->size() < b->size(); });
  if (internal::SaturatingAdd(
          base_memory, internal::SaturatingMultiply(lists.front()->size(),
                                                    2 * sizeof(DocumentId))) >
      options.max_memory_bytes) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  if (options.work != nullptr) {
    ABSL_RETURN_IF_ERROR(options.work->Consume(lists.front()->size()));
  }
  // The smallest posting bounds both candidate storage and later intersections.
  selected.ids_ = *lists.front();
  std::vector<DocumentId> intersection;
  for (size_t i = 1; i < lists.size() && !selected.ids_.empty(); ++i) {
    ABSL_RETURN_IF_ERROR(control.Check());
    if (options.work != nullptr) {
      ABSL_RETURN_IF_ERROR(options.work->Consume(
          internal::SaturatingAdd(selected.ids_.size(), lists[i]->size())));
    }
    intersection.clear();
    std::set_intersection(selected.ids_.begin(), selected.ids_.end(),
                          lists[i]->begin(), lists[i]->end(),
                          std::back_inserter(intersection));
    selected.ids_.swap(intersection);
  }
  return selected;
}

struct TrigramExtractor::Impl {
  explicit Impl(size_t maximum, io::Offset memory)
      : limit(maximum), memory_limit(memory) {}

  size_t limit;
  size_t highwater = 0;
  io::Offset memory_limit;
  absl::flat_hash_set<std::uint32_t> grams;
  std::uint32_t tail = 0;
  unsigned tail_bytes = 0;
  io::Offset observed = 0;
  bool failed = false;
};

TrigramExtractor::TrigramExtractor(size_t maximum, io::Offset memory)
    : impl_(std::make_unique<Impl>(maximum, memory)) {}

TrigramExtractor::~TrigramExtractor() = default;
TrigramExtractor::TrigramExtractor(TrigramExtractor&&) noexcept = default;
TrigramExtractor& TrigramExtractor::operator=(TrigramExtractor&&) noexcept =
    default;

void TrigramExtractor::Reset(bool release) {
  if (release) {
    impl_->grams.clear();
    impl_->grams.rehash(0);
    impl_->highwater = 0;
  } else if (!impl_->grams.empty()) {
    impl_->grams.erase(impl_->grams.begin(), impl_->grams.end());
  }
  impl_->tail = 0;
  impl_->tail_bytes = 0;
  impl_->observed = 0;
  impl_->failed = false;
}

io::Offset TrigramExtractor::observed_bytes() const {
  return impl_->observed;
}

io::Offset TrigramExtractor::workspace_bytes() const {
  return internal::SaturatingAdd(
      1024, internal::SaturatingMultiply(64, impl_->highwater));
}

absl::Status TrigramExtractor::SetWorkspaceLimit(io::Offset bytes) {
  if (workspace_bytes() > bytes) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  impl_->memory_limit = bytes;
  return {};
}

absl::Status TrigramExtractor::Append(io::Bytes bytes,
                                      const io::Control& control,
                                      IndexWorkBudget* work) {
  if (impl_->failed) {
    return absl::FailedPreconditionError(
        "Reset failed trigram extraction before appending");
  }
  if (bytes.size() > std::numeric_limits<io::Offset>::max() - impl_->observed) {
    return absl::OutOfRangeError("Indexed input offset overflow");
  }
  if (workspace_bytes() > impl_->memory_limit) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  if (work != nullptr) {
    ABSL_RETURN_IF_ERROR(work->Consume(bytes.size()));
  }
  size_t consumed = 0;
  for (char byte : bytes) {
    if ((consumed & 0xffffU) == 0) {
      auto status = control.Check();
      if (!status.ok()) {
        impl_->failed = true;
        impl_->observed += consumed;
        return status;
      }
    }
    ++consumed;
    // The rolling 24-bit value carries trigrams across arbitrary chunk edges.
    impl_->tail =
        ((impl_->tail << 8U) | static_cast<unsigned char>(byte)) & 0xffffffU;
    if (impl_->tail_bytes < 2) {
      ++impl_->tail_bytes;
      continue;
    }
    if (impl_->grams.size() == impl_->limit &&
        impl_->grams.find(impl_->tail) == impl_->grams.end()) {
      impl_->failed = true;
      impl_->observed += consumed;
      return absl::ResourceExhaustedError("Document trigram budget exhausted");
    }
    if (impl_->grams.find(impl_->tail) == impl_->grams.end()) {
      const size_t projected =
          std::max(impl_->highwater, impl_->grams.size() + 1);
      if (internal::SaturatingAdd(1024,
                                  internal::SaturatingMultiply(64, projected)) >
          impl_->memory_limit) {
        impl_->failed = true;
        impl_->observed += consumed;
        return internal::BudgetExceeded(IndexBudgetKind::kMemory);
      }
      impl_->highwater = projected;
      impl_->grams.insert(impl_->tail);
    }
  }
  impl_->observed += bytes.size();
  return {};
}

absl::StatusOr<PreparedTrigrams> TrigramExtractor::Snapshot(
    const io::Control& control, IndexWorkBudget* work) const {
  ABSL_RETURN_IF_ERROR(control.Check());
  if (workspace_bytes() > impl_->memory_limit) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  if (work != nullptr) {
    ABSL_RETURN_IF_ERROR(
        work->Consume(internal::SortWork(impl_->grams.size())));
  }
  if (impl_->failed) {
    return absl::FailedPreconditionError("Incomplete trigram extraction");
  }
  auto grams = std::make_shared<std::vector<std::uint32_t>>(
      impl_->grams.begin(), impl_->grams.end());
  std::sort(grams->begin(), grams->end());
  ABSL_RETURN_IF_ERROR(control.Check());
  return PreparedTrigrams(std::move(grams));
}

struct TrigramBuilder::Impl {
  explicit Impl(IndexLimits bounds)
      : limits(bounds),
        extractor(bounds.max_document_trigrams, bounds.max_workspace_bytes) {}

  IndexLimits limits;
  std::shared_ptr<const internal::TrigramState> pending_base;
  IndexCoverage coverage = IndexCoverage::kImmutable;
  std::shared_ptr<internal::TrigramState> state =
      std::make_shared<internal::TrigramState>();
  std::optional<DocumentId> id;
  std::string revision;
  TrigramExtractor extractor;
  absl::flat_hash_set<std::uint32_t> dirty_postings;

  absl::Status CommitPrepared(DocumentId key,
                              internal::IndexedDocument document,
                              IndexWorkBudget* work = nullptr) {
    auto old = state->documents.find(key);
    const size_t old_entries =
        old == state->documents.end() ? 0 : old->second.grams->size();
    if (old == state->documents.end() &&
        state->documents.size() >= limits.max_documents) {
      return absl::ResourceExhaustedError("Index document budget exhausted");
    }
    const size_t retained = state->posting_entries - old_entries;
    if (document.grams->size() > limits.max_document_trigrams ||
        retained > limits.max_posting_entries ||
        document.grams->size() > limits.max_posting_entries - retained) {
      return absl::ResourceExhaustedError("Index posting budget exhausted");
    }
    const std::vector<std::uint32_t> empty;
    const auto& previous =
        old == state->documents.end() ? empty : *old->second.grams;
    const auto& next = *document.grams;
    if (work != nullptr && limits.work != nullptr && work != limits.work) {
      return absl::InvalidArgumentError("Use the builder's shared work budget");
    }
    auto* budget = limits.work != nullptr ? limits.work : work;
    if (budget != nullptr) {
      ABSL_RETURN_IF_ERROR(budget->Consume(internal::SaturatingMultiply(
          2, internal::SaturatingAdd(previous.size(), next.size()))));
    }
    size_t lists = state->postings.size();
    size_t left = 0, right = 0;
    while (left < previous.size() || right < next.size()) {
      if (right == next.size() ||
          (left < previous.size() && previous[left] < next[right])) {
        const auto posting = state->postings.find(previous[left++]);
        if (posting->second->size() == 1) {
          --lists;
        }
      } else if (left == previous.size() || next[right] < previous[left]) {
        if (state->postings.find(next[right++]) == state->postings.end()) {
          ++lists;
        }
      } else {
        ++left;
        ++right;
      }
    }
    const auto old_revision =
        old == state->documents.end() ? 0 : old->second.revision.size();
    const auto revisions = internal::SaturatingAdd(
        state->revision_bytes - old_revision, document.revision.size());
    const auto documents =
        state->documents.size() + (old == state->documents.end() ? 1 : 0);
    if (internal::IndexMemoryCharge(documents, lists, retained + next.size(),
                                    revisions) > limits.max_memory_bytes) {
      return internal::BudgetExceeded(IndexBudgetKind::kMemory);
    }
    // Quota/work reservations precede mutations of this document's postings.
    size_t before = 0, after = 0;
    while (before < previous.size() || after < next.size()) {
      if (after == next.size() ||
          (before < previous.size() && previous[before] < next[after])) {
        Erase(previous[before++], key);
      } else if (before == previous.size() || next[after] < previous[before]) {
        Insert(next[after++], key);
      } else {
        ++before;
        ++after;
      }
    }
    if (old != state->documents.end() &&
        old->second.coverage == IndexCoverage::kImmutable) {
      --state->immutable_documents;
    }
    if (document.coverage == IndexCoverage::kImmutable) {
      ++state->immutable_documents;
    }
    state->revision_bytes = revisions;
    state->documents.insert_or_assign(key, std::move(document));
    return {};
  }

  void Erase(std::uint32_t gram, DocumentId key) {
    auto posting = state->postings.find(gram);
    if (posting->second.use_count() != 1) {
      posting->second =
          std::make_shared<std::vector<DocumentId>>(*posting->second);
    }
    auto& ids = *posting->second;
    const auto dirty = dirty_postings.find(gram);
    if (dirty != dirty_postings.end()) {
      const auto found = std::find(ids.begin(), ids.end(), key);
      *found = ids.back();
      ids.pop_back();
    } else {
      ids.erase(std::lower_bound(ids.begin(), ids.end(), key));
    }
    --state->posting_entries;
    if (ids.empty()) {
      state->postings.erase(posting);
      dirty_postings.erase(gram);
    }
  }

  void Insert(std::uint32_t gram, DocumentId key) {
    auto& posting = state->postings[gram];
    if (!posting) {
      posting = std::make_shared<std::vector<DocumentId>>();
    } else if (posting.use_count() != 1) {
      posting = std::make_shared<std::vector<DocumentId>>(*posting);
    }
    if (!posting->empty() && posting->back() > key) {
      // Unordered IDs append now; Finish sorts each dirty list once.
      dirty_postings.insert(gram);
    }
    posting->push_back(key);
    ++state->posting_entries;
  }

  void Remove(DocumentId key) {
    auto doc = state->documents.find(key);
    if (doc == state->documents.end()) {
      return;
    }
    for (auto gram : *doc->second.grams) {
      Erase(gram, key);
    }
    if (doc->second.coverage == IndexCoverage::kImmutable) {
      --state->immutable_documents;
    }
    state->revision_bytes -= doc->second.revision.size();
    state->documents.erase(doc);
  }
};

TrigramBuilder::TrigramBuilder(IndexLimits limits)
    : impl_(std::make_unique<Impl>(limits)) {}

TrigramBuilder::TrigramBuilder(const TrigramSnapshot& base, IndexLimits limits)
    : impl_(std::make_unique<Impl>(limits)) {
  impl_->pending_base = base.state_;
}

absl::Status TrigramBuilder::Initialize() {
  std::shared_ptr<const internal::TrigramState> base_state =
      std::move(impl_->pending_base);
  if (base_state == nullptr) {
    return absl::OkStatus();
  }
  const io::Offset base_memory = internal::IndexMemoryCharge(
      base_state->documents.size(), base_state->postings.size(),
      base_state->posting_entries, base_state->revision_bytes);
  if (base_memory > impl_->limits.max_memory_bytes) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  if (impl_->limits.work != nullptr) {
    const auto entries = internal::SaturatingAdd(base_state->documents.size(),
                                                 base_state->postings.size());
    ABSL_RETURN_IF_ERROR(impl_->limits.work->Consume(
        internal::SaturatingAdd(entries, base_state->revision_bytes)));
  }
  *impl_->state = *base_state;
  return absl::OkStatus();
}

TrigramBuilder::~TrigramBuilder() = default;
TrigramBuilder::TrigramBuilder(TrigramBuilder&&) noexcept = default;
TrigramBuilder& TrigramBuilder::operator=(TrigramBuilder&&) noexcept = default;

absl::Status TrigramBuilder::Begin(DocumentId id, std::string revision,
                                   IndexCoverage coverage) {
  if (impl_->id) {
    return absl::FailedPreconditionError("Document transaction is active");
  }
  if (revision.empty() && coverage == IndexCoverage::kImmutable) {
    return absl::InvalidArgumentError(
        "Index requires an authoritative revision");
  }
  if (revision.size() > impl_->limits.max_workspace_bytes ||
      impl_->limits.max_workspace_bytes - revision.size() < 1024) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  if (impl_->extractor.workspace_bytes() >
      impl_->limits.max_workspace_bytes - revision.size()) {
    impl_->extractor.Reset(true);
  }
  impl_->extractor.impl_->memory_limit =
      impl_->limits.max_workspace_bytes - revision.size();
  impl_->id = id;
  impl_->coverage = coverage;
  impl_->revision = std::move(revision);
  impl_->extractor.Reset();
  return absl::OkStatus();
}

absl::Status TrigramBuilder::Append(io::Bytes bytes,
                                    const io::Control& control) {
  if (!impl_->id) {
    return absl::FailedPreconditionError("No document transaction");
  }
  return impl_->extractor.Append(bytes, control, impl_->limits.work);
}

absl::Status TrigramBuilder::Commit(const io::Control& control) {
  if (!impl_->id) {
    return absl::FailedPreconditionError("No document transaction");
  }
  ABSL_ASSIGN_OR_RETURN(auto grams,
                        impl_->extractor.Snapshot(control, impl_->limits.work));
  ABSL_RETURN_IF_ERROR(impl_->CommitPrepared(
      *impl_->id, {impl_->revision, grams.grams_, impl_->coverage}));
  Abort();
  return {};
}

absl::Status TrigramBuilder::AddPrepared(DocumentId id, std::string revision,
                                         const PreparedTrigrams& grams,
                                         IndexCoverage coverage,
                                         const io::Control& control,
                                         IndexWorkBudget* work) {
  if (impl_->id) {
    return absl::FailedPreconditionError("Document transaction is active");
  }
  ABSL_RETURN_IF_ERROR(control.Check());
  if (!grams.grams_) {
    return absl::FailedPreconditionError("Moved-from prepared trigrams");
  }
  if (coverage == IndexCoverage::kImmutable && revision.empty()) {
    return absl::InvalidArgumentError(
        "Immutable index coverage requires a revision");
  }
  return impl_->CommitPrepared(
      id, {std::move(revision), grams.grams_, coverage}, work);
}

absl::Status TrigramBuilder::Merge(const TrigramSnapshot& prepared,
                                   const io::Control& control) {
  if (impl_->id) {
    return absl::FailedPreconditionError("Document transaction is active");
  }
  for (const auto& [id, document] : prepared.state_->documents) {
    ABSL_RETURN_IF_ERROR(control.Check());
    ABSL_RETURN_IF_ERROR(impl_->CommitPrepared(id, document));
  }
  return {};
}

void TrigramBuilder::Abort() {
  impl_->id.reset();
  impl_->revision = std::string{};
  impl_->extractor.Reset();
  impl_->extractor.impl_->memory_limit = impl_->limits.max_workspace_bytes;
}

IndexWorkBudget* TrigramBuilder::work_budget() const {
  return impl_->limits.work;
}

io::Offset TrigramBuilder::workspace_limit() const {
  return impl_->limits.max_workspace_bytes;
}

io::Offset TrigramBuilder::memory_bytes() const {
  return internal::IndexMemoryCharge(
      impl_->state->documents.size(), impl_->state->postings.size(),
      impl_->state->posting_entries, impl_->state->revision_bytes);
}

io::Offset TrigramSnapshot::memory_bytes() const {
  return internal::IndexMemoryCharge(
      state_->documents.size(), state_->postings.size(),
      state_->posting_entries, state_->revision_bytes);
}

io::Offset TrigramBuilder::workspace_bytes() const {
  return internal::SaturatingAdd(impl_->extractor.workspace_bytes(),
                                 impl_->revision.size());
}

bool TrigramBuilder::transaction_active() const {
  return impl_->id.has_value();
}

bool TrigramBuilder::MatchesRevision(DocumentId id,
                                     std::string_view revision) const {
  const auto found = impl_->state->documents.find(id);
  return !revision.empty() && found != impl_->state->documents.end() &&
         found->second.coverage == IndexCoverage::kImmutable &&
         found->second.revision == revision;
}

absl::Status TrigramBuilder::Remove(DocumentId id) {
  if (impl_->id) {
    return absl::FailedPreconditionError("Document transaction is active");
  }
  if (impl_->limits.work != nullptr) {
    auto found = impl_->state->documents.find(id);
    if (found != impl_->state->documents.end()) {
      ABSL_RETURN_IF_ERROR(
          impl_->limits.work->Consume(found->second.grams->size()));
    }
  }
  impl_->Remove(id);
  return absl::OkStatus();
}

absl::StatusOr<TrigramSnapshot> TrigramBuilder::Finish(
    const io::Control& control) {
  if (impl_->id) {
    return absl::FailedPreconditionError("Document transaction is active");
  }
  if (impl_->state->generation == std::numeric_limits<std::uint64_t>::max()) {
    return absl::OutOfRangeError("Index generation overflow");
  }
  if (memory_bytes() > impl_->limits.max_memory_bytes) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  io::Offset work = internal::SaturatingAdd(
      internal::SaturatingAdd(impl_->state->documents.size(),
                              impl_->state->postings.size()),
      impl_->state->revision_bytes);
  for (auto gram : impl_->dirty_postings) {
    work = internal::SaturatingAdd(
        work,
        internal::SortWork(impl_->state->postings.find(gram)->second->size()));
  }
  if (impl_->limits.work != nullptr) {
    ABSL_RETURN_IF_ERROR(impl_->limits.work->Consume(work));
  }
  for (auto gram : impl_->dirty_postings) {
    ABSL_RETURN_IF_ERROR(control.Check());
    auto& ids = *impl_->state->postings.find(gram)->second;
    std::sort(ids.begin(), ids.end());
  }
  ABSL_RETURN_IF_ERROR(control.Check());
  impl_->dirty_postings.clear();
  ++impl_->state->generation;
  TrigramSnapshot snapshot(impl_->state);
  // Subsequent updates share immutable lists and copy the directory of keys.
  impl_->state = std::make_shared<internal::TrigramState>(*impl_->state);
  return snapshot;
}
}  // namespace a11::search
