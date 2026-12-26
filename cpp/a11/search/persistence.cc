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

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/crc/crc32c.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>

#include "a11/io/atomic_file.h"
#include "a11/io/buffer.h"
#include "a11/io/source.h"
#include "a11/search/index.h"
#include "a11/search/index_budget.h"
#include "a11/search/internal/index_budget.h"
#include "a11/search/internal/index_state.h"

namespace a11::search {
namespace {
constexpr std::string_view kMagic("A11TRI\0\2", 8);
constexpr std::string_view kVersion1("A11TRI\0\1", 8);

class Encoder {
 public:
  Encoder(io::Sink& sink, const io::Control& control)
      : sink_(sink), control_(control) {
    buffer_.reserve(65536);
  }

  absl::Status Append(std::string_view bytes) {
    while (!bytes.empty()) {
      size_t n = std::min(bytes.size(), 65536 - buffer_.size());
      buffer_.append(bytes.substr(0, n));
      bytes.remove_prefix(n);
      if (buffer_.size() == 65536) {
        ABSL_RETURN_IF_ERROR(Flush());
      }
    }
    return absl::OkStatus();
  }

  absl::Status Varint(std::uint64_t value) {
    std::array<char, 10> encoded{};
    size_t n = 0;
    do {
      auto byte = static_cast<unsigned char>(value & 127U);
      value >>= 7U;
      encoded[n++] = static_cast<char>(byte | (value ? 128U : 0U));
    } while (value);
    return Append({encoded.data(), n});
  }

  absl::Status Finish() {
    ABSL_RETURN_IF_ERROR(Flush());
    std::array<char, 8> trailer{'E', 'N', 'D', '!'};
    auto sum = static_cast<std::uint32_t>(crc_);
    for (size_t i = 0; i < 4; ++i) {
      trailer[i + 4] = static_cast<char>(sum >> (i * 8));
    }
    return io::WriteAll(sink_, {trailer.data(), trailer.size()}, control_);
  }

 private:
  absl::Status Flush() {
    ABSL_RETURN_IF_ERROR(control_.Check());
    crc_ = absl::ExtendCrc32c(crc_, buffer_);
    ABSL_RETURN_IF_ERROR(io::WriteAll(sink_, buffer_, control_));
    buffer_.clear();
    return absl::OkStatus();
  }

  io::Sink& sink_;
  const io::Control& control_;
  std::string buffer_;
  absl::crc32c_t crc_{0};
};

class Decoder {
 public:
  Decoder(io::Source& source, io::Offset maximum, const io::Control& control,
          IndexWorkBudget* work)
      : source_(source), maximum_(maximum), control_(control), work_(work) {}

  absl::StatusOr<std::string> Bytes(size_t n) {
    if (n > maximum_ - consumed_) {
      return absl::ResourceExhaustedError("Index byte bound exceeded");
    }
    std::string output;
    output.reserve(n);
    while (n) {
      if (at_ == size_) {
        ABSL_RETURN_IF_ERROR(Fill());
      }
      const size_t take = std::min(n, size_ - at_);
      output.append(buffer_.data() + at_, take);
      at_ += take;
      consumed_ += take;
      n -= take;
    }
    return output;
  }

  absl::StatusOr<std::uint64_t> Varint() {
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 70; shift += 7) {
      if (at_ == size_) {
        ABSL_RETURN_IF_ERROR(Fill());
      }
      if (consumed_ == maximum_) {
        return absl::ResourceExhaustedError("Index byte bound exceeded");
      }
      const auto byte = static_cast<unsigned char>(buffer_[at_++]);
      ++consumed_;
      if (shift == 63 && byte > 1) {
        return absl::DataLossError("Index varint overflow");
      }
      value |= static_cast<std::uint64_t>(byte & 127U) << shift;
      if (!(byte & 128U)) {
        if (shift != 0 && byte == 0) {
          return absl::DataLossError("Noncanonical index varint");
        }
        return value;
      }
    }
    return absl::DataLossError("Invalid index varint");
  }

  absl::Status Finish() {
    // Hash consumed payload bytes only; the trailer and any read-ahead follow.
    Hash();
    hashing_ = false;
    ABSL_ASSIGN_OR_RETURN(auto trailer, Bytes(8));
    if (trailer.substr(0, 4) != "END!") {
      return absl::DataLossError("Missing index commit marker");
    }
    std::uint32_t expected = 0;
    for (size_t i = 0; i < 4; ++i) {
      expected |=
          static_cast<std::uint32_t>(static_cast<unsigned char>(trailer[i + 4]))
          << (i * 8);
    }
    if (expected != static_cast<std::uint32_t>(crc_)) {
      return absl::DataLossError("Index checksum mismatch");
    }
    if (at_ != size_) {
      return absl::DataLossError("Trailing index data");
    }
    char byte = 0;
    ABSL_RETURN_IF_ERROR(control_.Check());
    ABSL_ASSIGN_OR_RETURN(auto n, source_.Read({&byte, 1}));
    if (n != 0) {
      return absl::DataLossError("Trailing index data");
    }
    return absl::OkStatus();
  }

 private:
  void Hash() {
    if (hashing_) {
      crc_ =
          absl::ExtendCrc32c(crc_, {buffer_.data() + hashed_, at_ - hashed_});
    }
    hashed_ = at_;
  }

  absl::Status Fill() {
    Hash();
    ABSL_RETURN_IF_ERROR(control_.Check());
    if (consumed_ == maximum_) {
      return absl::ResourceExhaustedError("Index byte bound exceeded");
    }
    const size_t want = static_cast<size_t>(
        std::min<io::Offset>(buffer_.size(), maximum_ - consumed_));
    ABSL_ASSIGN_OR_RETURN(auto n, source_.Read({buffer_.data(), want}));
    if (n > want) {
      return absl::DataLossError("Index source overread");
    }
    if (n == 0) {
      return absl::DataLossError("Truncated index");
    }
    if (work_ != nullptr) {
      ABSL_RETURN_IF_ERROR(work_->Consume(n));
    }
    at_ = hashed_ = 0;
    size_ = n;
    return absl::OkStatus();
  }

  io::Source& source_;
  io::Offset maximum_, consumed_ = 0;
  const io::Control& control_;
  std::array<char, 65536> buffer_{};
  IndexWorkBudget* work_;
  size_t at_ = 0, size_ = 0, hashed_ = 0;
  absl::crc32c_t crc_{0};
  bool hashing_ = true;
};
}  // namespace

absl::Status TrigramSnapshot::Write(io::Sink& sink,
                                    const io::Control& control) const {
  Encoder encoder(sink, control);
  ABSL_RETURN_IF_ERROR(encoder.Append(kMagic));
  ABSL_RETURN_IF_ERROR(encoder.Varint(state_->generation));
  ABSL_RETURN_IF_ERROR(encoder.Varint(state_->documents.size()));
  std::vector<DocumentId> ids;
  ids.reserve(state_->documents.size());
  for (const auto& [id, doc] : state_->documents) {
    ids.push_back(id);
  }
  std::sort(ids.begin(), ids.end());
  DocumentId previous = 0;
  for (DocumentId id : ids) {
    ABSL_RETURN_IF_ERROR(control.Check());
    const auto& doc = state_->documents.at(id);
    ABSL_RETURN_IF_ERROR(encoder.Varint(id - previous));
    previous = id;
    ABSL_RETURN_IF_ERROR(
        encoder.Varint(doc.coverage == IndexCoverage::kImmutable ? 0 : 1));
    ABSL_RETURN_IF_ERROR(encoder.Varint(doc.revision.size()));
    ABSL_RETURN_IF_ERROR(encoder.Append(doc.revision));
    ABSL_RETURN_IF_ERROR(encoder.Varint(doc.grams->size()));
    std::uint32_t last = 0;
    for (auto gram : *doc.grams) {
      ABSL_RETURN_IF_ERROR(encoder.Varint(gram - last));
      last = gram;
    }
  }
  return encoder.Finish();
}

absl::StatusOr<TrigramSnapshot> TrigramSnapshot::Read(
    io::Source& source, IndexStorageLimits limits, const io::Control& control) {
  // Keep the read buffer on the heap: callers may run on fixed-size fibers.
  if (limits.max_workspace_bytes < 65536 || limits.max_memory_bytes < 512) {
    return internal::BudgetExceeded(IndexBudgetKind::kMemory);
  }
  auto decoder =
      std::make_unique<Decoder>(source, limits.max_bytes, control, limits.work);
  ABSL_ASSIGN_OR_RETURN(auto magic, decoder->Bytes(kMagic.size()));
  if (magic != kMagic && magic != kVersion1) {
    return absl::DataLossError("Unsupported index format");
  }
  auto state = std::make_shared<internal::TrigramState>();
  ABSL_ASSIGN_OR_RETURN(state->generation, decoder->Varint());
  ABSL_ASSIGN_OR_RETURN(auto count, decoder->Varint());
  if (count > limits.max_documents) {
    return absl::ResourceExhaustedError("Index document limit exceeded");
  }
  DocumentId id = 0;
  for (std::uint64_t i = 0; i < count; ++i) {
    ABSL_RETURN_IF_ERROR(control.Check());
    ABSL_ASSIGN_OR_RETURN(auto delta, decoder->Varint());
    if ((i && delta == 0) ||
        delta > std::numeric_limits<DocumentId>::max() - id) {
      return absl::DataLossError("Invalid document ordering");
    }
    id += delta;
    std::uint64_t coverage = 0;
    if (magic == kMagic) {
      ABSL_ASSIGN_OR_RETURN(coverage, decoder->Varint());
    }
    if (coverage > 1) {
      return absl::DataLossError("Invalid coverage kind");
    }
    ABSL_ASSIGN_OR_RETURN(auto length, decoder->Varint());
    if (length == 0 && coverage == 0) {
      return absl::DataLossError("Missing index revision");
    }
    if (length > limits.max_revision_bytes) {
      return absl::ResourceExhaustedError("Index revision limit exceeded");
    }
    if (length > limits.max_workspace_bytes - 65536) {
      return internal::BudgetExceeded(IndexBudgetKind::kMemory);
    }
    ABSL_ASSIGN_OR_RETURN(auto revision,
                          decoder->Bytes(static_cast<size_t>(length)));
    ABSL_ASSIGN_OR_RETURN(auto grams_count, decoder->Varint());
    if (grams_count > limits.max_document_trigrams ||
        state->posting_entries > limits.max_posting_entries ||
        grams_count > limits.max_posting_entries - state->posting_entries) {
      return absl::ResourceExhaustedError("Index posting limit exceeded");
    }
    if (internal::SaturatingAdd(65536 + length,
                                internal::SaturatingMultiply(grams_count, 4)) >
        limits.max_workspace_bytes) {
      return internal::BudgetExceeded(IndexBudgetKind::kMemory);
    }
    const auto revisions =
        internal::SaturatingAdd(state->revision_bytes, length);
    if (internal::IndexMemoryCharge(
            state->documents.size() + 1, state->postings.size(),
            state->posting_entries + static_cast<size_t>(grams_count),
            revisions) > limits.max_memory_bytes) {
      return internal::BudgetExceeded(IndexBudgetKind::kMemory);
    }
    auto grams = std::make_shared<std::vector<std::uint32_t>>();
    grams->reserve(static_cast<size_t>(grams_count));
    std::uint32_t gram = 0;
    for (std::uint64_t g = 0; g < grams_count; ++g) {
      ABSL_ASSIGN_OR_RETURN(auto step, decoder->Varint());
      if ((g && step == 0) || step > 0xffffffU - gram) {
        return absl::DataLossError("Invalid trigram ordering");
      }
      gram += static_cast<std::uint32_t>(step);
      grams->push_back(gram);
      if (state->postings.find(gram) == state->postings.end() &&
          internal::IndexMemoryCharge(
              state->documents.size() + 1, state->postings.size() + 1,
              state->posting_entries + static_cast<size_t>(grams_count),
              revisions) > limits.max_memory_bytes) {
        return internal::BudgetExceeded(IndexBudgetKind::kMemory);
      }
      auto& posting = state->postings[gram];
      if (!posting) {
        posting = std::make_shared<std::vector<DocumentId>>();
      }
      posting->push_back(id);
    }
    state->revision_bytes = revisions;
    state->posting_entries += static_cast<size_t>(grams_count);
    if (coverage == 0) {
      ++state->immutable_documents;
    }
    state->documents.emplace(id, internal::IndexedDocument{
                                     std::move(revision), std::move(grams),
                                     coverage == 0 ? IndexCoverage::kImmutable
                                                   : IndexCoverage::kObserved});
  }
  ABSL_RETURN_IF_ERROR(decoder->Finish());
  return TrigramSnapshot(std::move(state));
}

absl::Status TrigramSnapshot::Checkpoint(std::string path,
                                         const io::Control& control,
                                         bool durable) const {
  A11_CREATE_OR_RETURN(auto output, io::AtomicFile::Create(std::move(path)));
  ABSL_RETURN_IF_ERROR(Write(*output, control));
  ABSL_RETURN_IF_ERROR(control.Check());
  return output->Commit(durable);
}
}  // namespace a11::search
