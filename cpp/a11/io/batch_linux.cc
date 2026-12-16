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
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "a11/io/internal/batch.h"
#include "a11/io/internal/cancellation_wake.h"

namespace a11::io::internal {
namespace {
unsigned Load(unsigned* pointer) {
  // Acquire pairs with kernel publication of ring entries and completion data.
  return std::atomic_ref<unsigned>(*pointer).load(std::memory_order_acquire);
}

void Store(unsigned* pointer, unsigned value) {
  std::atomic_ref<unsigned>(*pointer).store(value, std::memory_order_release);
}

class Ring {
 public:
  ~Ring() {
    if (sqes_ != MAP_FAILED) {
      ::munmap(sqes_, sqes_bytes_);
    }
    if (cq_ != MAP_FAILED && cq_ != sq_) {
      ::munmap(cq_, cq_bytes_);
    }
    if (sq_ != MAP_FAILED) {
      ::munmap(sq_, sq_bytes_);
    }
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  bool Open(unsigned entries) {
    io_uring_params p{};
    fd_ = static_cast<int>(::syscall(SYS_io_uring_setup, entries, &p));
    if (fd_ < 0) {
      return false;
    }
    sq_bytes_ = p.sq_off.array + p.sq_entries * sizeof(unsigned);
    cq_bytes_ = p.cq_off.cqes + p.cq_entries * sizeof(io_uring_cqe);
    if (p.features & IORING_FEAT_SINGLE_MMAP) {
      sq_bytes_ = std::max(sq_bytes_, cq_bytes_);
    }
    sq_ = ::mmap(nullptr, sq_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_,
                 IORING_OFF_SQ_RING);
    if (sq_ == MAP_FAILED) {
      return false;
    }
    cq_ = (p.features & IORING_FEAT_SINGLE_MMAP)
              ? sq_
              : ::mmap(nullptr, cq_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd_, IORING_OFF_CQ_RING);
    if (cq_ == MAP_FAILED) {
      return false;
    }
    sqes_bytes_ = p.sq_entries * sizeof(io_uring_sqe);
    sqes_ = ::mmap(nullptr, sqes_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd_, IORING_OFF_SQES);
    if (sqes_ == MAP_FAILED) {
      return false;
    }
    auto sq = [&](unsigned offset) {
      return reinterpret_cast<unsigned*>(static_cast<char*>(sq_) + offset);
    };
    auto cq = [&](unsigned offset) {
      return reinterpret_cast<unsigned*>(static_cast<char*>(cq_) + offset);
    };
    sq_head_ = sq(p.sq_off.head);
    sq_tail_ = sq(p.sq_off.tail);
    tail_ = Load(sq_tail_);
    sq_mask_ = *sq(p.sq_off.ring_mask);
    sq_entries_ = p.sq_entries;
    array_ = sq(p.sq_off.array);
    cq_head_ = cq(p.cq_off.head);
    cq_tail_ = cq(p.cq_off.tail);
    cq_mask_ = *cq(p.cq_off.ring_mask);
    completions_ = reinterpret_cast<io_uring_cqe*>(static_cast<char*>(cq_) +
                                                   p.cq_off.cqes);
    return true;
  }

  io_uring_sqe* Add(std::uint64_t id) {
    unsigned tail = tail_;
    if (tail - Load(sq_head_) >= sq_entries_) {
      return nullptr;
    }
    const unsigned index = tail & sq_mask_;
    auto* entry = &static_cast<io_uring_sqe*>(sqes_)[index];
    std::memset(entry, 0, sizeof(*entry));
    entry->user_data = id;
    array_[index] = index;
    tail_ = tail + 1;
    return entry;
  }

  absl::Status Submit() {
    Store(sq_tail_, tail_);
    while (const unsigned pending = Load(sq_tail_) - Load(sq_head_)) {
      const auto sent =
          ::syscall(SYS_io_uring_enter, fd_, pending, 0, 0, nullptr, 0);
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent <= 0) {
        return absl::ErrnoToStatus(sent < 0 ? errno : EIO, "io_uring_enter");
      }
    }
    return absl::OkStatus();
  }

  template <class Visitor>
  void DiscardUnsubmitted(Visitor visit) {
    unsigned head = Load(sq_head_), tail = Load(sq_tail_);
    while (head != tail) {
      visit(
          static_cast<io_uring_sqe*>(sqes_)[array_[head & sq_mask_]].user_data);
      ++head;
    }
    tail_ = Load(sq_head_);
    Store(sq_tail_, tail_);
  }

  struct Completion {
    std::uint64_t user_data;
    int res;
  };

  std::optional<Completion> Pop() {
    const unsigned head = Load(cq_head_);
    if (head == Load(cq_tail_)) {
      return std::nullopt;
    }
    const auto& native = completions_[head & cq_mask_];
    const Completion entry{native.user_data, native.res};
    Store(cq_head_, head + 1);
    return entry;
  }

  void Wait(int wake) const {
    pollfd ready[2]{{fd_, POLLIN, 0}, {wake, POLLIN, 0}};
    ::poll(ready, 2, -1);
    if ((ready[1].revents & POLLIN) != 0) {
      std::uint64_t value = 0;
      while (::read(wake, &value, sizeof(value)) < 0 && errno == EINTR) {}
    }
  }

 private:
  int fd_ = -1;
  void* sq_ = MAP_FAILED;
  void* cq_ = MAP_FAILED;
  void* sqes_ = MAP_FAILED;
  size_t sq_bytes_ = 0, cq_bytes_ = 0, sqes_bytes_ = 0;
  unsigned *sq_head_ = nullptr, *sq_tail_ = nullptr, *array_ = nullptr;
  unsigned *cq_head_ = nullptr, *cq_tail_ = nullptr;
  unsigned sq_mask_ = 0, cq_mask_ = 0, sq_entries_ = 0, tail_ = 0;
  io_uring_cqe* completions_ = nullptr;
};
}  // namespace

std::optional<BatchResult> NativeBatch(std::span<const FileRequest> requests,
                                       const GuardedCompletion& complete,
                                       const BatchOptions& options) {
  Ring ring;
  if (!ring.Open(static_cast<unsigned>(options.max_inflight * 2))) {
    return std::nullopt;
  }
  const int wake_descriptor = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (wake_descriptor < 0) {
    return std::nullopt;
  }
  auto wake_owner = File::Adopt(wake_descriptor, OpenMode::kReadWrite);
  CancellationWake cancellation(options.control, [wake_descriptor] {
    const std::uint64_t value = 1;
    while (::write(wake_descriptor, &value, sizeof(value)) < 0 &&
           errno == EINTR) {}
  });
  BatchResult result;
  result.backend = "io_uring";

  struct Slot {
    size_t request = 0;
    bool cancelled = false;
  };

  absl::flat_hash_map<std::uint64_t, Slot> active;
  active.reserve(options.max_inflight);
  size_t next = 0;
  constexpr std::uint64_t cancel_flag = 1ULL << 63U;
  auto finish = [&](FileCompletion event) {
    ++result.completed;
    result.bytes += event.bytes;
    if (!event.status.ok()) {
      ++result.failed;
    }
    if (complete) {
      auto status = complete(event);
      if (!status.ok() && result.status.ok()) {
        result.status = std::move(status);
      }
    }
  };
  while (next < requests.size() || !active.empty()) {
    auto control = options.control.Check();
    if (!control.ok() && result.status.ok()) {
      result.status = std::move(control);
    }
    while (result.status.ok() && next < requests.size() &&
           active.size() < options.max_inflight) {
      const auto& request = requests[next];
      if (std::holds_alternative<Bytes>(request.data) &&
          !request.file->writable()) {
        ++result.submitted;
        finish({next++, 0, absl::PermissionDeniedError("File is read-only")});
        continue;
      }
      auto* entry = ring.Add(next + 1);
      if (entry == nullptr) {
        break;
      }
      entry->opcode = std::holds_alternative<MutableBytes>(request.data)
                          ? IORING_OP_READ
                          : IORING_OP_WRITE;
      entry->fd = request.file->descriptor();
      entry->off = request.offset;
      std::visit(
          [&](auto bytes) {
            entry->addr = reinterpret_cast<std::uintptr_t>(bytes.data());
            entry->len = static_cast<unsigned>(bytes.size());
          },
          request.data);
      active.emplace(next + 1, Slot{next, false});
      ++next;
      ++result.submitted;
    }
    if (!result.status.ok()) {
      next = requests.size();
      for (auto& [id, slot] : active) {
        if (slot.cancelled) {
          continue;
        }
        auto* entry = ring.Add(cancel_flag | id);
        if (entry == nullptr) {
          break;
        }
        entry->opcode = IORING_OP_ASYNC_CANCEL;
        entry->addr = id;
        slot.cancelled = true;
      }
    }
    auto submitted = ring.Submit();
    if (!submitted.ok()) {
      if (result.status.ok()) {
        result.status = submitted;
      }
      ring.DiscardUnsubmitted([&](std::uint64_t id) {
        if (id & cancel_flag) {
          return;
        }
        auto it = active.find(id);
        if (it != active.end()) {
          finish({it->second.request, 0, submitted});
          active.erase(it);
        }
      });
    }
    bool observed = false;
    while (auto event = ring.Pop()) {
      observed = true;
      if (event->user_data & cancel_flag) {
        // Cancel acknowledgements leave the original I/O active until its CQE.
        continue;
      }
      auto it = active.find(event->user_data);
      if (it == active.end()) {
        continue;
      }
      const size_t id = it->second.request;
      active.erase(it);
      if (options.backend == BatchBackend::kAuto &&
          (event->res == -EINVAL || event->res == -EOPNOTSUPP ||
           event->res == -ENOSYS || event->res == -EPERM)) {
        finish(RunRequest(requests[id], id));
      } else if (event->res < 0) {
        finish({id, 0, absl::ErrnoToStatus(-event->res, "async file request")});
      } else {
        finish({id, static_cast<size_t>(event->res), {}});
      }
    }
    if (!observed && !active.empty()) {
      ring.Wait(wake_descriptor);
    }
  }
  return result;
}
}  // namespace a11::io::internal
