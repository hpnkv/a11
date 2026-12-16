# Search and process native byte sources

Use `a11::io` for bounded byte processing and `a11::search` for prepared queries,
streamed results and candidate indexes. These libraries run without Actions,
Nodes, JSON, networking, Python or an application service.

Start with [runnable data-adapter recipes](io-search-recipes.md), then choose
the mechanism that matches the source and required output:

| Task | Public entry point | Required lifetime or bound |
|---|---|---|
| Accumulate a limited result | `io::ReadAll` | Reader lives through return; result owns bytes |
| Traverse existing segments | `io::SegmentedView`, `io::Cursor` | Backing bytes and cursor's view remain live |
| Process short reads/writes | `io::Transfer`, `io::ForEachRecord` | Borrowed providers; bounded scratch/records |
| Navigate an observed prefix | `io::LineIndex` | Positioned reads use the indexed revision |
| Search one source | `search::Query`, `search::Scan` | Prepared query plus borrowed callback views |
| Search a workspace | `search::SearchFiles`, `search::SearchTree` | Provider and optional shared pool live through return |
| Build/reuse content coverage | `search::IndexSource`, `search::IndexTree` | Stable IDs, revision policy and separate quotas |
| Index projected object keys | `search::SortedIndex` | Index owns projected values, not application objects |

The [native API reference](../cpp.md) links every public header. The
[design](io-search-design.md) describes dependency and execution boundaries;
the [implementation report](io-search-report.md) records measurements and
platform validation limits.

## Build the foundations

```sh
export A11_DEPS_PREFIX="$HOME/.cache/a11-deps/$(uname -m)"
cmake -S cpp -B /tmp/a11-foundations -G Ninja \
  -DA11_BUILD_RUNTIME=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/a11-foundations --parallel 8
cmake --install /tmp/a11-foundations --prefix /path/to/a11
```

`A11_BUILD_SEARCH=OFF` builds I/O without discovering RE2. Highway is enabled
by default for supported OS, architecture and compiler combinations;
`A11_IO_HIGHWAY=OFF` selects the portable implementation. Unknown toolchains
use the portable implementation before dependency discovery. Highway stays
outside public headers. Managed dependencies use the existing pinned source
and static-library conventions. `A11_USE_SYSTEM_HIGHWAY=ON` requires Highway
1.3.0 through ordinary CMake discovery.

The optional `A11_BUILD_IO_SHM=ON` adds `a11::io_shm` and `a11-shm-manager` on
native POSIX platforms. Benchmarks (`A11_BUILD_BENCH=ON`) additionally use the
existing JSON reporting dependency; the libraries themselves do not.

Consume installed targets with:

```cmake
find_package(a11 CONFIG REQUIRED COMPONENTS search)
add_executable(app main.cc)
target_link_libraries(app PRIVATE a11::search)
```

Use `COMPONENTS io` and `a11::io` for I/O alone. `a11::blocking` provides a
caller-owned blocking work pool independently of the application runtime.
`scripts/smoke_io_search.sh` checks fresh configuration, relocated installation
and an external consumer with unrelated dependency discovery disabled.

For smaller use sites, `a11::io_bytes` provides pure byte helpers,
`a11::io_read` provides synchronous accumulation and reusable read storage, and
`a11::search_headers` provides immutable ordered tables. Request these names as
CMake components. The read helpers use Abseil status and the callback exception
boundary; none of these three targets links Thread or the I/O runtime.
Flow execution and its filesystem Actions use the runtime where appropriate;
the separate `flow_lang` tooling target uses these small helpers.

## Accumulate bounded input

`io::ReadAll(reader, options)` reads directly into its result string. The reader
accepts `std::span<char>` and returns `absl::StatusOr<size_t>`; short reads
continue, and zero means EOF. Set `max_bytes` for untrusted input. An optional
`expected_bytes` hint reduces growth allocations but supplies no consistency or
EOF guarantee: growth and truncation are observed through subsequent reads.
The hint can reserve immediately, so cap metadata supplied by an untrusted
source. Checking EOF at the limit can consume one extra byte; a failed read
discards the accumulated output. The caller supplies cancellation and revision
policy through the reader.

`io::ReadBuffer` owns reusable, uninitialized contiguous storage for native read
callbacks. `Prepare(n)` returns writable bytes and clears the logical length;
`Commit(n)` validates the number received. `bytes()` borrows the committed
contents until the next prepare, move, release or destruction. It is not shared
storage: copy or retain independently before publishing a result. Keep the
owner alive until every native operation borrowing its writable span completes.
`Release()` reclaims capacity when an endpoint becomes idle or closes.

## Prepare ordered object keys

`search::SortedTable<Key, Id, Compare>` owns extracted keys and stable caller
identifiers. `Build` sorts once; `Equal`, `Range` and string `Prefix` return
borrowed spans. Duplicate keys preserve their input order. Use `std::less<>`
for heterogeneous equal lookup, or the default string comparator for prefix
lookup. The table owns no application objects and introduces no link dependency.
Borrowed key types retain their underlying lifetime requirements. Callers bound
construction storage; `SortedIndex` adds projection, status and resource checks
for budgeted indexing. Small collections can remain cheaper to scan directly.

## Search a buffer

```cpp
#include "a11/search/scan.h"

auto query = a11::search::Query::Compile(
    "needle", {.kind = a11::search::PatternKind::kLiteral});
if (!query.ok()) return query.status();
auto result = a11::search::Scan(
    text, *query,
    [](const a11::search::Event& event) -> absl::StatusOr<bool> {
      StoreOffset(event.match.range.offset, event.match.range.length);
      return true;
    });
return result.status;
```

`Query` owns prepared matching state and supports concurrent readers. Multiple
patterns are ordered RE2 alternatives. One sensitive literal uses a prepared
literal matcher. Needles up to 4096 bytes use selected byte-pair filtering,
with Highway dispatch on sufficiently large spans and a libc-based fallback.
Verification work is charged against forward progress; dense candidates fall
back to KMP. Longer needles use KMP directly. Streaming switches to KMP when
short reads would repeatedly copy a long boundary window. `Literal::Feed`
supports overlapping matches across arbitrary segments.

`io::FindAnyByte` discovers delimiters from a caller-provided byte set without
preparing a query. Single-byte sets use the standard-library path; sets of two
to four bytes can use Highway on supported builds. Scalar overrides support
differential checks. Larger sets use the portable standard-library fallback.

Literal matching is exact over bytes. Insensitive matching uses RE2's Unicode
folding in UTF-8 mode, or Latin-1 folding in byte mode. Smart case checks ASCII
uppercase in the pattern. Whole words use `[A-Za-z0-9_]` boundaries.
`literal_prefilter=false` disables record filters and retains direct RE2
execution for regexes and literal alternatives. A single sensitive literal
continues to use its prepared byte matcher. Eligible regexes use common prefixes
from RE2's public possible-match bounds. Wildcard regexes can use public
`FilteredRE2` atoms: the prepared query proves a necessary atom or a conservative
disjunction and discovers it with RE2 folding in the original encoding. Literal
alternatives can use up to four byte anchors covering every alternative.
Every admitted record receives exact verification against the complete record;
captures, assertions and alternatives keep the original expression's semantics.
Dense candidate batches bypass further filtering. Query preparation costs more
for atom extraction, so reuse compiled queries across sources. `has_prefilter()`
reports this strategy; direct `Query::Find` does not apply record filters.
The default regex mode searches each
newline-delimited record independently; `^` and `$`
refer to that record, whose terminating newline is excluded. CR bytes remain.
Zero-length matches advance one UTF-8 sequence, or one byte in byte mode, and
include a possible final empty match. No synthetic empty record follows a
trailing newline. An empty file has no records in the default mode.

`ResultMode::kCount` omits result callbacks, captures and context. `kExists`
stops on the first match; `kSources` emits at most one hit per source.
`ScanResult::stop` distinguishes exhaustion, result limits, callback stops,
byte budgets, binary detection and failures. Cancellation and deadlines retain
their canonical status codes. Read-ahead bytes and processed bytes are separate.

`Event::context` borrows a bounded byte snippet within its record. Capture and
match ranges contain source-relative offsets. Keep offsets or copy the snippet
before returning; the event does not retain source data.

UTF-8 regex mode passes the source's bytes to RE2 without normalization,
transcoding or repair. It is not a standalone UTF-8 validator. Sensitive
single-literal matching remains byte-exact. Newlines separate default records;
patterns containing a newline need bounded multiline mode to cross them.

## Deliver surrounding lines

Set `ScanOptions::context.visit` and its `before`/`after` counts for whole-line
delivery. The callback receives a borrowed `ContextLine`: `record` includes
byte offset, one-based number and termination state, `matched` marks a line with
hits, and `group_start` separates disjoint neighborhoods. Overlapping contexts
emit each line once. Matching-line context arrives before that line's first
match event; the ordinary visitor still supplies exact match ranges.

Before-context retains payloads up to `context.max_retained_bytes`; current
record and read-buffer limits remain separate. An oversized retained window
returns ResourceExhausted. Count/exists modes skip line-context delivery.
Whole-line context is record-oriented and rejects multiline mode. A result
limit or visitor stop ends delivery immediately and can leave after-context
incomplete. `context_bytes` independently requests a per-match byte snippet.

## Adapt segments and streams

`io::Bytes` is a borrowed `string_view`; `MutableBytes` is a borrowed writable
span. `io::Buffer` is Abseil Cord, including its chunk iteration, `Subcord`,
`TryFlat`, `CordBuffer` reservation/commit and external-storage release contracts.
Slices retain storage; `DetachedSlice` copies a small slice into independent
storage. Shared storage requires immutable access until every retained view
releases it. A mutable span grants no synchronization or ownership.

`SegmentedView::Create` copies descriptors and builds prefix ends. It borrows the
backing bytes. `At` and cursor `Seek` locate segments in logarithmic time;
sequential cursor advancement does not coalesce. `SegmentSource` adapts this
view to bounded stream processing. A Whim-style document can instead implement
`Source::Read` over its existing piece cursor, retaining its own revision lease.
No document conversion or temporary file is required.

`Source` and `RandomAccess` are separate capabilities. `DescriptorStream` owns
a sequential descriptor for pipes and streams without exposing positioned I/O.
`Sink` supports short writes. Providers return status and must not throw. A
nonempty read returning
zero is terminal EOF; an incremental producer waits for data or terminal state.
Unavailable data is an error, never EOF. Sources and callbacks are borrowed until
the synchronous operation returns. Applications can run these operations in an
existing execution context; a running scheduler is not required for direct calls.

`ForEachRecord` borrows whole records, retaining only a split record and one read
buffer. Its batching option groups complete records from a read while preserving
the first record's number and offset. Search uses batches for eligible literal
queries. Very long retained records return ResourceExhausted at the configured
bound; `Literal::Feed` supports unbounded logical streams with pattern-sized
state. Multiline regex explicitly materializes at most `max_record_bytes`.
Arbitrary unbounded incremental RE2 execution is unavailable.

`Transfer` completes partial writes with bounded buffering. Its observer can
update a hash or statistics before the write; source/sink adapters can transform
bytes. Callback execution supplies backpressure. `CopyFileRange` selects Linux
kernel-assisted copying where accepted and falls back to positioned buffered
I/O. The operation preserves both file positions and reports partial progress.

`LineIndex::Append` builds sparse exact newline checkpoints for an observed
prefix. `Locate` reads at most one checkpoint interval. Counts say nothing about
unobserved input, and callers retain the source revision used to build the index.

## Search trees with shared resources

```cpp
#include "a11/search/tree.h"

auto pool = a11::BlockingPool::Create(4);
if (!pool.ok()) return pool.status();
a11::search::FilesystemOptions options;
options.execution.pool = pool->get();
options.execution.workers = 2;
options.execution.ordering = a11::search::Ordering::kUnordered;
options.execution.scan.context_bytes = 256;
auto result = a11::search::SearchFiles(root, *query, visitor, options, issue);
```

The pool owns fixed OS workers and a bounded admission queue. Reuse it between
operations; `workers` limits each search's occupancy. Discovery ordering runs
serially. Unordered native `SearchFiles` can enumerate top-level subtrees in
parallel, sharing immutable inherited ignore rules and keeping descendant rules
private to each worker. Generic `SearchTree` keeps provider discovery serialized.
The same bounded queue carries files and subtrees; a worker processes a file
inline when its queue is full. Workers take up to four queued files per lock
acquisition, or one subtree. Every accepted worker completes before return.
Each worker retains its read and record scratch until the search drains; long
records can retain their peak capacity; `max_record_bytes` limits logical record
length, rather than allocator overhead. No fiber,
future or task is allocated for each discovered file. Blocking syscalls may delay
cancellation until they return; checks occur between reads and matching units.

Callbacks are serialized within a search. Slow callbacks apply backpressure.
Optional progress snapshots report observed sources, bytes, matches and issues
without assuming a known total. `max_total_bytes`, per-source `scan.max_bytes`,
entry/depth bounds, record limits, result limits and queue capacity bound distinct
resources. A byte bound reached without observing EOF reports partial coverage.
The total byte budget charges searched content; ignore files have separate
bounded reads. Index limits count documents, unique trigrams and posting entries,
which bound logical storage rather than exact allocator overhead.

Filesystem defaults exclude hidden entries and symlinks and stop on NUL data.
Hits emitted before binary detection remain provisional. Include/exclude globs
and hierarchical `.gitignore` rules are prefab policies. Ignore files support
basename and anchored patterns, negation, directory pruning, wildcards and byte
classes. Global Git configuration, repository discovery and exhaustive ripgrep
ignore compatibility are outside this initial API. File type filters compose
through include globs. Match snippets and surrounding-line delivery have
separate options and lifetimes.

POSIX traversal pins the root and opens descendants relative to descriptors,
rejecting `..`, symlinks and special files. Root ancestor resolution follows OS
semantics; this is not a host authorization API. Native size, identity and
timestamp checks detect many concurrent changes at EOF, with advisory strength.
An Aborted issue invalidates provisional matches for that source. Other source
errors leave useful results and mark coverage incomplete. Early result limits do
not establish a complete file observation. There are no automatic retries.

`TreeProvider` exposes opaque identities, lazy child cursors and content access.
It has no native-path requirement. `MemoryTree` demonstrates identities distinct
from display names, retained content and authoritative revisions. A remote
adapter can keep traversal and reads beside storage. The optional `GitTree`
uses blob IDs as immutable revisions and implements `Source` over object reads;
Git libraries remain outside the foundational dependency graph.

## Index application objects

```cpp
struct Document {
  std::uint64_t id;
  std::string revision;
  std::string text;
};
a11::search::TrigramBuilder builder;
for (const Document& document : documents) {
  ABSL_RETURN_IF_ERROR(builder.Add(
      document, [](const auto& d) { return d.id; },
      [](const auto& d) { return d.revision; },
      [](const auto& d) { return std::string_view(d.text); }));
}
auto snapshot = builder.Finish();
```

The index owns IDs, revisions, unique byte trigrams and sorted posting lists.
Objects and content remain application-owned. `Begin`/`Append`/`Commit` accept
incremental segments and preserve trigrams crossing their boundaries. Abort or
a failed append preserves the prior document revision. Snapshot readers share
unchanged postings; updates copy changed lists and the key directories.
Applications synchronize publication of new snapshot handles.

`Select` intersects the smallest posting lists first. Its candidates require
exact verification. `MayContain` returns true for missing or stale revisions.
Only authoritative immutable revisions authorize exclusions; native timestamps
are advisory and cannot supply them. Partial indexes therefore compose with
scanning. `TreeOptions::index` applies this plan automatically for sensitive
literal queries; regex, insensitive and short patterns use conservative scans.
The selected strategy is visible in `TreeResult::strategy`.

`SubsequenceScore` provides ASCII-folded path/symbol subsequence ranking without
owning application objects. Prefix/suffix matching can use anchored prepared
queries. `SortedIndex` provides typed equality/range/prefix lookup; `FuzzyLookup`
adds bounded byte edit-distance and subsequence ranking. Neither normalizes
Unicode.

## Use optional shared-memory leases

```sh
mkdir -m 700 /tmp/my-private-regions
a11-shm-manager --socket /tmp/my-private-regions/manager --max-bytes 67108864
```

Connect with `SharedMemoryClient::Connect`, then `Create` or `Attach` a
`ManagedRegion`. Copies share one lease; an independently attached region owns
another lease. A region retains its client connection. The manager creates the
name before replying, verifies same-user peers and limits clients, regions and
page-rounded allocation bytes. Linux reserves the tmpfs range with
`posix_fallocate`; allocation errors retain their status. macOS may report a
page-rounded POSIX object size while the public region exposes its logical size.

Last-lease release or client disconnect unlinks the name. Existing mappings
retain OS storage until unmapped. Process death closes its control connection;
inherited connections after fork must be closed in children that do not own the
leases. The manager exits after an idle interval. It runs as a separately
supervised process and does not auto-spawn or install a global registry. Manager
SIGKILL or reboot has no durable recovery log. Shared memory supplies storage;
interprocess synchronization remains the caller's responsibility.

## Select platform capabilities

| Capability | Linux | macOS | Windows |
|---|---|---|---|
| Direct memory, Cord, matching and indexes | implemented | implemented | portable sources |
| Positioned file I/O | pread/pwrite | pread/pwrite | overlapped ReadFile/WriteFile with completion waits |
| Vectored I/O | readv/writev | readv/writev | bounded scalar fallback |
| Immutable mapping | mmap | mmap | CreateFileMapping/MapViewOfFile |
| Anonymous CPU mapping | MAP_SHARED | MAP_SHARED | page-file section mapping |
| File-range transfer | copy_file_range with runtime fallback | buffered positioned ranges | buffered positioned ranges |
| Whole-file copy | FICLONE then bounded fallback | fclonefileat then fallback | CopyFile2 then fallback |
| Raw file-to-socket | sendfile | sendfile | TransmitFile |
| Native batch completion | io_uring, eventfd wake | bounded blocking pool | IOCP, cancellation packets |
| Named-memory lease manager | optional POSIX service | optional POSIX service | unavailable; section lifetime already follows kernel handles |
| Byte SIMD | Highway by default on supported toolchains | Highway by default | Highway on supported toolchains |

Windows file and directory sources pass MinGW syntax checks; Windows execution
has no validation host yet. Full A11 Thread support on Windows remains subject
to its existing platform limits. The Windows tree adapter uses native path
semantics through `std::filesystem`; descriptor-relative POSIX containment is
not promised there. Emscripten uses available POSIX shims and portable matching;
this change has no WebAssembly runtime validation.

`MapImmutableFile` requires an explicit guarantee against truncation and
incompatible mutation for the entire retained mapping lifetime. Ordinary search
uses buffered reads. Memory sharing does not provide device coherence, immutable
snapshots or a general zero-copy promise. Native io_uring/IOCP batches,
CopyFile2/TransmitFile, clone/sendfile and persistent snapshots preserve the
same capability and ownership contracts.
Windows execution requires a Windows validation host.

## Check completion and partial progress

Inspect the operation's completion fields as well as its status:

| Result | Completion contract | Partial outcome |
|---|---|---|
| `TransferResult` | `status.ok()` plus `eof` establishes exhaustion | A byte bound can leave status OK and `eof=false`; observer failure can leave read bytes unwritten |
| `RecordResult` | `eof` plus status OK establishes exhausted records | Byte exhaustion sets `byte_budget_exhausted` and ResourceExhausted; a callback can stop before EOF |
| `ScanResult` | `complete()` requires complete stop and status OK | Match/visitor/byte/binary stops can have status OK |
| `TreeResult`, `IndexTreeResult` | `complete()` also requires complete collection coverage | Individual issues preserve useful results and committed documents |
| `IndexSourceResult` | `complete()` requires committed content and full input | `indexed=true` can accompany a final progress-callback error |
| `BatchResult` | Every submitted request completes before return | Per-request failures increment `failed`; batch status alone can remain OK |

Cancellation returns Cancelled; deadline expiry returns DeadlineExceeded.
`io::Control` borrows its event and parent chain; only the event is notified
concurrently. Configuration and ancestors remain live and immutable throughout
the operation. Control checks run between work units, without interrupting an
already running blocking syscall or RE2 call. No read or write retries a
transient source failure automatically. Retrying after partial output requires
the caller's idempotency and source-consistency policy.

## Build indexes under resource allowances

```cpp
#include "a11/search/indexing.h"

a11::search::IndexWorkBudget work(1000000);
a11::search::TrigramBuilder builder({
    .max_memory_bytes = 256 * 1024 * 1024,
    .max_workspace_bytes = 16 * 1024 * 1024,
    .work = &work});
auto indexed = a11::search::IndexSource(
    std::string_view("an unsaved editor buffer"), builder,
    {42, "immutable-buffer-generation-7", a11::search::IndexCoverage::kImmutable});
```

Work units charge examined bytes, trigram/posting visits and logarithmic sort
allowances. They are deterministic allowances, separate from `io::Control`
deadlines. Workers can share one `IndexWorkBudget`; `Grant` replenishes it.
Failed reservations consume no units, while already performed work stays
charged. `IndexBudgetFailure` distinguishes work and memory exhaustion from
other `ResourceExhausted` errors. Indexing results expose the corresponding
`kWorkBudget` or `kMemoryBudget` stop reason.

Construction from an existing snapshot checks its storage quota and reserves
metadata-copy work before allocating the new directory. An insufficient quota
leaves a failed builder; status-returning operations report that failure.
Construct again after replenishing an allowance. Finish also accounts directory
and revision copying before publication.

Storage accounting charges 512 bytes per generation, 256 per document, 128 per
posting list, 32 per posting and revision-string bytes. Extraction workspace
charges 1,024 bytes plus 64 per retained unique-key highwater. These quotas are
accounting bounds, not process RSS limits. Allocator overhead, externally
retained old generations and caller-owned content have separate lifetimes.
`IndexTreeOptions::max_worker_memory_bytes` bounds each worker's read buffer,
revision and accounted extraction workspace; multiply by active workers for the
aggregate. `max_discovery_memory_bytes` charges 1,024 fixed bytes, 32 per
seen ID, and 512 plus retained strings per queued/active job. Job charges are
released on completion; provider enumeration and traversal stacks are separate.
Pending source count and traversal depth also have independent bounds.
`SortedIndex` additionally accepts entry-array and sort-work budgets, while
fuzzy lookup accepts temporary-storage and comparison-work budgets.

`IndexSource` handles short reads and unknown lengths, commits only at EOF,
and aborts an unsuccessful document transaction. A final progress callback can
fail after commit; `indexed` reports whether publication occurred. `IndexFile`
uses buffered reads and checks native metadata before/after reading.
`IndexFiles` shares the search prefab's hidden/glob/ignore policy. `IndexTree`
accepts any `TreeProvider`, prepares independent documents on bounded shared
workers and serializes builder commits and callbacks. Unrelated source errors
preserve successful documents. `previous_documents` removes absent IDs only
after a complete error-free traversal. By default, equal immutable revisions
reuse prior postings without opening content; progress and completion callbacks
report `reused`. Observed/native mutable sources are reread. Set
`skip_unchanged=false` to force extraction.

For resumable input, retain a `StreamIndexer` and call `Step(builder, work)`.
A `kWorkBudget` result retains the extraction state and unread portion of one
bounded chunk. Grant more units and call again. No builder transaction stays
open between steps. Other errors end that operation; dropping the object drops
uncommitted work. No scheduler is required, so an application can interleave
steps with foreground work using its existing execution resources.

Native files produce `kObserved` coverage. Those entries describe bytes actually
read but never authorize pruning of a current mutable source. For pruning, the
host supplies pinned immutable revisions or uses `GitTree`. `identify` supplies
stable application document IDs consistently to indexing and search. Discovery
order IDs alone are unsuitable for incremental updates after tree changes.

## Persist and publish generations

`TrigramSnapshot::Write` streams a versioned binary snapshot; `Read` validates
counts, canonical varints, ordering, byte limits, CRC32C and the final trailer
before returning a generation. Writer version 2 records immutable/observed
coverage and accepts version 1 on read. Files store identifiers, revisions and
keys, without content or application objects. Corruption and truncated input
return errors; no partial generation is published. CRC detects accidental
corruption and supplies no authenticity guarantee.

`Checkpoint(path, control, durable)` writes through `AtomicFile`. Uncommitted
temporaries are removed, and replacement stays on the destination filesystem.
Durable publication syncs contents and the parent directory where supported.
A directory-sync failure can follow replacement; the error does not restore
the previous inode. Checkpoints create new file metadata rather than inheriting
the replaced file's permissions. Hosts apply their own authorization policy.

## Use native completion and transfer paths

`ExecuteFileBatch` accepts positioned reads and writes over caller-owned files
and spans. Linux attempts io_uring; Windows uses an independent reopened handle
and IOCP; portable execution uses ordinary positioned operations. Auto mode
falls back on capability rejection. `kNative` makes unavailable native support
observable. Completions serialize; a short completion stays short. Failures of
individual requests do not abandon independent requests.

A fiber supplies a caller-owned `BlockingPool` and parks on a Thread event while
one scoped pump waits for kernel completions. Cancellation wakes the pump
through eventfd/IOCP; all accepted operations drain before return. Direct
ordinary-thread use can wait in the OS. Blocking fallback syscalls retain their
ordinary cancellation limits. No timer sleeps stand in for readiness.

`CopyNewFile` attempts Linux reflinks, macOS cloning or Windows CopyFile2 and
falls back to bounded positioned copying. It never overwrites an existing
entry; errors may leave a partial destination. `SendFileToSocket` uses
sendfile/TransmitFile only for an explicitly supplied raw socket. TLS,
compression, integrity and framing remain in their protocol layers. These
synchronous operations can occupy an OS worker; `BlockingPool::Execute` offers
scoped offloading with completion draining.

`SharedMemory::Export` duplicates a capability. Transfer its native handle with
SCM_RIGHTS or DuplicateHandle, then import the receiver's owned handle. A raw
integer from another process grants no access. POSIX imported extents require
an explicit guarantee against truncation; Linux-created regions use extent
seals where supported. Shared bytes require caller-provided synchronization.

## Optional integrations

`a11::search_git` opens a native repository and pins a tree revision once.
`GitTree` supplies immutable blob OIDs and skips submodules and symlinks. Loose
objects can stream; packed-object fallback materialization has an explicit
byte bound. No checkout, Git subprocess or network transport participates.
`A11_SEARCH_GIT=OFF` removes this subordinate dependency; base search consumers
do not discover libgit2.

`a11::search_actions` registers capability-based content/tree search, content/tree
indexing, range reads and transfers. Hosts provide source/tree/sink factories
and shared blocking resources. Factory arguments include the invoking Action
and an opaque token; no unrestricted path factory is installed. Existing ports
carry results, issues, progress and index bytes with ordinary backpressure.
`LogTree` adapts an explicitly authorized retained set of log chunks without
copying payloads or observing the logging hot path. Stable IDs and revisions
use the same partial/stale-index rules as other providers. Hosts bound retained
chunks and replace/remove retired IDs when log retention changes.


`a11::io_bytes` is a header-only subordinate target for `a11/io/bytes.h`.
An installed consumer can request `COMPONENTS io_bytes` and use ASCII checks,
endian output, alias-safe append and capacity detachment without discovering
Abseil, Boost, RE2 or Highway. Stateful I/O retains its ordinary A11 concurrency
dependencies. Flow tooling uses these primitives without linking the I/O
runtime. Flow execution can use the runtime and Thread independently of that
tooling target.
