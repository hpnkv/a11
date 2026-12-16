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

#include "a11/io/cache.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include <absl/status/status_macros.h>

namespace a11::io {
absl::StatusOr<std::unique_ptr<RangeCache>> RangeCache::Create(
    const RandomAccess& source, RangeCacheOptions options) {
  if (options.pages == 0 || options.pages > 4096 || options.page_bytes == 0 ||
      options.page_bytes > 16 * 1024 * 1024 ||
      options.page_bytes > 1024ULL * 1024 * 1024 / options.pages) {
    return absl::InvalidArgumentError(
        "Range cache requires 1..4096 pages, at most 1 GiB");
  }
  auto cache = std::unique_ptr<RangeCache>(new RangeCache(source, options));
  cache->pages_.reserve(options.pages);
  return cache;
}

absl::StatusOr<std::shared_ptr<const std::string>> RangeCache::Load(
    Offset offset) const {
  ABSL_RETURN_IF_ERROR(options_.control.Check());
  for (size_t i = 0; i < pages_.size(); ++i) {
    if (pages_[i].offset == offset) {
      ++statistics_.hits;
      auto result = pages_[i].bytes;
      std::rotate(pages_.begin() + static_cast<ptrdiff_t>(i),
                  pages_.begin() + static_cast<ptrdiff_t>(i + 1), pages_.end());
      return result;
    }
  }
  ++statistics_.misses;
  const size_t length = static_cast<size_t>(std::min<Offset>(
      options_.page_bytes, std::numeric_limits<Offset>::max() - offset));
  auto storage = std::make_shared<std::string>(length, '\0');
  size_t filled = 0;
  while (filled < length) {
    ABSL_RETURN_IF_ERROR(options_.control.Check());
    ABSL_ASSIGN_OR_RETURN(
        auto n, source_.ReadAt(offset + filled,
                               {storage->data() + filled, length - filled}));
    if (n > length - filled) {
      return absl::DataLossError("Cache source overread");
    }
    statistics_.bytes_read += n;
    filled += n;
    if (n == 0) {
      break;
    }
  }
  storage->resize(filled);
  if (pages_.size() == options_.pages) {
    // Returned windows retain their page owner after this LRU reference drops.
    pages_.erase(pages_.begin());
  }
  pages_.push_back({offset, storage});
  return storage;
}

absl::StatusOr<size_t> RangeCache::ReadAt(Offset offset,
                                          MutableBytes bytes) const {
  if (bytes.size() > std::numeric_limits<Offset>::max() - offset) {
    return absl::OutOfRangeError("Cached read range overflow");
  }
  size_t copied = 0;
  while (copied < bytes.size()) {
    const Offset current = offset + copied;
    const Offset page = current - current % options_.page_bytes;
    ABSL_ASSIGN_OR_RETURN(auto data, Load(page));
    const size_t within = static_cast<size_t>(current - page);
    if (within >= data->size()) {
      break;
    }
    const size_t n = std::min(bytes.size() - copied, data->size() - within);
    std::memcpy(bytes.data() + copied, data->data() + within, n);
    copied += n;
  }
  return copied;
}

absl::StatusOr<Buffer> RangeCache::Window(Offset offset) const {
  const Offset page = offset - offset % options_.page_bytes;
  ABSL_ASSIGN_OR_RETURN(auto data, Load(page));
  const size_t within = static_cast<size_t>(offset - page);
  if (within >= data->size()) {
    return Buffer{};
  }
  const Bytes view(data->data() + within, data->size() - within);
  return absl::MakeCordFromExternal(view, [data = std::move(data)] {});
}

void RangeCache::Invalidate() {
  pages_.clear();
}
}  // namespace a11::io
