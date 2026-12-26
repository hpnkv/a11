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
 * @brief Cache immutable positioned ranges in a bounded LRU.
 *
 * The caller pins source identity and revision and serializes cache
 * operations. Window retains a page even after cache eviction. The page-count
 * bound applies to cache-owned references, so callers separately budget their
 * retained windows. Invalidate drops cache references and leaves already
 * returned windows valid.
 */

#ifndef A11_IO_CACHE_H_
#define A11_IO_CACHE_H_
#include <memory>
#include <vector>

#include "a11/factory.h"
#include "a11/io/source.h"

namespace a11::io {
struct RangeCacheOptions {
  /// Page size in [1, 16 MiB] and entry count in [1, 4096], with a product at
  /// most 1 GiB. Caller-retained windows are additional storage.
  size_t page_bytes = 65536;
  size_t pages = 16;
  Control control = {};
};

struct RangeCacheStatistics {
  Offset hits = 0;
  Offset misses = 0;
  Offset bytes_read = 0;
};

/// Bounded LRU page cache over a borrowed immutable positioned source. Calls
/// require external serialization. The caller pins a revision and invalidates
/// before changing it; short reads are filled and failures are not cached.
/// The source and configured Control ancestors outlive the cache.
class RangeCache final : public RandomAccess, public a11::Factory<RangeCache> {
  friend class a11::Factory<RangeCache>;

 public:
  RangeCache(const RangeCache&) = delete;
  RangeCache& operator=(const RangeCache&) = delete;
  absl::StatusOr<size_t> ReadAt(Offset offset,
                                MutableBytes bytes) const override;
  /// Returns a retained view up to the end of one page. No coalescing or copy.
  /// Retained views can exceed the cache's own memory bound; callers own those
  /// lifetimes and may use DetachedSlice to limit retained allocations.
  absl::StatusOr<Buffer> Window(Offset offset) const;
  /// Drops cached references without changing cumulative statistics. Existing
  /// Window results remain live and retain their old revision's bytes.
  void Invalidate();

  RangeCacheStatistics statistics() const { return statistics_; }

 private:
  explicit RangeCache(const RandomAccess& source,
                      RangeCacheOptions options = {})
      : source_(source), options_(options) {}

  absl::Status Initialize();

  struct Page {
    Offset offset = 0;
    std::shared_ptr<const std::string> bytes;
  };

  absl::StatusOr<std::shared_ptr<const std::string>> Load(Offset offset) const;
  const RandomAccess& source_;
  RangeCacheOptions options_;
  mutable std::vector<Page> pages_;
  mutable RangeCacheStatistics statistics_;
};
}  // namespace a11::io
#endif  // A11_IO_CACHE_H_
