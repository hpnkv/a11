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

#include "a11/stores/sqlite_chunk_store.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/sql/sql.h"
#include "a11/sql/sqlite.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "a11/stores/internal/sqlite_database.h"
#include "a11/utf8.h"

namespace a11::stores {
namespace {

using internal::SqliteConnection;
using internal::SqliteDatabase;
using internal::SqliteNodeState;

/** What a fragment row's payload columns mean. */
enum StorageKind : int {
  /** Payload bytes are inline in the `data` column. */
  kStorageInline = 0,
  /** Payload lives in `blobs/<ref>`; `data` is NULL. */
  kStorageBlob = 1,
  /** The Chunk carries its own semantic node reference in `ref`. */
  kStorageChunkRef = 2,
  /** The fragment is a NodeRef; the `node_ref_*` columns are populated. */
  kStorageNodeRef = 3,
  /** ClearData() erased the payload but kept the slot. */
  kStorageTombstone = 4,
};

/** The `ref` LocalChunkStore and RedisChunkStore put on a cleared chunk. */
constexpr std::string_view kTombstoneReference = "__tombstone__";

constexpr std::uint32_t kMaxSeq = std::numeric_limits<std::uint32_t>::max();
constexpr std::int64_t kMaxSqliteInteger =
    std::numeric_limits<std::int64_t>::max();

/** Every fragment column, in the order the row decoder expects. */
constexpr a11::sql::FixedString kFragmentColumnsLiteral =
    "seq, arrival_order, tombstone, storage, timestamp, timestamp_explicit, "
    "mimetype, data, ref, metadata, node_ref_id, node_ref_offset, "
    "node_ref_length";

constexpr a11::sql::TrustedSql kFragmentColumns =
    a11::sql::TrustedSql::From<kFragmentColumnsLiteral>();

constexpr a11::sql::TrustedSql kSelectFragmentColumns =
    a11::sql::ConcatTrusted<"SELECT ", kFragmentColumnsLiteral>();

/**
 * Read the node row. A missing row is not an error: it means "no writes yet".
 */
absl::StatusOr<SqliteNodeState> LoadNodeState(SqliteConnection& connection,
                                              std::string_view node_id) {
  ABSL_ASSIGN_OR_RETURN(
      const a11::sql::Query query,
      a11::sql::Format(
          "SELECT owner_id, closed, status, final_seq, next_cursor, put_count, "
          "size, data_bytes, max_seq, revision, created_at, updated_at "
          "FROM nodes WHERE id = {}",
          node_id));

  SqliteNodeState state;
  ABSL_RETURN_IF_ERROR(connection.sql().QueryRows(
      query, [&state](const a11::sql::RowView& row) -> absl::Status {
        state.exists = true;
        ABSL_ASSIGN_OR_RETURN(std::optional<std::string> owner_id,
                              row.Get<std::optional<std::string>>(0));
        state.owner_id = std::move(owner_id).value_or(std::string{});
        ABSL_ASSIGN_OR_RETURN(const std::int64_t closed,
                              row.Get<std::int64_t>(1));
        state.closed = closed != 0;
        if (!row.IsNull(2)) {
          ABSL_ASSIGN_OR_RETURN(const a11::sql::BorrowedBlob packed,
                                row.Get<a11::sql::BorrowedBlob>(2));
          absl::StatusOr<absl::Status> unpacked =
              data::UnpackStatus(packed.as_string_view());
          if (!unpacked.ok()) {
            return absl::DataLossError(
                absl::StrCat("Chunk store terminal status is unreadable: ",
                             unpacked.status().message()));
          }
          state.status = *std::move(unpacked);
        } else if (state.closed) {
          state.status = absl::OkStatus();
        }
        ABSL_ASSIGN_OR_RETURN(state.final_seq,
                              row.Get<std::optional<std::uint32_t>>(3));
        ABSL_ASSIGN_OR_RETURN(state.next_cursor, row.Get<std::uint64_t>(4));
        ABSL_ASSIGN_OR_RETURN(state.put_count, row.Get<std::uint64_t>(5));
        ABSL_ASSIGN_OR_RETURN(state.size, row.Get<size_t>(6));
        ABSL_ASSIGN_OR_RETURN(state.data_bytes, row.Get<std::uint64_t>(7));
        ABSL_ASSIGN_OR_RETURN(state.max_seq,
                              row.Get<std::optional<std::uint32_t>>(8));
        ABSL_ASSIGN_OR_RETURN(state.revision, row.Get<std::uint64_t>(9));
        ABSL_ASSIGN_OR_RETURN(const a11::sql::UnixMicros created_at,
                              row.Get<a11::sql::UnixMicros>(10));
        ABSL_ASSIGN_OR_RETURN(const a11::sql::UnixMicros updated_at,
                              row.Get<a11::sql::UnixMicros>(11));
        state.created_at = created_at.value;
        state.updated_at = updated_at.value;
        return a11::sql::StopStreaming();
      }));
  return state;
}

/** The row shape produced by a `SELECT kFragmentColumns` query. */
struct FragmentRow {
  std::uint32_t seq = 0;
  std::uint64_t arrival_order = 0;
  bool tombstone = false;
  int storage = kStorageInline;
  std::optional<absl::Time> timestamp;
  std::string mimetype;
  std::string data;
  std::string ref;
  std::optional<std::string> metadata;
  std::optional<std::string> node_ref_id;
  std::uint32_t node_ref_offset = 0;
  std::optional<std::uint64_t> node_ref_length;
};

absl::StatusOr<FragmentRow> ReadFragmentRow(const a11::sql::RowView& view,
                                            size_t offset = 0) {
  FragmentRow row;
  ABSL_ASSIGN_OR_RETURN(row.seq, view.Get<std::uint32_t>(offset + 0));
  ABSL_ASSIGN_OR_RETURN(row.arrival_order,
                        view.Get<std::uint64_t>(offset + 1));
  ABSL_ASSIGN_OR_RETURN(const std::int64_t tombstone,
                        view.Get<std::int64_t>(offset + 2));
  row.tombstone = tombstone != 0;
  ABSL_ASSIGN_OR_RETURN(row.storage, view.Get<int>(offset + 3));
  // The timestamp column is always populated so it can be indexed; only report
  // it back when the source metadata actually carried one.
  ABSL_ASSIGN_OR_RETURN(const std::int64_t timestamp_explicit,
                        view.Get<std::int64_t>(offset + 5));
  if (timestamp_explicit != 0) {
    ABSL_ASSIGN_OR_RETURN(const a11::sql::UnixMicros timestamp,
                          view.Get<a11::sql::UnixMicros>(offset + 4));
    row.timestamp = timestamp.value;
  }
  ABSL_ASSIGN_OR_RETURN(std::optional<std::string> mimetype,
                        view.Get<std::optional<std::string>>(offset + 6));
  row.mimetype = std::move(mimetype).value_or(std::string{});
  if (!view.IsNull(offset + 7)) {
    ABSL_ASSIGN_OR_RETURN(const a11::sql::BorrowedBlob data_blob,
                          view.Get<a11::sql::BorrowedBlob>(offset + 7));
    const std::string_view sv = data_blob.as_string_view();
    row.data.assign(sv.data(), sv.size());
  }
  ABSL_ASSIGN_OR_RETURN(std::optional<std::string> ref,
                        view.Get<std::optional<std::string>>(offset + 8));
  row.ref = std::move(ref).value_or(std::string{});
  if (!view.IsNull(offset + 9)) {
    ABSL_ASSIGN_OR_RETURN(const a11::sql::BorrowedBlob meta_blob,
                          view.Get<a11::sql::BorrowedBlob>(offset + 9));
    const std::string_view sv = meta_blob.as_string_view();
    row.metadata.emplace(sv.data(), sv.size());
  }
  if (!view.IsNull(offset + 10)) {
    ABSL_ASSIGN_OR_RETURN(row.node_ref_id, view.Get<std::string>(offset + 10));
    ABSL_ASSIGN_OR_RETURN(row.node_ref_offset,
                          view.Get<std::uint32_t>(offset + 11));
    ABSL_ASSIGN_OR_RETURN(row.node_ref_length,
                          view.Get<std::optional<std::uint64_t>>(offset + 12));
  }
  return row;
}

/** Rebuilds a fragment using the current final sequence for `continued`. */
absl::StatusOr<data::NodeFragment> DecodeFragment(
    const SqliteDatabase& database, std::string_view node_id, FragmentRow row,
    const std::optional<std::uint32_t>& final_seq) {
  data::NodeFragment fragment;
  fragment.id = std::string(node_id);
  fragment.seq = row.seq;
  fragment.continued = !final_seq.has_value() || row.seq < *final_seq;

  if (row.storage == kStorageNodeRef) {
    if (!row.data.empty()) {
      ABSL_ASSIGN_OR_RETURN(fragment.data,
                            data::NodeRef::FromMsgpack(row.data));
      return fragment;
    }
    if (!row.node_ref_id.has_value()) {
      return absl::DataLossError(absl::StrCat(
          "Fragment ", row.seq, " claims to be a node reference but has none"));
    }
    fragment.data = data::NodeRef{
        .id = std::move(*row.node_ref_id),
        .offset = row.node_ref_offset,
        .length = row.node_ref_length,
    };
    return fragment;
  }

  data::Chunk chunk;
  if (row.metadata.has_value()) {
    ABSL_ASSIGN_OR_RETURN(chunk.metadata,
                          data::ChunkMetadata::FromMsgpack(*row.metadata));
  }
  switch (row.storage) {
    case kStorageInline:
      chunk.data = std::move(row.data);
      break;
    case kStorageBlob: {
      ABSL_ASSIGN_OR_RETURN(chunk.data, database.ReadBlob(row.ref));
      break;
    }
    case kStorageChunkRef:
      chunk.ref = std::move(row.ref);
      break;
    case kStorageTombstone:
      chunk.ref = std::string(kTombstoneReference);
      break;
    default:
      return absl::DataLossError(absl::StrCat(
          "Fragment ", row.seq, " has unknown storage kind ", row.storage));
  }
  fragment.data = std::move(chunk);
  return fragment;
}

/**
 * Everything needed to insert one fragment, resolved before the transaction.
 */
struct EncodedFragment {
  std::uint32_t seq = 0;
  std::uint64_t arrival_order = 0;
  bool final_marker = false;
  int storage = kStorageInline;
  std::int64_t timestamp_micros = 0;
  bool timestamp_explicit = false;
  std::optional<std::string> mimetype;
  std::shared_ptr<const std::string> data;
  std::string ref;
  std::optional<std::string> metadata;
  std::optional<std::string> node_ref_id;
  std::uint32_t node_ref_offset = 0;
  std::optional<std::uint64_t> node_ref_length;
  /** Set when this row owns a blob file, so a failed batch can unlink it. */
  std::string owned_blob;
  std::uint64_t payload_bytes = 0;
};

/** Encodes fragment columns and writes large blobs before the row transaction.
 * The caller removes `owned_blob` if the batch fails. */
absl::StatusOr<EncodedFragment> EncodeFragment(
    const SqliteDatabase& database, const data::NodeFragment& fragment,
    size_t inline_threshold, absl::Time now) {
  EncodedFragment encoded;
  encoded.final_marker = !fragment.continued;
  encoded.timestamp_micros = absl::ToUnixMicros(now);

  if (const auto* node_ref = std::get_if<data::NodeRef>(&fragment.data)) {
    // Keep the full reference in the payload; separate columns index referrers.
    ABSL_ASSIGN_OR_RETURN(std::string packed, node_ref->ToMsgpack());
    encoded.data = std::make_shared<const std::string>(std::move(packed));
    encoded.storage = kStorageNodeRef;
    encoded.node_ref_id = node_ref->id;
    encoded.node_ref_offset = node_ref->offset;
    encoded.node_ref_length = node_ref->length;
    return encoded;
  }

  const auto& chunk = std::get<data::Chunk>(fragment.data);
  if (chunk.metadata.has_value()) {
    ABSL_ASSIGN_OR_RETURN(std::string packed, chunk.metadata->ToMsgpack());
    encoded.metadata = std::move(packed);
    encoded.mimetype = chunk.metadata->mimetype;
    if (chunk.metadata->timestamp.has_value()) {
      encoded.timestamp_micros = absl::ToUnixMicros(*chunk.metadata->timestamp);
      encoded.timestamp_explicit = true;
    }
  }

  encoded.payload_bytes = chunk.data.size();
  if (chunk.ref == kTombstoneReference) {
    // A caller may replay a fragment that was already tombstoned elsewhere.
    encoded.storage = kStorageTombstone;
  } else if (!chunk.ref.empty()) {
    encoded.storage = kStorageChunkRef;
    encoded.ref = chunk.ref;
  } else if (chunk.data.size() > inline_threshold) {
    ABSL_ASSIGN_OR_RETURN(std::string name, database.WriteBlob(chunk.data));
    encoded.storage = kStorageBlob;
    encoded.ref = name;
    encoded.owned_blob = name;
  } else {
    encoded.storage = kStorageInline;
    encoded.data = std::make_shared<const std::string>(chunk.data);
  }
  return encoded;
}

absl::StatusOr<std::unique_ptr<a11::sql::PreparedStatement>>
PrepareInsertFragment(SqliteConnection& connection) {
  ABSL_ASSIGN_OR_RETURN(
      const a11::sql::Query tmpl,
      a11::sql::Format(
          "INSERT INTO fragments (node_id, seq, arrival_order, final_marker, "
          "tombstone, storage, created_at, timestamp, timestamp_explicit, "
          "mimetype, data, ref, metadata, node_ref_id, node_ref_offset, "
          "node_ref_length) VALUES ({}, {}, {}, {}, 0, {}, {}, {}, {}, {}, "
          "{}, {}, {}, {}, {}, {})",
          std::string_view{}, std::int64_t{0}, std::int64_t{0}, std::int64_t{0},
          std::int64_t{0}, std::int64_t{0}, std::int64_t{0}, std::int64_t{0},
          std::nullopt, std::nullopt, std::string_view{}, std::nullopt,
          std::nullopt, std::nullopt, std::nullopt));
  return connection.sql().Prepare(tmpl);
}

absl::Status InsertFragment(a11::sql::PreparedStatement& statement,
                            std::string_view node_id,
                            const EncodedFragment& encoded, absl::Time now) {
  a11::sql::SqlValue data_value = a11::sql::SqlValue::Null();
  if (encoded.storage == kStorageInline || encoded.storage == kStorageNodeRef) {
    data_value = encoded.data != nullptr
                     ? a11::sql::SqlValue::SharedBlob(encoded.data)
                     : a11::sql::SqlValue::Blob(std::string{});
  }
  a11::sql::SqlValue node_ref_length_value = a11::sql::SqlValue::Null();
  if (encoded.node_ref_id.has_value() && encoded.node_ref_length.has_value()) {
    if (*encoded.node_ref_length >
        static_cast<std::uint64_t>(kMaxSqliteInteger)) {
      return absl::OutOfRangeError(
          "Node reference length exceeds SQLite integer range");
    }
    node_ref_length_value = a11::sql::SqlValue::Int64(
        static_cast<std::int64_t>(*encoded.node_ref_length));
  }

  const std::array<a11::sql::SqlValue, 15> params = {
      a11::sql::SqlValue::Text(std::string(node_id)),
      a11::sql::SqlValue::Int64(static_cast<std::int64_t>(encoded.seq)),
      a11::sql::SqlValue::Int64(
          static_cast<std::int64_t>(encoded.arrival_order)),
      a11::sql::SqlValue::Int64(encoded.final_marker ? 1 : 0),
      a11::sql::SqlValue::Int64(encoded.storage),
      a11::sql::SqlValue::TimestampMicros(absl::ToUnixMicros(now)),
      a11::sql::SqlValue::TimestampMicros(encoded.timestamp_micros),
      a11::sql::SqlValue::Int64(encoded.timestamp_explicit ? 1 : 0),
      encoded.mimetype.has_value() ? a11::sql::SqlValue::Text(*encoded.mimetype)
                                   : a11::sql::SqlValue::Null(),
      std::move(data_value),
      a11::sql::SqlValue::Text(encoded.ref),
      encoded.metadata.has_value() ? a11::sql::SqlValue::Blob(*encoded.metadata)
                                   : a11::sql::SqlValue::Null(),
      encoded.node_ref_id.has_value()
          ? a11::sql::SqlValue::Text(*encoded.node_ref_id)
          : a11::sql::SqlValue::Null(),
      encoded.node_ref_id.has_value()
          ? a11::sql::SqlValue::Int64(
                static_cast<std::int64_t>(encoded.node_ref_offset))
          : a11::sql::SqlValue::Null(),
      std::move(node_ref_length_value),
  };
  return statement.Execute(params).status();
}

/** Create the node row on first write, or refresh `updated_at`. */
absl::Status EnsureNodeRow(SqliteConnection& connection,
                           std::string_view node_id, std::string_view owner_id,
                           absl::Time now) {
  const std::optional<std::string_view> owner =
      owner_id.empty() ? std::nullopt
                       : std::optional<std::string_view>(owner_id);
  const a11::sql::UnixMicros now_micros(now);
  ABSL_ASSIGN_OR_RETURN(
      const a11::sql::Query query,
      a11::sql::Format(
          "INSERT INTO nodes (id, owner_id, created_at, updated_at) "
          "VALUES ({}, {}, {}, {}) "
          "ON CONFLICT(id) DO UPDATE SET updated_at = excluded.updated_at",
          node_id, owner, now_micros, now_micros));
  return connection.sql().Execute(query).status();
}

absl::StatusOr<std::unique_ptr<a11::sql::PreparedStatement>>
PrepareFragmentExists(SqliteConnection& connection) {
  ABSL_ASSIGN_OR_RETURN(
      const a11::sql::Query tmpl,
      a11::sql::Format(
          "SELECT 1 FROM fragments WHERE node_id = {} AND seq = {}",
          std::string_view{}, std::int64_t{0}));
  return connection.sql().Prepare(tmpl);
}

/** True when the node already holds a fragment at @p seq. */
absl::StatusOr<bool> FragmentExists(a11::sql::PreparedStatement& statement,
                                    std::string_view node_id,
                                    std::uint32_t seq) {
  bool exists = false;
  const std::array<a11::sql::SqlValue, 2> params = {
      a11::sql::SqlValue::Text(std::string(node_id)),
      a11::sql::SqlValue::Int64(static_cast<std::int64_t>(seq)),
  };
  ABSL_RETURN_IF_ERROR(statement.QueryRows(
      params, [&exists](const a11::sql::RowView&) -> absl::Status {
        exists = true;
        return a11::sql::StopStreaming();
      }));
  return exists;
}

std::string HomeDirectory() {
  if (const auto home = internal::EnvironmentValue("HOME");
      home.has_value() && !home->empty()) {
    return *home;
  }
#if defined(_WIN32)
  if (const auto home = internal::EnvironmentValue("USERPROFILE");
      home.has_value() && !home->empty()) {
    return *home;
  }
#endif
  return ".";
}

}  // namespace

// -------------------------------------------------------------------------
// Options

absl::Status SQLiteChunkStoreOptions::Validate() const {
  if (inline_data_threshold > static_cast<size_t>(kMaxSqliteInteger)) {
    return absl::InvalidArgumentError(
        "SQLite chunk-store inline_data_threshold is implausibly large");
  }
  if (!owner_id.empty()) {
    ABSL_RETURN_IF_ERROR(data::ValidateName(owner_id));
  }
  if (cross_process_poll_interval < absl::ZeroDuration()) {
    return absl::InvalidArgumentError(
        "SQLite chunk-store cross_process_poll_interval must not be negative");
  }
  if (blob_grace_period < absl::ZeroDuration()) {
    return absl::InvalidArgumentError(
        "SQLite chunk-store blob_grace_period must not be negative");
  }
  return absl::OkStatus();
}

absl::StatusOr<SQLiteChunkStoreOptions>
SQLiteChunkStoreOptions::FromEnvironment() {
  SQLiteChunkStoreOptions options;
  if (const std::optional<std::string> value = internal::EnvironmentValue(
          "A11_SQLITE_CHUNK_STORE_INLINE_DATA_THRESHOLD_BYTES");
      value.has_value()) {
    ABSL_ASSIGN_OR_RETURN(
        options.inline_data_threshold,
        internal::ParseEnvironmentSize(
            *value, "A11_SQLITE_CHUNK_STORE_INLINE_DATA_THRESHOLD_BYTES"));
  }
  if (const std::optional<std::string> value =
          internal::EnvironmentValue("A11_SQLITE_CHUNK_STORE_OWNER_ID");
      value.has_value()) {
    options.owner_id = *value;
  }
  if (const std::optional<std::string> value = internal::EnvironmentValue(
          "A11_SQLITE_CHUNK_STORE_CROSS_PROCESS_POLL_MS");
      value.has_value()) {
    ABSL_ASSIGN_OR_RETURN(
        options.cross_process_poll_interval,
        internal::ParseEnvironmentMilliseconds(
            *value, "A11_SQLITE_CHUNK_STORE_CROSS_PROCESS_POLL_MS"));
  }
  if (const std::optional<std::string> value =
          internal::EnvironmentValue("A11_SQLITE_CHUNK_STORE_BLOB_GRACE_MS");
      value.has_value()) {
    ABSL_ASSIGN_OR_RETURN(options.blob_grace_period,
                          internal::ParseEnvironmentMilliseconds(
                              *value, "A11_SQLITE_CHUNK_STORE_BLOB_GRACE_MS"));
  }
  if (const std::optional<std::string> value =
          internal::EnvironmentValue("A11_SQLITE_CHUNK_STORE_SYNCHRONOUS");
      value.has_value()) {
    if (*value == "off" || *value == "OFF") {
      options.synchronous = internal::SqliteSynchronous::kOff;
    } else if (*value == "normal" || *value == "NORMAL") {
      options.synchronous = internal::SqliteSynchronous::kNormal;
    } else if (*value == "full" || *value == "FULL") {
      options.synchronous = internal::SqliteSynchronous::kFull;
    } else {
      return absl::InvalidArgumentError(
          "A11_SQLITE_CHUNK_STORE_SYNCHRONOUS must be off, normal, or full");
    }
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  return options;
}

// -------------------------------------------------------------------------
// Factory

std::string SQLiteChunkStoreFactory::DefaultRoot() {
  if (const std::optional<std::string> configured =
          internal::EnvironmentValue("A11_SQLITE_CHUNK_STORE_ROOT");
      configured.has_value() && !configured->empty()) {
    return *configured;
  }
  if (const std::optional<std::string> cache =
          internal::EnvironmentValue("XDG_CACHE_HOME");
      cache.has_value() && !cache->empty()) {
    const auto path =
        (std::filesystem::u8path(*cache) / "a11" / "chunks").u8string();
    return {path.begin(), path.end()};
  }
  const auto path =
      (std::filesystem::u8path(HomeDirectory()) / ".cache" / "a11" / "chunks")
          .u8string();
  return {path.begin(), path.end()};
}

namespace {

absl::StatusOr<std::shared_ptr<SqliteDatabase>> OpenSqliteDatabase(
    const std::string& root, const SQLiteChunkStoreOptions& options) {
  if (root.empty()) {
    return absl::InvalidArgumentError(
        "SQLite chunk-store root must not be empty");
  }
#if defined(_WIN32)
  if (!utf8::IsValid(root) || root.find('\0') != std::string::npos) {
    return absl::InvalidArgumentError(
        "SQLite chunk-store root must be valid UTF-8");
  }
#endif
  ABSL_RETURN_IF_ERROR(options.Validate());
  internal::SqliteDatabaseOptions database_options{
      .synchronous = options.synchronous,
      .cross_process_poll_interval = options.cross_process_poll_interval,
      .blob_grace_period = options.blob_grace_period,
  };
  return SqliteDatabase::Open(std::filesystem::u8path(root), database_options);
}

}  // namespace

SQLiteChunkStoreFactory::SQLiteChunkStoreFactory()
    : init_root_(DefaultRoot()), load_env_options_(true) {}

SQLiteChunkStoreFactory::SQLiteChunkStoreFactory(std::string root)
    : init_root_(std::move(root)), load_env_options_(true) {}

SQLiteChunkStoreFactory::SQLiteChunkStoreFactory(
    std::string root, SQLiteChunkStoreOptions options)
    : options_(std::move(options)), init_root_(std::move(root)) {}

absl::Status SQLiteChunkStoreFactory::Initialize() {
  if (load_env_options_) {
    ABSL_ASSIGN_OR_RETURN(options_, SQLiteChunkStoreOptions::FromEnvironment());
  }
  ABSL_ASSIGN_OR_RETURN(database_, OpenSqliteDatabase(init_root_, options_));
  init_root_.clear();
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<SQLiteChunkStoreFactory>>
SQLiteChunkStoreFactory::CreateShared(const std::string& root,
                                      SQLiteChunkStoreOptions options) {
  return a11::Factory<SQLiteChunkStoreFactory>::CreateShared(
      root, std::move(options));
}

absl::StatusOr<std::shared_ptr<SQLiteChunkStoreFactory>>
SQLiteChunkStoreFactory::CreateShared(const std::string& root) {
  return a11::Factory<SQLiteChunkStoreFactory>::CreateShared(root);
}

absl::StatusOr<std::shared_ptr<SQLiteChunkStoreFactory>>
SQLiteChunkStoreFactory::CreateShared() {
  return a11::Factory<SQLiteChunkStoreFactory>::CreateShared();
}

absl::StatusOr<std::shared_ptr<SQLiteChunkStore>> SQLiteChunkStoreFactory::Open(
    std::string node_id) {
  return SQLiteChunkStore::CreateShared(std::move(node_id), database_,
                                        options_);
}

std::string SQLiteChunkStoreFactory::root() const {
  return database_->root().string();
}

a11::Future<size_t> SQLiteChunkStoreFactory::SweepOrphanBlobs() {
  std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<size_t>(
      [database = std::move(database)]() -> absl::StatusOr<size_t> {
        return database->SweepOrphanBlobs();
      });
}

// -------------------------------------------------------------------------
// Construction

SQLiteChunkStore::SQLiteChunkStore(std::string node_id)
    : SQLiteChunkStore(std::move(node_id),
                       SQLiteChunkStoreFactory::DefaultRoot()) {}

SQLiteChunkStore::SQLiteChunkStore(std::string node_id, std::string root)
    : node_id_(std::move(node_id)),
      init_root_(std::move(root)),
      load_env_options_(true) {}

SQLiteChunkStore::SQLiteChunkStore(std::string node_id, std::string root,
                                   SQLiteChunkStoreOptions options)
    : node_id_(std::move(node_id)),
      options_(std::move(options)),
      init_root_(std::move(root)) {}

absl::Status SQLiteChunkStore::Initialize() {
  if (init_root_.has_value()) {
    if (load_env_options_) {
      ABSL_ASSIGN_OR_RETURN(options_,
                            SQLiteChunkStoreOptions::FromEnvironment());
    }
    ABSL_ASSIGN_OR_RETURN(database_, OpenSqliteDatabase(*init_root_, options_));
    init_root_.reset();
  } else if (database_ == nullptr) {
    return absl::InvalidArgumentError("SQLite database must not be null");
  }
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id_));
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<SQLiteChunkStore>>
SQLiteChunkStore::CreateShared(std::string node_id, const std::string& root,
                               SQLiteChunkStoreOptions options) {
  return a11::Factory<SQLiteChunkStore>::CreateShared(std::move(node_id), root,
                                                      std::move(options));
}

absl::StatusOr<std::shared_ptr<SQLiteChunkStore>>
SQLiteChunkStore::CreateShared(std::string node_id, std::string root) {
  return a11::Factory<SQLiteChunkStore>::CreateShared(std::move(node_id),
                                                      std::move(root));
}

absl::StatusOr<std::shared_ptr<SQLiteChunkStore>>
SQLiteChunkStore::CreateShared(std::string node_id) {
  return a11::Factory<SQLiteChunkStore>::CreateShared(std::move(node_id));
}

absl::StatusOr<std::string> SQLiteChunkStore::GetId() const {
  return node_id_;
}

std::string SQLiteChunkStore::root() const {
  return database_->root().string();
}

// -------------------------------------------------------------------------
// Reads

a11::Future<data::NodeFragment> SQLiteChunkStore::Get(std::uint32_t seq,
                                                      absl::Time deadline) {
  return Read(ReadKind::kSequence, seq, deadline);
}

a11::Future<data::NodeFragment> SQLiteChunkStore::GetByArrivalOrder(
    std::uint64_t arrival_order, absl::Time deadline) {
  return Read(ReadKind::kArrivalOrder, arrival_order, deadline);
}

a11::Future<data::NodeFragment> SQLiteChunkStore::Read(ReadKind kind,
                                                       std::uint64_t value,
                                                       absl::Time deadline) {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<data::NodeFragment>(
      [node_id, database, kind, value,
       deadline]() -> absl::StatusOr<data::NodeFragment> {
        while (true) {
          // Snapshot the generation *before* the read, and retake it on every
          // pass. A generation read after the query could miss an intervening
          // commit.
          const std::uint64_t generation = database->WatchNode(node_id);

          std::optional<absl::StatusOr<data::NodeFragment>> outcome;
          ABSL_RETURN_IF_ERROR(database->RunRead(
              [&](SqliteConnection& connection) -> absl::Status {
                ABSL_ASSIGN_OR_RETURN(const SqliteNodeState state,
                                      LoadNodeState(connection, node_id));

                std::optional<FragmentRow> row;
                if (value <= static_cast<std::uint64_t>(kMaxSqliteInteger)) {
                  absl::StatusOr<a11::sql::Query> query =
                      kind == ReadKind::kSequence
                          ? a11::sql::Format(
                                "{:sql} FROM fragments WHERE node_id = {} "
                                "AND seq = {}",
                                kSelectFragmentColumns, node_id, value)
                          : a11::sql::Format(
                                "{:sql} FROM fragments WHERE node_id = {} "
                                "AND arrival_order = {}",
                                kSelectFragmentColumns, node_id, value);
                  ABSL_RETURN_IF_ERROR(query.status());
                  ABSL_RETURN_IF_ERROR(connection.sql().QueryRows(
                      *query,
                      [&row](const a11::sql::RowView& view) -> absl::Status {
                        ABSL_ASSIGN_OR_RETURN(row, ReadFragmentRow(view));
                        return a11::sql::StopStreaming();
                      }));
                }

                if (row.has_value()) {
                  outcome = DecodeFragment(*database, node_id, std::move(*row),
                                           state.final_seq);
                  return absl::OkStatus();
                }
                if (!state.closed) {
                  return absl::OkStatus();  // Keep waiting.
                }
                if (state.status.has_value() && !state.status->ok()) {
                  outcome = *state.status;
                  return absl::OkStatus();
                }
                outcome = absl::NotFoundError(
                    kind == ReadKind::kSequence
                        ? absl::StrCat("Chunk store closed without seq ", value)
                        : absl::StrCat(
                              "Chunk store closed without arrival order ",
                              value));
                return absl::OkStatus();
              }));

          if (outcome.has_value()) {
            return *std::move(outcome);
          }
          ABSL_RETURN_IF_ERROR(database->WaitForNodeChange(
              node_id, generation, deadline,
              "Chunk store fragment was not available before the deadline"));
        }
      });
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
SQLiteChunkStore::Next(absl::Time deadline, size_t limit) {
  if (limit == 0) {
    return a11::FailedFuture<std::vector<std::optional<data::NodeFragment>>>(
        absl::InvalidArgumentError("limit must be positive"));
  }
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<std::vector<std::optional<data::NodeFragment>>>(
      [node_id, database, deadline, limit]()
          -> absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> {
        std::vector<std::optional<data::NodeFragment>> fragments;
        // A batch may return `limit` fragments *and* a trailing end sentinel.
        fragments.reserve(limit + 1);

        while (true) {
          const std::uint64_t generation = database->WatchNode(node_id);

          bool done = false;
          std::optional<absl::Status> terminal;
          // Wait after committing the cursor to release SQLite's write lock.
          ABSL_RETURN_IF_ERROR(database->RunWrite(
              [&](SqliteConnection& connection)
                  -> absl::StatusOr<std::vector<std::string>> {
                ABSL_ASSIGN_OR_RETURN(SqliteNodeState state,
                                      LoadNodeState(connection, node_id));
                std::uint64_t cursor = state.next_cursor;
                const std::uint64_t started_at = cursor;

                ABSL_ASSIGN_OR_RETURN(
                    const a11::sql::Query select_tmpl,
                    a11::sql::Format(
                        "{:sql} FROM fragments WHERE node_id = {} AND seq = {}",
                        kSelectFragmentColumns, std::string_view{},
                        std::int64_t{0}));
                ABSL_ASSIGN_OR_RETURN(
                    std::unique_ptr<a11::sql::PreparedStatement> select_stmt,
                    connection.sql().Prepare(select_tmpl));

                while (true) {
                  if (cursor > kMaxSeq) {
                    fragments.emplace_back(std::nullopt);
                    done = true;
                    break;
                  }
                  const bool final_was_read =
                      state.final_seq.has_value() && cursor > *state.final_seq;
                  if (final_was_read) {
                    if (state.status.has_value() && !state.status->ok()) {
                      if (fragments.empty()) {
                        terminal = *state.status;
                      }
                    } else {
                      fragments.emplace_back(std::nullopt);
                    }
                    done = true;
                    break;
                  }

                  const auto expected = static_cast<std::uint32_t>(cursor);
                  std::optional<FragmentRow> row;
                  const std::array<a11::sql::SqlValue, 2> params = {
                      a11::sql::SqlValue::Text(node_id),
                      a11::sql::SqlValue::Int64(
                          static_cast<std::int64_t>(expected)),
                  };
                  ABSL_RETURN_IF_ERROR(select_stmt->QueryRows(
                      params,
                      [&row](const a11::sql::RowView& view) -> absl::Status {
                        ABSL_ASSIGN_OR_RETURN(row, ReadFragmentRow(view));
                        return a11::sql::StopStreaming();
                      }));
                  const bool present = row.has_value();

                  if (!present && state.closed) {
                    if (state.status.has_value() && !state.status->ok()) {
                      if (fragments.empty()) {
                        terminal = *state.status;
                      }
                    } else {
                      fragments.emplace_back(std::nullopt);
                    }
                    done = true;
                    break;
                  }
                  // Check end conditions first to retain a trailing sentinel.
                  if (fragments.size() == limit) {
                    done = true;
                    break;
                  }
                  if (!present) {
                    break;  // Gap in an open store: park and retry.
                  }

                  ABSL_ASSIGN_OR_RETURN(
                      data::NodeFragment fragment,
                      DecodeFragment(*database, node_id, std::move(*row),
                                     state.final_seq));
                  fragments.emplace_back(std::move(fragment));
                  ++cursor;
                }

                if (cursor != started_at) {
                  ABSL_ASSIGN_OR_RETURN(
                      const a11::sql::Query update,
                      a11::sql::Format(
                          "UPDATE nodes SET next_cursor = {}, updated_at = {} "
                          "WHERE id = {}",
                          cursor, a11::sql::UnixMicros(absl::Now()), node_id));
                  ABSL_RETURN_IF_ERROR(
                      connection.sql().Execute(update).status());
                }
                // Advancing the cursor publishes no new data, so nobody is
                // woken: an empty list means no notification.
                return std::vector<std::string>{};
              }));

          if (terminal.has_value()) {
            return *terminal;
          }
          if (done) {
            return fragments;
          }

          absl::Status wait = database->WaitForNodeChange(
              node_id, generation, deadline,
              "Expected seq was not available before the deadline");
          if (!wait.ok()) {
            // Data already collected outranks a deadline: returning a short
            // batch is more useful than discarding it.
            if (!fragments.empty()) {
              return fragments;
            }
            return wait;
          }
        }
      });
}

// -------------------------------------------------------------------------
// Writes

a11::Future<std::uint32_t> SQLiteChunkStore::Put(data::NodeFragment fragment) {
  return internal::PutOneViaPutMany(
      [this](std::vector<data::NodeFragment> batch) {
        return PutMany(std::move(batch));
      },
      std::move(fragment), "SQLiteChunkStore");
}

a11::Future<std::vector<std::uint32_t>> SQLiteChunkStore::PutMany(
    std::vector<data::NodeFragment> fragments) {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  const SQLiteChunkStoreOptions options = options_;
  return a11::Submit<std::vector<std::uint32_t>>(
      [node_id, database, options, fragments = std::move(fragments)]() mutable
          -> absl::StatusOr<std::vector<std::uint32_t>> {
        // Validation order is observable, because each rule reports a distinct
        // code. It mirrors LocalChunkStore exactly: per-fragment validity, then
        // the all-or-none sequence rule, and only then any state check.
        bool any_explicit = false;
        bool all_explicit = true;
        absl::flat_hash_set<std::uint32_t> explicit_sequences;
        for (const data::NodeFragment& fragment : fragments) {
          ABSL_RETURN_IF_ERROR(fragment.Validate());
          any_explicit = any_explicit || fragment.seq.has_value();
          all_explicit = all_explicit && fragment.seq.has_value();
          if (fragment.seq.has_value() &&
              !explicit_sequences.insert(*fragment.seq).second) {
            return absl::InvalidArgumentError(absl::StrCat(
                "Explicit seq ", *fragment.seq, " occurs more than once"));
          }
        }
        if (any_explicit != all_explicit) {
          return absl::InvalidArgumentError(
              "Sequence numbers must be set on every fragment or none");
        }

        // Payload encoding, including externalizing oversized chunks to blob
        // files, happens before the transaction opens.
        const absl::Time now = absl::Now();
        std::vector<EncodedFragment> encoded;
        std::vector<std::string> owned_blobs;
        encoded.reserve(fragments.size());
        absl::Status encode_status = absl::OkStatus();
        for (const data::NodeFragment& fragment : fragments) {
          absl::StatusOr<EncodedFragment> row = EncodeFragment(
              *database, fragment, options.inline_data_threshold, now);
          if (!row.ok()) {
            encode_status = row.status();
            break;
          }
          if (!row->owned_blob.empty()) {
            owned_blobs.push_back(row->owned_blob);
          }
          encoded.push_back(*std::move(row));
        }
        if (!encode_status.ok()) {
          for (const std::string& blob : owned_blobs) {
            database->RemoveBlob(blob);
          }
          return encode_status;
        }

        std::vector<std::uint32_t> assigned;

        absl::Status outcome =
            database->RunWrite([&](SqliteConnection& connection)
                                   -> absl::StatusOr<std::vector<std::string>> {
              // A busy-retry re-runs this body, so discard what the previous
              // attempt assigned. The encoded payloads above are reused.
              assigned.clear();

              ABSL_ASSIGN_OR_RETURN(SqliteNodeState state,
                                    LoadNodeState(connection, node_id));
              if (state.closed) {
                return absl::FailedPreconditionError(absl::StrCat(
                    "Chunk store ", node_id, " is closed for writes"));
              }
              // Checked after the closed test, so an empty batch against a
              // closed store still fails.
              if (fragments.empty()) {
                return std::vector<std::string>{};
              }

              ABSL_ASSIGN_OR_RETURN(
                  std::unique_ptr<a11::sql::PreparedStatement> exists_stmt,
                  PrepareFragmentExists(connection));

              assigned.reserve(fragments.size());
              if (all_explicit) {
                for (const data::NodeFragment& fragment : fragments) {
                  assigned.push_back(*fragment.seq);
                }
              } else {
                // The probe starts at put_count, not max_seq + 1, so a store
                // with explicit gaps keeps filling them in arrival order.
                std::uint64_t candidate = state.put_count;
                for (size_t index = 0; index < fragments.size(); ++index) {
                  while (candidate <= kMaxSeq) {
                    ABSL_ASSIGN_OR_RETURN(
                        const bool taken,
                        FragmentExists(*exists_stmt, node_id,
                                       static_cast<std::uint32_t>(candidate)));
                    if (!taken) {
                      break;
                    }
                    ++candidate;
                  }
                  if (candidate > kMaxSeq) {
                    return absl::ResourceExhaustedError(
                        "Maximum implicit sequence number exceeded");
                  }
                  assigned.push_back(static_cast<std::uint32_t>(candidate++));
                }
              }
              for (const std::uint32_t seq : assigned) {
                ABSL_ASSIGN_OR_RETURN(
                    const bool taken,
                    FragmentExists(*exists_stmt, node_id, seq));
                if (taken) {
                  return absl::AlreadyExistsError(absl::StrCat(
                      "A fragment with seq ", seq, " already exists"));
                }
              }

              std::optional<std::uint32_t> batch_final;
              bool saw_final = false;
              for (size_t index = 0; index < fragments.size(); ++index) {
                if (fragments[index].continued) {
                  if (saw_final && !all_explicit) {
                    return absl::InvalidArgumentError(
                        "The final implicit fragment must be last");
                  }
                  continue;
                }
                if (saw_final) {
                  return absl::InvalidArgumentError(
                      "More than one fragment in the batch is marked final");
                }
                saw_final = true;
                batch_final = assigned[index];
              }
              if (batch_final.has_value() && state.final_seq.has_value() &&
                  batch_final != state.final_seq) {
                return absl::FailedPreconditionError(
                    "The chunk store already has a different final sequence");
              }
              const std::optional<std::uint32_t> pending_final =
                  batch_final.has_value() ? batch_final : state.final_seq;
              if (pending_final.has_value()) {
                for (const std::uint32_t seq : assigned) {
                  if (seq > *pending_final) {
                    return absl::InvalidArgumentError(
                        "A fragment sequence exceeds the final sequence");
                  }
                }
                if (state.max_seq.has_value() &&
                    *state.max_seq > *pending_final) {
                  return absl::InvalidArgumentError(
                      "An existing fragment exceeds the proposed final "
                      "sequence");
                }
              }

              // Everything below mutates.
              std::uint64_t added_bytes = 0;
              for (size_t index = 0; index < encoded.size(); ++index) {
                encoded[index].seq = assigned[index];
                encoded[index].arrival_order = state.put_count + index;
                added_bytes += encoded[index].payload_bytes;
              }

              ABSL_RETURN_IF_ERROR(
                  EnsureNodeRow(connection, node_id, options.owner_id, now));
              ABSL_ASSIGN_OR_RETURN(
                  std::unique_ptr<a11::sql::PreparedStatement> insert_stmt,
                  PrepareInsertFragment(connection));
              for (const EncodedFragment& row : encoded) {
                ABSL_RETURN_IF_ERROR(
                    InsertFragment(*insert_stmt, node_id, row, now));
              }

              const std::uint32_t highest =
                  *std::max_element(assigned.begin(), assigned.end());
              const std::uint32_t new_max =
                  state.max_seq.has_value() ? std::max(*state.max_seq, highest)
                                            : highest;
              ABSL_ASSIGN_OR_RETURN(
                  const a11::sql::Query update,
                  a11::sql::Format(
                      "UPDATE nodes SET put_count = {}, size = {}, "
                      "data_bytes = {}, max_seq = {}, final_seq = {}, "
                      "revision = revision + 1, updated_at = {} WHERE id = {}",
                      state.put_count + fragments.size(),
                      state.size + fragments.size(),
                      state.data_bytes + added_bytes, new_max, pending_final,
                      a11::sql::UnixMicros(now), node_id));
              ABSL_RETURN_IF_ERROR(connection.sql().Execute(update).status());

              return std::vector<std::string>{node_id};
            });

        if (!outcome.ok()) {
          // Remove blobs whose rows did not commit.
          for (const std::string& blob : owned_blobs) {
            database->RemoveBlob(blob);
          }
          return outcome;
        }
        return assigned;
      });
}

a11::Future<data::NodeFragment> SQLiteChunkStore::ClearData(std::uint32_t seq) {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<
      data::NodeFragment>([node_id, database,
                           seq]() -> absl::StatusOr<data::NodeFragment> {
    std::optional<data::NodeFragment> original;
    std::string freed_blob;

    ABSL_RETURN_IF_ERROR(
        database->RunWrite([&](SqliteConnection& connection)
                               -> absl::StatusOr<std::vector<std::string>> {
          original.reset();
          freed_blob.clear();

          ABSL_ASSIGN_OR_RETURN(const SqliteNodeState state,
                                LoadNodeState(connection, node_id));
          ABSL_ASSIGN_OR_RETURN(
              const a11::sql::Query select_query,
              a11::sql::Format(
                  "{:sql} FROM fragments WHERE node_id = {} AND seq = {}",
                  kSelectFragmentColumns, node_id, seq));
          std::optional<FragmentRow> maybe_row;
          ABSL_RETURN_IF_ERROR(connection.sql().QueryRows(
              select_query,
              [&maybe_row](const a11::sql::RowView& view) -> absl::Status {
                ABSL_ASSIGN_OR_RETURN(maybe_row, ReadFragmentRow(view));
                return a11::sql::StopStreaming();
              }));
          if (!maybe_row.has_value()) {
            return absl::NotFoundError(
                absl::StrCat("No fragment with seq ", seq, " exists"));
          }
          FragmentRow row = *std::move(maybe_row);

          if (row.storage == kStorageNodeRef) {
            // A tombstone is Chunk-shaped in every backend, so handing one
            // back where a NodeRef was written would misinform the caller.
            return absl::UnimplementedError(absl::StrCat(
                "Cannot clear the payload of node-reference fragment ", seq));
          }
          if (row.storage == kStorageBlob) {
            freed_blob = row.ref;
          }
          ABSL_ASSIGN_OR_RETURN(
              data::NodeFragment decoded,
              DecodeFragment(*database, node_id, std::move(row),
                             state.final_seq));
          original = std::move(decoded);
          // The decoded chunk holds the payload wherever it lived, so this
          // is the right figure for both inline rows and blob files.
          std::uint64_t cleared_bytes = 0;
          if (const auto* chunk = std::get_if<data::Chunk>(&original->data)) {
            cleared_bytes = chunk->data.size();
          }

          ABSL_ASSIGN_OR_RETURN(
              const a11::sql::Query update_fragment,
              a11::sql::Format(
                  "UPDATE fragments SET data = NULL, ref = '', storage = {}, "
                  "tombstone = 1 WHERE node_id = {} AND seq = {}",
                  static_cast<int>(kStorageTombstone), node_id, seq));
          ABSL_RETURN_IF_ERROR(
              connection.sql().Execute(update_fragment).status());

          // The slot survives, so `size` is unchanged; only the cached byte
          // total shrinks.
          ABSL_ASSIGN_OR_RETURN(
              const a11::sql::Query node_update,
              a11::sql::Format(
                  "UPDATE nodes SET data_bytes = MAX(0, data_bytes - {}), "
                  "revision = revision + 1, updated_at = {} WHERE id = {}",
                  cleared_bytes, a11::sql::UnixMicros(absl::Now()), node_id));
          ABSL_RETURN_IF_ERROR(connection.sql().Execute(node_update).status());

          return std::vector<std::string>{node_id};
        }));

    // Unlink only after the commit: doing it first would lose the payload
    // if the transaction rolled back.
    if (!freed_blob.empty()) {
      database->RemoveBlob(freed_blob);
    }
    return *std::move(original);
  });
}

a11::Future<absl::Status> SQLiteChunkStore::CloseWritesWithStatus(
    absl::Status status, bool return_status_if_already_closed) {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  const std::string owner_id = options_.owner_id;
  return a11::Submit<absl::Status>([node_id, database, owner_id,
                                    status = std::move(status),
                                    return_status_if_already_closed]() mutable
                                       -> absl::StatusOr<absl::Status> {
    std::optional<absl::Status> published;
    std::optional<absl::Status> already_closed_with;

    const absl::Status outcome =
        database->RunWrite([&](SqliteConnection& connection)
                               -> absl::StatusOr<std::vector<std::string>> {
          published.reset();
          already_closed_with.reset();

          ABSL_ASSIGN_OR_RETURN(const SqliteNodeState state,
                                LoadNodeState(connection, node_id));
          if (state.closed) {
            already_closed_with = state.status.value_or(absl::OkStatus());
            return std::vector<std::string>{};
          }

          const absl::Time now = absl::Now();
          ABSL_RETURN_IF_ERROR(
              EnsureNodeRow(connection, node_id, owner_id, now));
          ABSL_ASSIGN_OR_RETURN(const std::string packed,
                                data::PackStatus(status));
          ABSL_ASSIGN_OR_RETURN(
              const a11::sql::Query update,
              a11::sql::Format(
                  "UPDATE nodes SET closed = 1, status = {}, "
                  "revision = revision + 1, updated_at = {} WHERE id = {}",
                  a11::sql::BlobView(packed), a11::sql::UnixMicros(now),
                  node_id));
          ABSL_RETURN_IF_ERROR(connection.sql().Execute(update).status());

          published = status;
          // Closing is what releases readers parked at a permanent gap.
          return std::vector<std::string>{node_id};
        });

    if (!outcome.ok()) {
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(outcome);
      return result;
    }
    if (already_closed_with.has_value()) {
      if (return_status_if_already_closed) {
        return absl::StatusOr<absl::Status>(std::in_place,
                                            *already_closed_with);
      }
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(absl::FailedPreconditionError(
          "Chunk store is already closed for writes"));
      return result;
    }
    return absl::StatusOr<absl::Status>(std::in_place, *std::move(published));
  });
}

// -------------------------------------------------------------------------
// Metadata

a11::Future<std::uint32_t> SQLiteChunkStore::GetSeqForArrivalOrder(
    std::uint64_t arrival_order) {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<std::uint32_t>(
      [node_id, database, arrival_order]() -> absl::StatusOr<std::uint32_t> {
        std::optional<std::uint32_t> seq;
        // Orders above INT64_MAX cannot be stored as SQLite integers.
        if (arrival_order <= static_cast<std::uint64_t>(kMaxSqliteInteger)) {
          ABSL_RETURN_IF_ERROR(database->RunRead(
              [&](SqliteConnection& connection) -> absl::Status {
                ABSL_ASSIGN_OR_RETURN(
                    const a11::sql::Query query,
                    a11::sql::Format(
                        "SELECT seq FROM fragments WHERE "
                        "node_id = {} AND arrival_order = {}",
                        node_id, arrival_order));
                return connection.sql().QueryRows(
                    query,
                    [&seq](const a11::sql::RowView& view) -> absl::Status {
                      ABSL_ASSIGN_OR_RETURN(seq, view.Get<std::uint32_t>(0));
                      return a11::sql::StopStreaming();
                    });
              }));
        }
        if (!seq.has_value()) {
          return absl::NotFoundError(
              absl::StrCat("No fragment has arrival order ", arrival_order));
        }
        return *seq;
      });
}

a11::Future<std::optional<std::uint32_t>> SQLiteChunkStore::GetFinalSeq() {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<std::optional<std::uint32_t>>(
      [node_id, database]() -> absl::StatusOr<std::optional<std::uint32_t>> {
        std::optional<std::uint32_t> final_seq;
        ABSL_RETURN_IF_ERROR(database->RunRead(
            [&](SqliteConnection& connection) -> absl::Status {
              ABSL_ASSIGN_OR_RETURN(const SqliteNodeState state,
                                    LoadNodeState(connection, node_id));
              final_seq = state.final_seq;
              return absl::OkStatus();
            }));
        return final_seq;
      });
}

a11::Future<size_t> SQLiteChunkStore::Size() {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<size_t>([node_id, database]() -> absl::StatusOr<size_t> {
    size_t size = 0;
    ABSL_RETURN_IF_ERROR(
        database->RunRead([&](SqliteConnection& connection) -> absl::Status {
          ABSL_ASSIGN_OR_RETURN(const SqliteNodeState state,
                                LoadNodeState(connection, node_id));
          size = state.size;
          return absl::OkStatus();
        }));
    return size;
  });
}

a11::Future<SQLiteChunkStoreMetadata> SQLiteChunkStore::GetMetadata() {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<SQLiteChunkStoreMetadata>(
      [node_id, database]() -> absl::StatusOr<SQLiteChunkStoreMetadata> {
        SQLiteChunkStoreMetadata metadata;
        metadata.id = node_id;
        ABSL_RETURN_IF_ERROR(database->RunRead(
            [&](SqliteConnection& connection) -> absl::Status {
              ABSL_ASSIGN_OR_RETURN(const SqliteNodeState state,
                                    LoadNodeState(connection, node_id));
              metadata.owner_id = state.owner_id;
              metadata.closed = state.closed;
              metadata.status = state.status;
              metadata.final_seq = state.final_seq;
              metadata.size = state.size;
              metadata.total_chunks_put = state.put_count;
              metadata.next_cursor = state.next_cursor;
              metadata.data_bytes = state.data_bytes;
              metadata.max_seq = state.max_seq;
              metadata.revision = state.revision;
              metadata.created_at = state.created_at;
              metadata.updated_at = state.updated_at;
              return absl::OkStatus();
            }));
        return metadata;
      });
}

a11::Future<std::optional<absl::Status>> SQLiteChunkStore::GetWriteStatus() {
  return a11::Then(GetMetadata(),
                   [](const absl::StatusOr<SQLiteChunkStoreMetadata>& metadata)
                       -> absl::StatusOr<std::optional<absl::Status>> {
                     if (!metadata.ok()) {
                       return metadata.status();
                     }
                     return metadata->status;
                   });
}

a11::Future<std::vector<data::NodeFragment>> SQLiteChunkStore::FindReferrers(
    size_t limit) {
  const std::string node_id = node_id_;
  const std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<std::vector<data::NodeFragment>>(
      [node_id, database,
       limit]() -> absl::StatusOr<std::vector<data::NodeFragment>> {
        std::vector<data::NodeFragment> referrers;
        ABSL_RETURN_IF_ERROR(database->RunRead([&](SqliteConnection& connection)
                                                   -> absl::Status {
          // Served by the partial index on node_ref_id, so the cost tracks
          // the number of referrers, not the size of the database.
          const std::int64_t clamped_limit =
              limit > static_cast<size_t>(kMaxSqliteInteger)
                  ? kMaxSqliteInteger
                  : static_cast<std::int64_t>(limit);
          ABSL_ASSIGN_OR_RETURN(
              const a11::sql::Query query,
              a11::sql::Format(
                  "SELECT node_id, {:sql} FROM fragments "
                  "WHERE node_ref_id = {} ORDER BY node_id, seq LIMIT {}",
                  kFragmentColumns, node_id, clamped_limit));
          std::vector<std::pair<std::string, FragmentRow>> rows;
          ABSL_RETURN_IF_ERROR(connection.sql().QueryRows(
              query, [&rows](const a11::sql::RowView& view) -> absl::Status {
                ABSL_ASSIGN_OR_RETURN(std::string referrer_id,
                                      view.Get<std::string>(0));
                ABSL_ASSIGN_OR_RETURN(FragmentRow row,
                                      ReadFragmentRow(view, /*offset=*/1));
                rows.emplace_back(std::move(referrer_id), std::move(row));
                return absl::OkStatus();
              }));
          referrers.reserve(rows.size());
          for (auto& [referrer_id, row] : rows) {
            ABSL_ASSIGN_OR_RETURN(const SqliteNodeState referrer_state,
                                  LoadNodeState(connection, referrer_id));
            ABSL_ASSIGN_OR_RETURN(
                data::NodeFragment fragment,
                DecodeFragment(*database, referrer_id, std::move(row),
                               referrer_state.final_seq));
            referrers.push_back(std::move(fragment));
          }
          return absl::OkStatus();
        }));
        return referrers;
      });
}

a11::Future<size_t> SQLiteChunkStore::SweepOrphanBlobs() {
  std::shared_ptr<SqliteDatabase> database = database_;
  return a11::Submit<size_t>(
      [database = std::move(database)]() -> absl::StatusOr<size_t> {
        return database->SweepOrphanBlobs();
      });
}

}  // namespace a11::stores
