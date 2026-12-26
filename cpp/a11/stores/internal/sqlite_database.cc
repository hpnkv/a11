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

#include "a11/stores/internal/sqlite_database.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <sqlite3.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "a11/concurrency/future.h"
#include "a11/io/file.h"
#include "a11/io/read_all.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::stores::internal {
namespace {

/**
 * Bumped whenever the on-disk layout changes in a way older binaries cannot
 * read. Stored in `PRAGMA user_version`.
 */
constexpr int kSchemaVersion = 1;

/** How long to keep retrying a transaction that keeps losing the write lock. */
constexpr absl::Duration kBusyRetryBudget = absl::Seconds(10);
/** Initial backoff between busy retries; doubles up to the cap below. */
constexpr absl::Duration kBusyRetryInitialBackoff = absl::Milliseconds(1);
constexpr absl::Duration kBusyRetryMaximumBackoff = absl::Milliseconds(50);

std::string PathUtf8(const std::filesystem::path& path) {
  const auto bytes = path.u8string();
  return {bytes.begin(), bytes.end()};
}

/** Translate a SQLite result code into the closest absl::Status. */
absl::Status SqliteStatus(sqlite3* handle, int code, std::string_view what) {
  if (code == SQLITE_OK || code == SQLITE_ROW || code == SQLITE_DONE) {
    return absl::OkStatus();
  }
  const char* detail =
      handle != nullptr ? sqlite3_errmsg(handle) : sqlite3_errstr(code);
  const std::string message =
      absl::StrCat(what, ": ", detail == nullptr ? "unknown error" : detail,
                   " (sqlite ", code, ")");
  switch (code & 0xff) {
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
      return absl::UnavailableError(message);
    case SQLITE_CONSTRAINT:
      return absl::AlreadyExistsError(message);
    case SQLITE_READONLY:
    case SQLITE_AUTH:
    case SQLITE_PERM:
      return absl::PermissionDeniedError(message);
    case SQLITE_NOTFOUND:
      return absl::NotFoundError(message);
    case SQLITE_FULL:
    case SQLITE_NOMEM:
      return absl::ResourceExhaustedError(message);
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB:
      return absl::DataLossError(message);
    case SQLITE_INTERRUPT:
      return absl::CancelledError(message);
    case SQLITE_MISUSE:
      return absl::InternalError(message);
    default:
      return absl::UnknownError(message);
  }
}

/** True when a failure means "someone else holds the write lock, try again". */
bool IsBusy(const absl::Status& status) {
  return absl::IsUnavailable(status);
}

/** SQLite's global init is explicit because SQLITE_OMIT_AUTOINIT is set. */
absl::Status EnsureSqliteInitialized() {
  static const absl::NoDestructor<absl::Status> once([] {
    const int code = sqlite3_initialize();
    return SqliteStatus(nullptr, code, "sqlite3_initialize");
  }());
  return *once;
}

/** fsync a directory so a rename into it survives a crash. */
#if !defined(_WIN32)
absl::Status SyncDirectory(const std::filesystem::path& directory) {
  const int fd = ::open(directory.c_str(), O_RDONLY);
  if (fd < 0) {
    return absl::InternalError(absl::StrCat("Cannot open blob directory ",
                                            PathUtf8(directory), ": ",
                                            std::strerror(errno)));
  }
  const int synced = ::fsync(fd);
  const int saved_errno = errno;
  ::close(fd);
  if (synced != 0) {
    return absl::InternalError(absl::StrCat("Cannot fsync blob directory ",
                                            PathUtf8(directory), ": ",
                                            std::strerror(saved_errno)));
  }
  return absl::OkStatus();
}
#endif

/** The process-wide table of open roots, so one root means one database. */
struct Registry {
  thread::Mutex mu;
  absl::flat_hash_map<std::string, std::weak_ptr<SqliteDatabase>> databases
      ABSL_GUARDED_BY(mu);
};

Registry& GetRegistry() {
  static absl::NoDestructor<Registry> registry;
  return *registry;
}

}  // namespace

// -------------------------------------------------------------------------
// SqliteConnection

SqliteConnection::SqliteConnection(std::filesystem::path file,
                                   SqliteSynchronous synchronous,
                                   bool read_only)
    : file_(std::move(file)),
      synchronous_(synchronous),
      read_only_(read_only) {}

absl::Status SqliteConnection::Initialize() {
  ABSL_RETURN_IF_ERROR(EnsureSqliteInitialized());
  // NOMUTEX: each connection is confined to one thread, so SQLite's own
  // serialization would be pure overhead.
  int flags = SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_URI;
  flags |= read_only_ ? SQLITE_OPEN_READONLY
                      : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  const std::string encoded_file = PathUtf8(file_);
  const int code =
      sqlite3_open_v2(encoded_file.c_str(), &handle_, flags, nullptr);
  if (code != SQLITE_OK) {
    return SqliteStatus(handle_, code,
                        absl::StrCat("Cannot open ", PathUtf8(file_)));
  }

  // No sqlite3_busy_timeout: it sleeps the calling thread inside sqlite3_step.
  // Contention is retried at the C++ level instead, where the backoff is
  // visible and bounded.
  ABSL_RETURN_IF_ERROR(Execute("PRAGMA busy_timeout=0"));
  ABSL_RETURN_IF_ERROR(Execute("PRAGMA journal_mode=WAL"));
  ABSL_RETURN_IF_ERROR(Execute("PRAGMA foreign_keys=ON"));
  switch (synchronous_) {
    case SqliteSynchronous::kOff:
      ABSL_RETURN_IF_ERROR(Execute("PRAGMA synchronous=OFF"));
      break;
    case SqliteSynchronous::kNormal:
      ABSL_RETURN_IF_ERROR(Execute("PRAGMA synchronous=NORMAL"));
      break;
    case SqliteSynchronous::kFull:
      ABSL_RETURN_IF_ERROR(Execute("PRAGMA synchronous=FULL"));
      break;
  }
  return absl::OkStatus();
}

SqliteConnection::~SqliteConnection() {
  for (auto& [sql, statement] : statements_) {
    sqlite3_finalize(statement);
  }
  statements_.clear();
  if (handle_ != nullptr) {
    sqlite3_close_v2(handle_);
    handle_ = nullptr;
  }
}

absl::StatusOr<sqlite3_stmt*> SqliteConnection::Prepare(std::string_view sql) {
  const auto found = statements_.find(sql);
  if (found != statements_.end()) {
    sqlite3_reset(found->second);
    sqlite3_clear_bindings(found->second);
    return found->second;
  }
  sqlite3_stmt* statement = nullptr;
  const int code =
      sqlite3_prepare_v3(handle_, sql.data(), static_cast<int>(sql.size()),
                         SQLITE_PREPARE_PERSISTENT, &statement, nullptr);
  if (code != SQLITE_OK) {
    return SqliteStatus(handle_, code, absl::StrCat("Cannot prepare: ", sql));
  }
  statements_.emplace(std::string(sql), statement);
  return statement;
}

absl::Status SqliteConnection::Execute(std::string_view sql) {
  char* error = nullptr;
  const int code =
      sqlite3_exec(handle_, std::string(sql).c_str(), nullptr, nullptr, &error);
  if (code != SQLITE_OK) {
    const std::string detail = error != nullptr ? error : "unknown error";
    sqlite3_free(error);
    return SqliteStatus(handle_, code,
                        absl::StrCat("Cannot execute '", sql, "': ", detail));
  }
  return absl::OkStatus();
}

void SqliteConnection::ResetAll() {
  for (auto& [sql, statement] : statements_) {
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
  }
}

// -------------------------------------------------------------------------
// Hooks

/**
 * State the SQLite change hooks write to.
 *
 * The hooks run in a C frame compiled without unwind tables, so nothing that
 * allocates or can throw is permitted inside them. They therefore touch only
 * preallocated scalars. Their job is to be the authoritative answer to "did
 * this transaction commit or roll back"; the *identity* of the affected nodes
 * comes from the write path, which issued the statements and already knows.
 */
struct SqliteHookState {
  /** Set by the commit hook, which fires as the transaction is committing. */
  std::atomic<bool> committed{false};
  /** Set by the rollback hook, including on implicit rollbacks. */
  std::atomic<bool> rolled_back{false};
  /** Rows the update hook saw change; a cheap sanity signal, not a set. */
  std::atomic<std::uint64_t> row_changes{0};

  void BeginTransaction() {
    committed.store(false, std::memory_order_release);
    rolled_back.store(false, std::memory_order_release);
    row_changes.store(0, std::memory_order_release);
  }
};

namespace {

extern "C" int SqliteCommitHook(void* context) {
  auto* hooks = static_cast<SqliteHookState*>(context);
  hooks->committed.store(true, std::memory_order_release);
  // Returning non-zero here would turn this commit into a rollback.
  return 0;
}

extern "C" void SqliteRollbackHook(void* context) {
  auto* hooks = static_cast<SqliteHookState*>(context);
  hooks->rolled_back.store(true, std::memory_order_release);
}

extern "C" void SqliteUpdateHook(void* context, int /*operation*/,
                                 const char* /*database*/,
                                 const char* /*table*/,
                                 sqlite3_int64 /*rowid*/) {
  auto* hooks = static_cast<SqliteHookState*>(context);
  hooks->row_changes.fetch_add(1, std::memory_order_acq_rel);
}

}  // namespace

// -------------------------------------------------------------------------
// Workers

/**
 * The dedicated OS threads that own the SQLite connections.
 *
 * One writer thread with the single write connection, plus N reader threads
 * each owning their own read connection. Because a connection belongs to
 * exactly one thread, none of them needs a lock. Task queues use `std::mutex`
 * and `std::condition_variable` because these threads never run fibers.
 */
class SqliteDatabase::Workers {
 public:
  using Task = absl::AnyInvocable<void(SqliteConnection&) &&>;

  Workers() = default;
  Workers(const Workers&) = delete;
  Workers& operator=(const Workers&) = delete;

  ~Workers() { Shutdown(); }

  /** Take ownership of the connections and start the threads. */
  void Start(std::unique_ptr<SqliteConnection> write_connection,
             std::vector<std::unique_ptr<SqliteConnection>> read_connections) {
    writer_thread_ =
        std::thread([this, connection = std::move(write_connection)]() {
          Loop(write_queue_, *connection);
        });
    for (auto& connection : read_connections) {
      reader_threads_.emplace_back(
          [this, owned = std::move(connection)]() mutable {
            Loop(read_queue_, *owned);
          });
    }
  }

  /** Enqueue writer work; returns false once the pool is shutting down. */
  bool SubmitWrite(Task task) { return Submit(write_queue_, std::move(task)); }

  /** Enqueue reader work; returns false once the pool is shutting down. */
  bool SubmitRead(Task task) { return Submit(read_queue_, std::move(task)); }

  /** Stop accepting work and join every thread. */
  void Shutdown() {
    write_queue_.Close();
    read_queue_.Close();
    if (writer_thread_.joinable()) {
      writer_thread_.join();
    }
    for (std::thread& reader : reader_threads_) {
      if (reader.joinable()) {
        reader.join();
      }
    }
    reader_threads_.clear();
  }

 private:
  struct Queue {
    std::mutex mu;
    std::condition_variable available;
    std::deque<Task> tasks;
    bool closed = false;

    void Close() {
      {
        const std::lock_guard<std::mutex> lock(mu);
        closed = true;
      }
      available.notify_all();
    }
  };

  static bool Submit(Queue& queue, Task task) {
    {
      const std::lock_guard<std::mutex> lock(queue.mu);
      if (queue.closed) {
        return false;
      }
      queue.tasks.push_back(std::move(task));
    }
    queue.available.notify_one();
    return true;
  }

  static void Loop(Queue& queue, SqliteConnection& connection) {
    while (true) {
      Task task;
      {
        std::unique_lock<std::mutex> lock(queue.mu);
        queue.available.wait(
            lock, [&queue] { return queue.closed || !queue.tasks.empty(); });
        if (queue.tasks.empty()) {
          return;  // Closed and drained.
        }
        task = std::move(queue.tasks.front());
        queue.tasks.pop_front();
      }
      std::move(task)(connection);
      // A statement left un-reset would pin this connection's WAL snapshot, so
      // the next task on this thread would keep reading stale data.
      connection.ResetAll();
    }
  }

  Queue write_queue_;
  Queue read_queue_;
  std::thread writer_thread_;
  std::vector<std::thread> reader_threads_;
};

// -------------------------------------------------------------------------
// SqliteDatabase

SqliteDatabase::SqliteDatabase(std::filesystem::path root,
                               SqliteDatabaseOptions options)
    : root_(std::move(root)),
      options_(options),
      hooks_(std::make_unique<SqliteHookState>()),
      workers_(std::make_unique<Workers>()) {}

SqliteDatabase::~SqliteDatabase() {
  thread::Timer timer;
  {
    thread::MutexLock lock(&poll_mu_);
    poll_stopped_ = true;
    timer = std::move(poll_timer_);
  }
  timer.Cancel();
  // Join before anything else is destroyed: a worker mid-task would otherwise
  // touch freed queues, connections and hook state.
  workers_->Shutdown();
}

absl::StatusOr<std::shared_ptr<SqliteDatabase>> SqliteDatabase::Open(
    const std::filesystem::path& root, const SqliteDatabaseOptions& options) {
  ABSL_RETURN_IF_ERROR(EnsureSqliteInitialized());

  std::error_code error;
  std::filesystem::create_directories(root, error);
  if (error) {
    return absl::InternalError(absl::StrCat("Cannot create chunk store root ",
                                            PathUtf8(root), ": ",
                                            error.message()));
  }
  const std::filesystem::path canonical =
      std::filesystem::weakly_canonical(root, error);
  if (error) {
    return absl::InternalError(absl::StrCat("Cannot resolve chunk store root ",
                                            PathUtf8(root), ": ",
                                            error.message()));
  }
  std::filesystem::create_directories(canonical / "blobs", error);
  if (error) {
    return absl::InternalError(
        absl::StrCat("Cannot create blob directory under ", PathUtf8(canonical),
                     ": ", error.message()));
  }

  Registry& registry = GetRegistry();
  const std::string key = PathUtf8(canonical);
  thread::MutexLock lock(&registry.mu);
  const auto found = registry.databases.find(key);
  if (found != registry.databases.end()) {
    if (std::shared_ptr<SqliteDatabase> existing = found->second.lock()) {
      return existing;
    }
    registry.databases.erase(found);
  }

  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<SqliteDatabase> database,
                        CreateShared(canonical, options));
  registry.databases.emplace(key, database);
  return database;
}

absl::StatusOr<std::unique_ptr<SqliteConnection>>
SqliteDatabase::OpenConnection(bool read_only) const {
  return SqliteConnection::CreateUnique(root_ / "store.sqlite",
                                        options_.synchronous, read_only);
}

absl::Status SqliteDatabase::ApplySchema(SqliteConnection& connection) {
  // `nodes` carries everything answerable without touching a fragment: the
  // cursors, the closure state and the cached size, so Size() and GetFinalSeq()
  // are single-row reads.
  return connection.Execute(R"sql(
    CREATE TABLE IF NOT EXISTS nodes (
      id          TEXT    PRIMARY KEY,
      owner_id    TEXT,
      closed      INTEGER NOT NULL DEFAULT 0,
      status      BLOB,
      final_seq   INTEGER,
      next_cursor INTEGER NOT NULL DEFAULT 0,
      put_count   INTEGER NOT NULL DEFAULT 0,
      size        INTEGER NOT NULL DEFAULT 0,
      data_bytes  INTEGER NOT NULL DEFAULT 0,
      max_seq     INTEGER,
      revision    INTEGER NOT NULL DEFAULT 0,
      created_at  INTEGER NOT NULL,
      updated_at  INTEGER NOT NULL
    );

    CREATE TABLE IF NOT EXISTS fragments (
      node_id            TEXT    NOT NULL REFERENCES nodes(id),
      seq                INTEGER NOT NULL,
      arrival_order      INTEGER NOT NULL,
      final_marker       INTEGER NOT NULL DEFAULT 0,
      tombstone          INTEGER NOT NULL DEFAULT 0,
      storage            INTEGER NOT NULL,
      created_at         INTEGER NOT NULL,
      timestamp          INTEGER NOT NULL,
      timestamp_explicit INTEGER NOT NULL DEFAULT 0,
      mimetype           TEXT,
      data               BLOB,
      ref                TEXT    NOT NULL DEFAULT '',
      metadata           BLOB,
      node_ref_id        TEXT,
      node_ref_offset    INTEGER,
      node_ref_length    INTEGER
    );

    CREATE UNIQUE INDEX IF NOT EXISTS fragments_seq
      ON fragments(node_id, seq);
    CREATE UNIQUE INDEX IF NOT EXISTS fragments_arrival
      ON fragments(node_id, arrival_order);
    CREATE INDEX IF NOT EXISTS nodes_owner
      ON nodes(owner_id) WHERE owner_id IS NOT NULL;
    CREATE INDEX IF NOT EXISTS fragments_node_ref
      ON fragments(node_ref_id) WHERE node_ref_id IS NOT NULL;
    CREATE INDEX IF NOT EXISTS fragments_blob
      ON fragments(ref) WHERE ref <> '';
    CREATE INDEX IF NOT EXISTS fragments_timestamp
      ON fragments(node_id, timestamp);
  )sql");
}

absl::Status SqliteDatabase::Initialize() {
  ABSL_ASSIGN_OR_RETURN(std::unique_ptr<SqliteConnection> writer,
                        OpenConnection(/*read_only=*/false));

  ABSL_RETURN_IF_ERROR(writer->Execute("BEGIN IMMEDIATE"));
  absl::Status schema = ApplySchema(*writer);
  if (!schema.ok()) {
    writer->Execute("ROLLBACK").IgnoreError();
    return schema;
  }
  ABSL_RETURN_IF_ERROR(
      writer->Execute(absl::StrCat("PRAGMA user_version=", kSchemaVersion)));
  ABSL_RETURN_IF_ERROR(writer->Execute("COMMIT"));

  sqlite3_commit_hook(writer->handle(), &SqliteCommitHook, hooks_.get());
  sqlite3_rollback_hook(writer->handle(), &SqliteRollbackHook, hooks_.get());
  sqlite3_update_hook(writer->handle(), &SqliteUpdateHook, hooks_.get());

  size_t readers = options_.reader_threads;
  if (readers == 0) {
    const unsigned int cpus = std::thread::hardware_concurrency();
    readers = cpus >= 8 ? 4 : (cpus >= 4 ? 2 : 1);
  }
  std::vector<std::unique_ptr<SqliteConnection>> read_connections;
  read_connections.reserve(readers);
  for (size_t index = 0; index < readers; ++index) {
    ABSL_ASSIGN_OR_RETURN(std::unique_ptr<SqliteConnection> reader,
                          OpenConnection(/*read_only=*/true));
    read_connections.push_back(std::move(reader));
  }

  workers_->Start(std::move(writer), std::move(read_connections));

  if (options_.cross_process_poll_interval > absl::ZeroDuration()) {
    PollCrossProcess();
  }
  return absl::OkStatus();
}

absl::Status SqliteDatabase::RunRead(
    absl::AnyInvocable<absl::Status(SqliteConnection&)> body) {
  a11::Promise<a11::Unit> promise;
  a11::Task future = promise.future();
  const bool submitted = workers_->SubmitRead(
      [body = std::move(body),
       promise = std::move(promise)](SqliteConnection& connection) mutable {
        a11::ResolveTask(&promise, std::move(body)(connection)).IgnoreError();
      });
  if (!submitted) {
    return absl::UnavailableError("Chunk store database is shutting down");
  }
  return future.Await().status();
}

absl::Status SqliteDatabase::RunWrite(
    absl::AnyInvocable<
        absl::StatusOr<std::vector<std::string>>(SqliteConnection&)>
        body) {
  a11::Promise<std::vector<std::string>> promise;
  a11::Future<std::vector<std::string>> future = promise.future();
  SqliteHookState* hooks = hooks_.get();

  const bool submitted = workers_->SubmitWrite(
      [body = std::move(body), promise = std::move(promise),
       hooks](SqliteConnection& connection) mutable {
        absl::StatusOr<std::vector<std::string>> result;
        absl::Duration backoff = kBusyRetryInitialBackoff;
        const absl::Time give_up = absl::Now() + kBusyRetryBudget;
        while (true) {
          hooks->BeginTransaction();
          absl::Status status = connection.Execute("BEGIN IMMEDIATE");
          if (status.ok()) {
            absl::StatusOr<std::vector<std::string>> touched = body(connection);
            if (touched.ok()) {
              status = connection.Execute("COMMIT");
              if (status.ok()) {
                // The commit hook is the authoritative confirmation.
                if (!hooks->committed.load(std::memory_order_acquire)) {
                  status = absl::InternalError(
                      "SQLite commit completed without firing the commit hook");
                } else {
                  result = *std::move(touched);
                }
              }
            } else {
              status = touched.status();
            }
            if (!status.ok()) {
              connection.ResetAll();
              connection.Execute("ROLLBACK").IgnoreError();
            }
          }
          if (!IsBusy(status) || absl::Now() >= give_up) {
            if (!status.ok()) {
              result = std::move(status);
            }
            break;
          }
          connection.ResetAll();
          // Another process holds the write lock. Yield this worker thread
          // briefly rather than spinning inside SQLite.
          std::this_thread::sleep_for(
              std::chrono::nanoseconds(absl::ToInt64Nanoseconds(backoff)));
          backoff = std::min(backoff * 2, kBusyRetryMaximumBackoff);
        }
        promise.SetResult(std::move(result)).IgnoreError();
      });
  if (!submitted) {
    return absl::UnavailableError("Chunk store database is shutting down");
  }

  ABSL_ASSIGN_OR_RETURN(const std::vector<std::string> touched, future.Await());
  // Strictly after COMMIT returned. Advancing the generation any earlier
  // would let a reader snapshot the new generation, read the pre-commit
  // snapshot, park on it, and miss the notification.
  NotifyNodes(touched);
  return absl::OkStatus();
}

std::shared_ptr<SqliteDatabase::NodeWaitState> SqliteDatabase::WaitStateFor(
    std::string_view node_id) {
  thread::MutexLock lock(&waiters_mu_);
  const auto found = waiters_.find(node_id);
  if (found != waiters_.end()) {
    return found->second;
  }
  auto state = std::make_shared<NodeWaitState>();
  waiters_.emplace(std::string(node_id), state);
  return state;
}

std::uint64_t SqliteDatabase::WatchNode(std::string_view node_id) {
  const std::shared_ptr<NodeWaitState> state = WaitStateFor(node_id);
  thread::MutexLock lock(&state->mu);
  return state->generation;
}

absl::Status SqliteDatabase::WaitForNodeChange(
    std::string_view node_id, std::uint64_t observed_generation,
    absl::Time deadline, std::string_view timeout_message) {
  const std::shared_ptr<NodeWaitState> state = WaitStateFor(node_id);
  thread::MutexLock lock(&state->mu);
  const thread::WaitResult wait = state->cv.WaitUntil(
      &state->mu,
      [&state, observed_generation]() {
        state->mu.AssertHeld();
        return state->generation != observed_generation;
      },
      deadline);
  if (wait == thread::WaitResult::kCancelled) {
    return absl::CancelledError("Chunk store operation was cancelled");
  }
  if (wait == thread::WaitResult::kTimedOut) {
    return absl::DeadlineExceededError(timeout_message);
  }
  return absl::OkStatus();
}

void SqliteDatabase::NotifyNodes(const std::vector<std::string>& node_ids) {
  if (node_ids.empty()) {
    return;
  }
  std::vector<std::shared_ptr<NodeWaitState>> to_notify;
  {
    thread::MutexLock lock(&waiters_mu_);
    if (waiters_.empty()) {
      return;
    }
    to_notify.reserve(node_ids.size());
    for (const std::string& node_id : node_ids) {
      const auto found = waiters_.find(node_id);
      if (found != waiters_.end()) {
        to_notify.push_back(found->second);
      }
    }
  }
  // Signal outside every lock: a woken fiber immediately re-reads, and doing
  // that while we still held the wait-state mutex would serialize the wakeups.
  for (const std::shared_ptr<NodeWaitState>& state : to_notify) {
    {
      thread::MutexLock lock(&state->mu);
      ++state->generation;
    }
    state->cv.SignalAll();
  }
}

void SqliteDatabase::NotifyAllNodes() {
  std::vector<std::shared_ptr<NodeWaitState>> to_notify;
  {
    thread::MutexLock lock(&waiters_mu_);
    if (waiters_.empty()) {
      return;
    }
    to_notify.reserve(waiters_.size());
    for (const auto& [node_id, state] : waiters_) {
      to_notify.push_back(state);
    }
  }
  for (const std::shared_ptr<NodeWaitState>& state : to_notify) {
    {
      thread::MutexLock lock(&state->mu);
      ++state->generation;
    }
    state->cv.SignalAll();
  }
}

void SqliteDatabase::PollCrossProcess() {
  // SQLite bumps PRAGMA data_version on a connection whenever *another*
  // connection -- in this or any other process -- commits.
  thread::Timer previous;
  {
    thread::MutexLock lock(&poll_mu_);
    if (poll_stopped_) {
      return;
    }
    const std::weak_ptr<SqliteDatabase> weak = weak_from_this();
    previous = std::exchange(
        poll_timer_,
        thread::ScheduleAfter(options_.cross_process_poll_interval, [weak] {
          const std::shared_ptr<SqliteDatabase> database = weak.lock();
          if (database == nullptr) {
            return;
          }
          std::int64_t version = -1;
          database
              ->RunRead(
                  [&version](SqliteConnection& connection) -> absl::Status {
                    ABSL_ASSIGN_OR_RETURN(
                        sqlite3_stmt * statement,
                        connection.Prepare("PRAGMA data_version"));
                    if (sqlite3_step(statement) == SQLITE_ROW) {
                      version = sqlite3_column_int64(statement, 0);
                    }
                    return absl::OkStatus();
                  })
              .IgnoreError();

          const std::int64_t previous_version =
              database->last_data_version_.exchange(version,
                                                    std::memory_order_acq_rel);
          if (version >= 0 && previous_version >= 0 &&
              version != previous_version) {
            database->NotifyAllNodes();
          }
          database->PollCrossProcess();
        }));
  }
  previous.Cancel();
}

// -------------------------------------------------------------------------
// Blob files

absl::StatusOr<std::string> SqliteDatabase::WriteBlob(
    std::string_view data) const {
  const std::filesystem::path directory = blobs_directory();
  std::string name = a11::NewUuid();
  const std::filesystem::path final_path = directory / name;
  const std::filesystem::path temporary =
      directory / absl::StrCat(".tmp-", name);

  ABSL_ASSIGN_OR_RETURN(auto output,
                        io::File::Open(PathUtf8(temporary),
                                       io::OpenMode::kCreateExclusive, 0600));
  const absl::Cleanup remove_temporary = [&] {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
  };
  ABSL_RETURN_IF_ERROR(io::WriteAll(output, data));
  ABSL_RETURN_IF_ERROR(output.Sync());
  ABSL_RETURN_IF_ERROR(output.Close());

#if defined(_WIN32)
  // Same-volume, exclusive publication; request Windows' write-through move.
  // POSIX directory fsync is unavailable to a standard Windows user.
  if (!MoveFileExW(temporary.c_str(), final_path.c_str(),
                   MOVEFILE_WRITE_THROUGH)) {
    return absl::UnavailableError(
        absl::StrCat("Cannot publish blob: Windows error ", GetLastError()));
  }
#else
  std::error_code error;
  std::filesystem::rename(temporary, final_path, error);
  if (error) {
    return absl::InternalError(absl::StrCat(
        "Cannot publish blob ", PathUtf8(final_path), ": ", error.message()));
  }
  ABSL_RETURN_IF_ERROR(SyncDirectory(directory));
#endif
  return name;
}

absl::StatusOr<std::string> SqliteDatabase::ReadBlob(
    std::string_view name) const {
  const std::filesystem::path path = blobs_directory() / std::string(name);
  auto opened = io::File::Open(PathUtf8(path));
  if (!opened.ok()) {
    return absl::DataLossError(absl::StrCat(
        "Chunk store blob ", name, " cannot be opened: ", opened.status()));
  }
  auto input = std::move(*opened);
  auto info = input.Stat();
  const size_t hint = info.ok() ? static_cast<size_t>(std::min<io::Offset>(
                                      info->size, 16 * 1024 * 1024))
                                : 0;
  auto contents =
      io::ReadAll([&](std::span<char> bytes) { return input.Read(bytes); },
                  {.expected_bytes = hint});
  if (!contents.ok()) {
    return absl::DataLossError(
        absl::StrCat("Cannot read chunk store blob ", PathUtf8(path)));
  }
  return contents;
}

void SqliteDatabase::RemoveBlob(std::string_view name) const {
  if (name.empty()) {
    return;
  }
  std::error_code ignored;
  std::filesystem::remove(blobs_directory() / std::string(name), ignored);
}

absl::StatusOr<size_t> SqliteDatabase::SweepOrphanBlobs() {
  const std::filesystem::path directory = blobs_directory();
  // Compare in the filesystem clock's own domain: converting a file_time_type
  // to a system_clock time is not portable across the toolchains A11 builds on.
  using FileClock = std::filesystem::file_time_type::clock;
  const auto grace = std::chrono::nanoseconds(
      absl::ToInt64Nanoseconds(options_.blob_grace_period));
  const auto cutoff = FileClock::now() - grace;

  // Collect candidates first, then ask the database which are still referenced.
  std::vector<std::string> candidates;
  std::error_code error;
  std::filesystem::directory_iterator iterator(directory, error);
  if (error) {
    return absl::InternalError(absl::StrCat("Cannot scan blob directory ",
                                            PathUtf8(directory), ": ",
                                            error.message()));
  }
  for (const auto& entry : iterator) {
    if (!entry.is_regular_file(error) || error) {
      error.clear();
      continue;
    }
    const auto modified = std::filesystem::last_write_time(entry.path(), error);
    if (error) {
      error.clear();
      continue;
    }
    if (modified >= cutoff) {
      continue;  // Too fresh: a commit referencing it may still be in flight.
    }
    candidates.push_back(PathUtf8(entry.path().filename()));
  }

  // Decide inside a write transaction so the reference check cannot race a
  // commit in this process; the grace period covers other processes.
  std::vector<std::string> doomed;
  ABSL_RETURN_IF_ERROR(
      RunWrite([&candidates, &doomed](SqliteConnection& connection)
                   -> absl::StatusOr<std::vector<std::string>> {
        ABSL_ASSIGN_OR_RETURN(
            sqlite3_stmt * statement,
            connection.Prepare(
                "SELECT 1 FROM fragments WHERE ref = ?1 LIMIT 1"));
        for (const std::string& name : candidates) {
          if (name.rfind(".tmp-", 0) == 0) {
            doomed.push_back(name);  // An abandoned partial write.
            continue;
          }
          sqlite3_reset(statement);
          sqlite3_clear_bindings(statement);
          sqlite3_bind_text(statement, 1, name.data(),
                            static_cast<int>(name.size()), SQLITE_TRANSIENT);
          if (sqlite3_step(statement) != SQLITE_ROW) {
            doomed.push_back(name);
          }
        }
        sqlite3_reset(statement);
        return std::vector<std::string>{};  // No node state changed.
      }));

  // Unlink only once the deciding transaction has committed, so a rollback can
  // never take the files with it.
  for (const std::string& name : doomed) {
    RemoveBlob(name);
  }
  return doomed.size();
}

}  // namespace a11::stores::internal
