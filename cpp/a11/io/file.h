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
 * @brief Own native files, map pinned bytes, and share CPU memory.
 *
 * File owns a descriptor, including a CRT descriptor on Windows. Positioned
 * operations preserve the sequential cursor. Blocking native calls have
 * ordinary OS interruption limits; offload sustained work to caller-owned
 * BlockingPool. Mappings require a stable extent for their entire retained
 * lifetime. Mutable or externally truncatable files use buffered reads. Shared
 * mappings provide storage visibility, not interprocess locking or device
 * synchronization.
 */

#ifndef A11_IO_FILE_H_
#define A11_IO_FILE_H_

#include <span>
#include <string_view>
#include <utility>

#include "a11/io/source.h"

namespace a11::io {

/// ReadWrite opens an existing file without truncating. CreateExclusive creates
/// a new read/write file and fails with AlreadyExists for an existing entry.
enum class OpenMode { kRead, kReadWrite, kCreateExclusive };

/// One native metadata observation. Equality detects observed changes only;
/// it supplies neither a revision lease nor an immutable-content identity.
struct FileInfo {
  Offset size = 0;
  std::uint64_t device = 0;
  std::uint64_t inode = 0;
  /// Unix epoch seconds and a nonnegative nanosecond remainder on every host.
  std::int64_t modified_seconds = 0;
  std::int64_t modified_nanoseconds = 0;
  std::int64_t changed_seconds = 0;
  std::int64_t changed_nanoseconds = 0;
  bool operator==(const FileInfo&) const = default;
};

/// Owns one descriptor. Sequential operations require external serialization;
/// ReadAt/WriteAt may run concurrently on disjoint regions.
/// Close/move/destruction require all calls to finish. Higher-level pumps
/// check cancellation between blocking syscalls; File itself has no Control.
class File final : public Source, public Sink, public RandomAccess {
 public:
  File() = default;

  File(File&& other) noexcept
      : fd_(std::exchange(other.fd_, -1)),
        position_(std::exchange(other.position_, 0)),
        stream_(other.stream_),
        writable_(other.writable_) {}

  File& operator=(File&& other) noexcept;
  ~File() override;
  File(const File&) = delete;
  File& operator=(const File&) = delete;

  /// Opens regular files only; rejects a final symlink and embedded NUL bytes.
  /// Ancestor path resolution follows OS semantics; this is not a sandbox.
  /// Creation applies permissions through the POSIX umask. Windows creates a
  /// protected ACL for the owner, primary group and Everyone from these rights;
  /// 0600 grants access only to the creator. Native metadata retains OS modes.
  static absl::StatusOr<File> Open(std::string_view path,
                                   OpenMode mode = OpenMode::kRead,
                                   unsigned permissions = 0600);

  /// Takes ownership, including pipes and sockets. Caller supplies valid
  /// access.
  static File Adopt(int descriptor, OpenMode access) {
    File file(descriptor);
    file.writable_ = access != OpenMode::kRead;
    return file;
  }

  bool writable() const { return fd_ >= 0 && writable_; }

  /// Borrows the descriptor (-1 when empty). Caller must not close it, change
  /// its access/position policy, or retain it past this owner's lifetime.
  int descriptor() const { return fd_; }

  /// Transfers descriptor ownership to the caller and empties this file.
  /// Windows regular-file sequential positions are adapter-local and are not
  /// encoded into the returned CRT descriptor's kernel cursor.
  int Release() { return std::exchange(fd_, -1); }

  /// Releases ownership, reporting close errors. Repeated Close is successful.
  /// Neither Close nor destruction waits for other users of the descriptor.
  absl::Status Close();
  /// Synchronizes file data and metadata to the operating system storage stack.
  absl::Status Sync() const;
  /// Observes metadata on the owned descriptor, including its current extent.
  absl::StatusOr<FileInfo> Stat() const;
  absl::StatusOr<size_t> Read(MutableBytes destination) override;
  absl::StatusOr<size_t> Write(Bytes bytes) override;
  absl::StatusOr<size_t> ReadAt(Offset offset,
                                MutableBytes destination) const override;
  absl::StatusOr<size_t> WriteAt(Offset offset, Bytes bytes) const;
  /// Processes the first min(64, spans.size()) spans. POSIX uses one vectored
  /// syscall; Windows uses
  /// bounded scalar operations. Returns the actual transferred prefix.
  absl::StatusOr<size_t> ReadV(std::span<const MutableBytes> destinations);
  absl::StatusOr<size_t> WriteV(std::span<const Bytes> sources);

 private:
  explicit File(int fd) : fd_(fd) {}

  int fd_ = -1;
  Offset position_ = 0;
  bool stream_ = true;
  bool writable_ = true;
};

/// Sequential descriptor ownership for pipes, terminals and ordinary streams.
/// Exposes only sequential capabilities. POSIX supports sockets; Windows
/// accepts CRT-owned file/pipe descriptors. Calls require external
/// serialization.
class DescriptorStream final : public Source, public Sink {
 public:
  static DescriptorStream Adopt(int descriptor) {
    return DescriptorStream(File::Adopt(descriptor, OpenMode::kReadWrite));
  }

  DescriptorStream(DescriptorStream&&) noexcept = default;
  DescriptorStream& operator=(DescriptorStream&&) noexcept = default;

  absl::StatusOr<size_t> Read(MutableBytes bytes) override {
    return descriptor_.Read(bytes);
  }

  absl::StatusOr<size_t> Write(Bytes bytes) override {
    return descriptor_.Write(bytes);
  }

  int descriptor() const { return descriptor_.descriptor(); }

  absl::Status Close() { return descriptor_.Close(); }

 private:
  explicit DescriptorStream(File descriptor)
      : descriptor_(std::move(descriptor)) {}

  File descriptor_;
};

/// Requires a caller guarantee against truncation or incompatible mutation for
/// the complete retained lifetime. Returned slices retain the mapping. Ordinary
/// mutable-file processing should use ReadAt. Empty ranges return empty
/// storage. The File can close after successful mapping; the returned Cord
/// retains the mapping until its final shared slice is destroyed. This lifetime
/// is independent of the caller's guarantee against truncation and mutation.
absl::StatusOr<Buffer> MapImmutableFile(const File& file, Offset offset,
                                        size_t length);

/// Owned local descriptor (POSIX) or section HANDLE (Windows). Transfer this
/// capability with SCM_RIGHTS or DuplicateHandle; integer values alone grant no
/// cross-process access. The receiver adopts its own transferred native handle.
class SharedMemoryHandle {
 public:
  enum class Extent { kGuaranteedStable };
  SharedMemoryHandle() = default;
  SharedMemoryHandle(SharedMemoryHandle&& other) noexcept;
  SharedMemoryHandle& operator=(SharedMemoryHandle&& other) noexcept;
  ~SharedMemoryHandle();
  SharedMemoryHandle(const SharedMemoryHandle&) = delete;
  SharedMemoryHandle& operator=(const SharedMemoryHandle&) = delete;
  /// Takes ownership. The caller guarantees that every participant preserves
  /// the extent for all mapping lifetimes. Ordinary mutable files are unsafe.
  static SharedMemoryHandle Adopt(std::intptr_t native, size_t length, Extent);
  absl::StatusOr<SharedMemoryHandle> Duplicate() const;

  std::intptr_t get() const { return native_; }

  size_t size() const { return length_; }

  std::intptr_t Release() { return std::exchange(native_, -1); }

 private:
  std::intptr_t native_ = -1;
  size_t length_ = 0;
};

/// Anonymous process-shared CPU memory, usable by fork descendants. Does not
/// provide interprocess synchronization or device coherence. Moves transfer
/// mapping ownership; raw views require the current owner to retain the
/// mapping.
class SharedMemory {
 public:
  SharedMemory() = default;
  SharedMemory(SharedMemory&& other) noexcept;
  SharedMemory& operator=(SharedMemory&& other) noexcept;
  ~SharedMemory();
  SharedMemory(const SharedMemory&) = delete;
  SharedMemory& operator=(const SharedMemory&) = delete;
  /// Creates a positive extent with CPU read/write access. Native address-space
  /// and storage limits can reject allocation even within size_t's range.
  static absl::StatusOr<SharedMemory> Create(size_t length);
  /// Retains an owned section/descriptor. MapViewOfFile/mmap validates access;
  /// POSIX participants must honor the handle's stable-extent contract.
  static absl::StatusOr<SharedMemory> Import(SharedMemoryHandle handle);
  /// Duplicates the capability without extending the mapping's raw-view life.
  absl::StatusOr<SharedMemoryHandle> Export() const;

  MutableBytes bytes() { return {data_, size_}; }

 private:
  char* absl_nullable data_ = nullptr;
  size_t size_ = 0;
  SharedMemoryHandle handle_;
};

/// Positioned transfer. Uses Linux copy_file_range where accepted, and bounded
/// buffered copying otherwise. Neither descriptor's seek position changes.
/// Same-object copies are rejected; partial progress survives errors. Does not
/// bypass a caller's transformation or protocol processing.
TransferResult CopyFileRange(const File& source, Offset source_offset,
                             const File& destination, Offset destination_offset,
                             Offset length,
                             const TransferOptions& options = {});

}  // namespace a11::io
#endif  // A11_IO_FILE_H_
