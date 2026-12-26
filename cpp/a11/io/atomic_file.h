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
 * @brief Publish an exclusively created sibling file with atomic replacement.
 *
 * Writes go to a unique same-directory temporary. Commit publishes one
 * directory entry; destruction removes an unpublished temporary. Commit(true)
 * additionally synchronizes file contents and the containing directory where
 * supported. Replacement creates a new inode and does not preserve destination
 * permissions or metadata. Resolve authorization and metadata policy in the
 * calling layer.
 */

#ifndef A11_IO_ATOMIC_FILE_H_
#define A11_IO_ATOMIC_FILE_H_

#include <memory>
#include <string>

#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/factory.h"
#include "a11/io/buffer.h"
#include "a11/io/file.h"
#include "a11/io/source.h"

namespace a11::io {
/// Same-directory exclusive temporary. Destruction removes an uncommitted file.
/// Commit replaces the directory entry atomically. A directory-sync failure can
/// be reported after replacement; it never restores the previous destination.
/// Calls require external serialization; this owner retains its destination
/// path and descriptor and creates no worker or scheduler.
///
/// Construct via Create(path, permissions = 0600) or CreateUnique(...).
/// Creates without following an existing temporary symlink. POSIX applies
/// permissions through umask; the destination is replaced by this new inode.
class AtomicFile final : public Sink, public a11::Factory<AtomicFile> {
  friend class a11::Factory<AtomicFile>;

 public:
  AtomicFile(const AtomicFile&) = delete;
  AtomicFile& operator=(const AtomicFile&) = delete;
  ~AtomicFile() override;
  absl::StatusOr<size_t> Write(Bytes bytes) override;
  /// Publishes bytes written so far. durable requests file sync plus parent
  /// directory sync on POSIX. Windows flushes the file before and after its
  /// handle-relative replacement; it does not promise a directory barrier.
  /// This reports storage-stack acknowledgement, subject to filesystem limits.
  /// A second commit or a write after publication returns FailedPrecondition.
  absl::Status Commit(bool durable = true);

 private:
  explicit AtomicFile(std::string path, unsigned permissions = 0600);
  absl::Status Initialize();

  std::string path_;
  unsigned permissions_ = 0600;
  std::string temporary_;
  File file_;
  bool committed_ = false;
};
}  // namespace a11::io
#endif  // A11_IO_ATOMIC_FILE_H_
