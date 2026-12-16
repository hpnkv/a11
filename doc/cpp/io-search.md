# Process bytes and build indexes {#cpp_io_search}

Link `a11::io` to process byte ranges and `a11::search` to prepare matchers,
search trees and publish indexes. Configure `A11_BUILD_RUNTIME=OFF` for a build
that omits the application runtime and its dependency discovery. Selecting
`A11_BUILD_SEARCH=OFF` additionally omits RE2. Installed CMake consumers request
`COMPONENTS io` or `COMPONENTS search`.

## Choose ownership and capabilities

| Header | Use |
|---|---|
| `a11/io/bytes.h` | Header-only ASCII checks, endian output, alias-safe append and capacity detachment |
| `a11/io/read_all.h` | Bounded synchronous accumulation with short reads and an allocation hint |
| `a11/io/read_buffer.h` | Singular reusable read storage with explicit prepare/commit and native-operation lifetime |
| `a11/io/buffer.h` | Borrowed contiguous/segmented views, retained Cord, cursors and accelerated scans/masking |
| `a11/io/source.h` | Independent sequential, positioned and sink capabilities; bounded transfer and record pumps |
| `a11/io/record_buffer.h` | Push chunks into record framing, borrowing complete records and retaining split records |
| `a11/io/file.h` | Descriptor ownership, positioned/vectored I/O, pinned mappings and shared CPU memory |
| `a11/io/batch.h` | Bounded completion batches with io_uring/IOCP and portable fallback |
| `a11/io/atomic_file.h` | Exclusive sibling temporary and atomic/durable replacement |
| `a11/io/cache.h` | Revision-pinned bounded LRU ranges and retained page windows |
| `a11/io/navigation.h` | Exact sparse newline observations and byte-to-line navigation |
| `a11/io/native_transfer.h` | Native file copying and explicitly selected raw-socket transfer |
| `a11/io/shm/manager.h` | Optional cross-process named-region ownership administration |

| Search header | Public capabilities |
|---|---|
| `a11/search/query.h` | @ref a11::search::Query "Prepared queries", incremental literals and path globs |
| `a11/search/scan.h` | @ref a11::search::Scan "Source scans", match events, result modes and line context |
| `a11/search/tree.h` | @ref a11::search::TreeProvider "Tree providers", traversal and filesystem prefabs |
| `a11/search/index.h` | @ref a11::search::TrigramBuilder "Content indexes", immutable generations and persistence |
| `a11/search/indexing.h` | @ref a11::search::StreamIndexer "Indexing prefabs" for buffers, streams, files and trees |
| `a11/search/index_budget.h` | @ref a11::search::IndexWorkBudget "Shared work allowance" and tagged quota errors |
| `a11/search/sorted_table.h` | @ref a11::search::SortedTable "Ordered key/ID tables" without a link dependency |
| `a11/search/keys.h` | @ref a11::search::SortedIndex "Budgeted projections" and bounded fuzzy lookup |
| `a11/search/git_tree.h` | @ref a11::search::GitTree "Optional Git adapter" over pinned immutable object trees |

`a11::io_read` exposes the read helpers with Abseil status and the callback
exception boundary, without Thread. `a11::search_headers` exposes
`a11/search/sorted_table.h`: stable ordered keys and caller IDs with borrowed
equal/range/prefix results. Its caller bounds storage before construction;
`a11::search::SortedIndex` adds projection and budget checks. Flow language
tooling uses these small targets. Flow execution and filesystem Actions can
use the full runtime independently of that tooling boundary.

`a11::io::Bytes` and `a11::io::MutableBytes` borrow their backing storage.
`a11::io::SegmentedView` owns descriptors and prefix ends, while its bytes remain
borrowed. `a11::io::Cursor` additionally borrows the view at its current address.
`a11::io::Buffer` is Abseil Cord: slices retain backing allocations. Use
`a11::io::DetachedSlice` when a small long-lived slice should release a large
parent. Owning storage and safely mutating an aliased allocation are separate
contracts. Mutations require exclusive access or caller-provided synchronization.

`a11::io::Source`, `a11::io::RandomAccess` and `a11::io::Sink` express independent
capabilities. Implementations return status and never throw. Short operations
are permitted. A nonempty read request returns zero only at EOF; an incremental
provider waits until data, EOF or failure. `a11::io::WriteAll` completes short
writes and rejects zero progress. Pumps call observers synchronously, providing
backpressure without a queue or worker per chunk.

A mapped file's extent must remain stable throughout every retained slice.
`a11::io::MapImmutableFile` requires that guarantee; mutable/truncatable files
use buffered positioned reads. Shared-memory handles express a transferable OS
capability, not cross-process access by integer alone. Transfer with SCM_RIGHTS
or DuplicateHandle and import the receiver's owned handle. Shared CPU memory
supplies neither interprocess locking nor device coherence.

## Search with prepared queries

```cpp
#include "a11/search/scan.h"

auto prepared = a11::search::Query::Compile(
    "needle", {.kind = a11::search::PatternKind::kLiteral});
if (!prepared.ok()) return prepared.status();
auto result = a11::search::Scan(
    std::string_view("one needle\n"), *prepared, {},
    {.mode = a11::search::ResultMode::kCount});
if (!result.status.ok()) return result.status;
```

`a11::search::Query` is immutable and shares compiled state. Ranges are byte
ranges, including with UTF-8 RE2 matching. Sensitive literals use exact bytes;
insensitive queries use RE2 folding. Smart case tests ASCII uppercase in the
pattern, and whole words use ASCII word characters. `a11::search::Literal`
provides reusable incremental KMP state and overlapping matches, while ordinary
query enumeration returns leftmost non-overlapping matches.

`a11::search::Scan` accepts direct bytes, segments and sequential sources.
Callbacks borrow events/context until return. Count/exists modes omit result
construction. Zero-length query matches advance past UTF-8 continuation bytes
in UTF-8 mode, or one byte in byte mode. Ordinary regex scans retain complete
records with an explicit bound; multiline mode retains bounded complete input.
Arbitrary unbounded streaming
regex is not represented as a fixed-overlap approximation. A sensitive single
literal can stream across arbitrary chunk boundaries and extremely long records.

`a11::search::SearchTree` and `a11::search::IndexTree` consume the same
`a11::search::TreeProvider`. Providers use opaque identities, lazy child cursors
and independently opened content. `a11::search::NativeTree`,
`a11::search::MemoryTree` and optional `a11::search::GitTree` provide concrete
adapters. Filesystem prefabs add hierarchical ignores, hidden-file and glob
policy without putting that policy in traversal or matching.

## Publish and query index generations

```cpp
#include "a11/search/indexing.h"

a11::search::IndexWorkBudget work(1000000);
a11::search::TrigramBuilder builder({
    .max_memory_bytes = 64 * 1024 * 1024,
    .max_workspace_bytes = 8 * 1024 * 1024,
    .work = &work});
auto indexed = a11::search::IndexSource(
    std::string_view("unsaved immutable buffer contents"), builder,
    {7, "revision-3", a11::search::IndexCoverage::kImmutable});
if (!indexed.status.ok()) return indexed.status;
auto snapshot = builder.Finish();
if (!snapshot.ok()) return snapshot.status();
auto candidates = snapshot->Select("contents");
```

Builders own IDs, keys and revision strings, never application objects or content.
One writer mutates a builder. `a11::search::TrigramSnapshot` supports concurrent
readers, shares unchanged posting lists and keeps old generations valid.
Applications synchronize replacement of their snapshot handles.

Trigram candidates require exact verification. `a11::search::Candidates::MayContain`
returns true for absent IDs, observed coverage and stale revisions. Only pinned
immutable revisions authorize exclusion. Native metadata is advisory and native
indexing produces observed coverage; Git blob OIDs and pinned editor revisions
can authorize pruning. Partially covered trees remain searchable. Supply the same
stable identity projection to indexing and search when provider IDs are absent.

`a11::search::IndexSource`, `a11::search::IndexFile` and
`a11::search::IndexFiles` commit complete documents at EOF. Failures preserve prior
documents. Final progress/completion callbacks can fail after commit; result
fields report that state. `a11::search::StreamIndexer` retains one bounded chunk
and extraction state across work allowances. Replenish its `a11::search::IndexWorkBudget`
and call Step again. No builder transaction stays open between calls.

An updater checks the base snapshot's storage and directory-copy work before
copying metadata. Quota failure leaves a failed builder whose status-returning
operations report the error; replenish and construct again. Final publication
also reserves directory-copy work.

Storage quotas use the accounting model documented on
`a11::search::TrigramSnapshot::memory_bytes`. Extraction, per-worker read storage,
discovery metadata, queue counts and old externally retained generations have
separate bounds. Equal immutable revisions reuse existing postings without
opening contents; completion events and progress report that reuse. Mutable
observed sources always read their current available bytes.
Work units charge coarse byte/key/posting/sort operations, not precise CPU time.
Deadlines and cancellation use `a11::io::Control`. A budgeted candidate selection
can return ResourceExhausted; tree search falls back to exact scanning.

`a11::search::TrigramSnapshot::Write` emits delta-coded, versioned, CRC32C-protected
snapshots without content. Read returns only a completely validated generation.
Checkpoint uses `a11::io::AtomicFile`, whose durable commit can report a parent
sync failure after replacement. Persistence is an index format, not a database
transaction or authenticity mechanism.

`a11::search::SortedIndex` retains caller-projected keys/IDs for equality, range
and prefix lookup. Borrowed key types retain their own lifetime contracts.
`a11::search::FuzzyLookup` performs bounded byte edit-distance/subsequence ranking
with explicit ASCII folding, workspace limits and coarse work budgets.

## Control execution and lifetimes

Synchronous byte operations create no scheduler. Tree operations share a
caller-owned `a11::BlockingPool`; work is admitted as bounded worker loops,
without a fiber/future per file. Discovery order uses the serial path, while
unordered mode permits parallel source scans. Result and progress callbacks
serialize, and all accepted tasks finish before return.

`a11::io::ExecuteFileBatch` parks fiber callers on a Thread event and uses one
scoped native pump on supplied blocking resources. Kernel completions and
cancellation wake the pump directly. Cancellation stops admission, requests
native cancellation where available and drains accepted work before releasing
borrowed buffers/files. Blocking fallback calls keep OS interruption limits.
`a11::BlockingPool::Execute` provides scoped offloading for other blocking work;
its waiting fiber drains accepted work even after cancellation.

The optional `a11::search_actions` target adapts operations to existing ports.
Hosts supply authorization-bound factories and retained execution resources.
`a11::sdk::search::LogTree` consumes only caller-authorized retained chunks, runs
outside the logging path and leaves payload retention/removal policy to the host.
No foundation depends on Actions, nodes, networking or Flow execution.

The [native usage guide](../guides/io-search.html) contains platform matrices,
configuration flags and API completion contracts. The
[adapter recipes](../guides/io-search-recipes.html) embed compiled examples of
short reads, segmented matches, stale-index verification and resumable work.
Examples `014-native-search`, `015-native-index` and `016-native-byte-recipes`
build directly against installed targets.


`a11::io_bytes` is a header-only subordinate target for `a11/io/bytes.h`.
An installed consumer can request `COMPONENTS io_bytes` and use ASCII checks,
endian output, alias-safe append and capacity detachment without discovering
Abseil, Boost, RE2 or Highway. Stateful I/O retains its ordinary A11 concurrency
dependencies. Flow tooling uses these inexpensive primitives without linking I/O.
