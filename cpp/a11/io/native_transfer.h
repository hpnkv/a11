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
 * @brief Copy or transmit file ranges using available native facilities.
 *
 * Native paths are selected per operation and fall back on runtime rejection.
 * CopyNewFile never overwrites. SendFileToSocket requires an explicitly
 * supplied raw stream socket; callers retain TLS, framing, compression and
 * integrity processing when required. These synchronous operations can block
 * an OS worker.
 */

#ifndef A11_IO_NATIVE_TRANSFER_H_
#define A11_IO_NATIVE_TRANSFER_H_
#include <cstdint>

#include "a11/io/file.h"

namespace a11::io {
/// Creates a new destination without replacing an existing entry. Uses native
/// cloning/CopyFile2 where available and bounded positioned copying otherwise.
/// A failure can leave a partial destination. Native whole-file operations use
/// OS mutation semantics; finite byte budgets force the bounded copy path.
/// Parent directories must exist. This does not apply authorization, preserve
/// all source metadata, or make a partial destination atomic; use AtomicFile
/// when publication policy requires an exclusive temporary and replacement.
absl::Status CopyNewFile(std::string_view source, std::string_view destination,
                         const TransferOptions& options = {});
/// Sends file bytes to a caller-owned raw stream socket using Linux/macOS
/// sendfile or Windows TransmitFile, with a buffered fallback. This operation
/// must be selected only when no TLS, compression or application stage requires
/// inspection. The socket remains open and the source position is unchanged.
/// Socket is an fd on POSIX and a SOCKET value on Windows. Blocking sockets may
/// delay cancellation; native Windows cancellation drains its completion.
TransferResult SendFileToSocket(const File& file, Offset offset,
                                std::uintptr_t socket, Offset length,
                                const TransferOptions& options = {});
}  // namespace a11::io
#endif  // A11_IO_NATIVE_TRANSFER_H_
