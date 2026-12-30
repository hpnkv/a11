// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file
 * @brief Every installed A11 header, compiled with exceptions disabled.
 *
 * A11's own libraries are built `-fno-exceptions` (see the exception policy
 * block in cpp/CMakeLists.txt), but its headers are also compiled by
 * *consumers*, whose build may go either way. This translation unit pins the
 * direction that is easy to break: a `try` or a `throw` added to a public
 * header compiles fine in a build with exceptions on and fails here, which is a
 * build error in the commit that introduced it rather than a puzzle for whoever
 * next flips a library.
 *
 * The other direction -- that the headers still work *with* exceptions -- is
 * covered by every other test in this directory, which are compiled normally.
 *
 * Add new public headers here. There is no automatic globbing on purpose: a
 * header that nobody added is a header nobody promised to keep compiling.
 */

#include "a11/actions/action.h"
#include "a11/c_api/a11_c_api.h"
#include "a11/actions/authorization.h"
#include "a11/actions/dispatch.h"
#include "a11/actions/log.h"
#include "a11/actions/reference_mirror.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/actions/stream_reference.h"
#include "a11/concurrency/callback_scheduler.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/inline_pump.h"
#include "a11/data/json.h"
#include "a11/data/msgpack.h"
#include "a11/data/serial_tags.h"
#include "a11/data/serializable.h"
#include "a11/data/serialization.h"
#include "a11/data/status_value.h"
#include "a11/data/types.h"
#include "a11/exception_guard.h"
#include "a11/flow/contract.h"
#include "a11/flow/document.h"
#include "a11/flow/escape.h"
#include "a11/flow/file_modules.h"
#include "a11/flow/interactive.h"
#include "a11/flow/internal/editor_documentation.h"
#include "a11/flow/internal/execution.h"
#include "a11/flow/internal/frame.h"
#include "a11/flow/limits.h"
#include "a11/flow/module.h"
#include "a11/flow/module_json.h"
#include "a11/flow/regex_literal.h"
#include "a11/flow/single_item.h"
#include "a11/flow/temporal.h"
#include "a11/internal/regex.h"
#include "a11/json_codec.h"
#include "a11/net/byte_chunking.h"
#include "a11/net/channel_wire_stream.h"
#include "a11/net/http.h"
#include "a11/net/http/relay.h"
#include "a11/net/in_process_wire_stream.h"
#include "a11/net/wire_stream.h"
#include "a11/net/wire_stream_with_recv.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"
#include "a11/percent.h"
#include "a11/process/process.h"
#include "a11/process/terminal.h"
#include "a11/service/service.h"
#include "a11/service/session.h"
#include "a11/status.h"
#include "a11/sql/adapters/json.h"
#include "a11/sql/adapters/time.h"
#include "a11/sql/adapters/uuid.h"
#include "a11/sql/bind.h"
#include "a11/sql/database.h"
#include "a11/sql/identifier.h"
#include "a11/sql/query.h"
#include "a11/sql/read.h"
#include "a11/sql/relational.h"
#include "a11/sql/sql.h"
#include "a11/sql/trusted_sql.h"
#include "a11/sql/value.h"
#if defined(A11_CANARY_SQL_SQLITE)
#include "a11/sql/sqlite.h"
#endif
#if defined(A11_CANARY_SQL_POSTGRES)
#include "a11/sql/postgres.h"
#endif
#include "a11/stores/chunk_store.h"
#include "a11/stores/local_chunk_store.h"
#include "redis/redis.h"
#include "a11/time.h"
#include "a11/utf8.h"
#include "a11/uuid.h"
#include "sdk/http/actions/http_actions.h"
#include "sdk/http/render/protocol.h"
#include "sdk/http/render/web_render.h"
#include "sdk/llm_context/transform.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/fiber_diagnostics.h"
#include "thread/introspect.h"
#include "thread/select.h"
#include "thread/selectables.h"

// Compiled, not run: the assertion is that the above parse and instantiate with
// -fno-exceptions. A symbol keeps the archive non-empty on every toolchain.
namespace a11::internal {

bool A11HeadersCompileWithoutExceptions() {
  return true;
}

}  // namespace a11::internal

#include "a11/io/atomic_file.h"
#include "a11/io/batch.h"
#include "a11/io/buffer.h"
#include "a11/io/bytes.h"
#include "a11/io/cache.h"
#include "a11/io/file.h"
#include "a11/io/native_transfer.h"
#include "a11/io/navigation.h"
#include "a11/io/record_buffer.h"
#include "a11/io/source.h"
#if !defined(A11_CANARY_IO_ONLY)
#include "a11/search/git_tree.h"
#include "a11/search/index.h"
#include "a11/search/index_budget.h"
#include "a11/search/indexing.h"
#include "a11/search/keys.h"
#include "a11/search/query.h"
#include "a11/search/scan.h"
#include "a11/search/tree.h"
#endif
#include "a11/concurrency/blocking_pool.h"
#include "a11/io/internal/native_path.h"
#include "a11/io/internal/windows_path.h"
#include "a11/io/shm/manager.h"

#if defined(A11_CANARY_SEARCH_ACTIONS)
#include "sdk/search/actions.h"
#include "sdk/search/log_tree.h"
#endif

// Instantiate byte-order operations in the no-exceptions header check.
template std::uint8_t a11::io::LoadBigEndian<std::uint8_t>(std::string_view);
template std::uint16_t a11::io::LoadBigEndian<std::uint16_t>(std::string_view);
template std::uint32_t a11::io::LoadBigEndian<std::uint32_t>(std::string_view);
template std::uint64_t a11::io::LoadBigEndian<std::uint64_t>(std::string_view);
template void a11::io::StoreBigEndian(std::span<char>, std::uint8_t);
template void a11::io::StoreBigEndian(std::span<char>, std::uint16_t);
template void a11::io::StoreBigEndian(std::span<char>, std::uint32_t);
template void a11::io::StoreBigEndian(std::span<char>, std::uint64_t);
