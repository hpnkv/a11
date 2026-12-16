# Search and process byte sources

## Architecture

`a11::io` provides borrowed byte spans, retained segmented storage through
`absl::Cord`, indexed borrowed segments, cursors, bounded record processing,
sequential and positioned I/O, descriptor ownership, explicit immutable-file
mapping, bounded transfers and incremental delimiter navigation.
`a11::search` provides reusable compiled literal and RE2 queries, incremental
literal matching, streaming record search, tree providers, native filesystem
search, and revision-aware trigram candidate indexes. Objects contribute stable
64-bit identifiers, revisions and projected bytes; the index owns no objects.

The component graph is `search -> io + blocking`, with both using Thread
and Abseil; search also uses
`a11::regex -> RE2`. The shared exception boundary implementation is extracted
from core into a small target. Neither library requires JSON, transports,
Actions, telemetry or Python. `A11_BUILD_RUNTIME=OFF` configures only these
foundations and their dependencies. Source lists remain beside each component;
targets and dependency edges remain in `cpp/CMakeLists.txt`.

Smaller use sites consume `io_bytes` for pure byte helpers, `io_read` for
synchronous accumulation/read storage, and `search_headers` for ordered key/ID
tables. These targets omit Thread. Flow language tooling uses their mechanisms;
Flow execution uses the full I/O and concurrency facilities where appropriate.

## Existing mechanisms and consumer evidence

Thread supplies fiber-aware synchronization, cancellation events, structured
fiber trees and a shared callback pool. `CallbackScheduler` and `InlinePump`
serve short, ready callback work; sustained file syscalls and CPU scans require
separate OS workers. A bounded blocking pool in `a11::blocking` uses Thread
synchronization without changing its cooperative scheduler. Searches borrow a
caller-owned executor, submit only
a bounded number of worker loops, and join every submitted loop before return.
Synchronous memory and file paths create no background work. Callbacks provide
backpressure directly. Concurrent searches share execution resources.

A11's internal regex wrapper already hides RE2, returns Abseil status and exposes
capture offsets. Its matching implementation is reused and extended with options
and an allocation-free whole-match path. Header-only UTF-8 utilities remain the
shared byte-navigation implementation. Existing chunk stores and transport
framing include application semantics and remain in their current components.

Whim (`../a11_ade/doc/storage-search.md`, `doc/responsive-search.md`, and
`doc/filesystem.md`) uses injected file/directory resources, 64 KiB document
pages, unsaved pieces, pinned read leases and explicit advisory observations.
The new sequential/positioned source and tree boundaries accept adapters over
those resources. Native filesystem paths are one adapter. Revisions supplied by
applications determine whether index pruning is valid; advisory native metadata
never becomes a snapshot guarantee.

## Ownership and execution contracts

`string_view` and `span<char>` borrow memory for the call. Segment views own
descriptors and prefix indexes and borrow backing bytes; cursors borrow their
view. Cord values retain immutable backing; `Subcord` retains allocations and
explicit copying detaches a
small long-lived slice. Mutable spans have exclusive caller-managed access;
sharing storage does not authorize mutation. External Cord storage uses Abseil's
external-storage releaser contract. No global buffer pool is introduced.

Sources report short reads and EOF separately from failures. A successful zero
read is EOF; an incremental producer blocks until data, terminal EOF or failure.
Positioned sources need no shared seek position. Each operation borrows its
sources, sink, callbacks, cancellation event and executor until return. Provider
implementations report status and must not throw. Adopted callbacks are wrapped
at the existing exception boundary. Cancellation is cooperative between bounded
read/compute units; portable blocking syscalls are not forcibly interrupted.
Deadlines, work bounds and successful result limits remain distinct outcomes.

Search results own identifiers and offsets. Record text and capture views borrow
the current callback's input. Per-source errors preserve provisional results and
mark coverage incomplete. A changed source cannot safely use an older index;
missing, stale and partial coverage falls back to exact scanning. Index snapshots
are immutable shared values, with independently published replacements.

## Algorithms and bounds

Contiguous scanning uses libc/standard-library discovery and prepared KMP for
incremental literals, with state retained across arbitrary input boundaries.
Record scans use `memchr`, retain only a split record, and reject records above
an explicit memory bound. RE2 operates on complete records or explicitly bounded
materialized input; arbitrary multiline streaming regex has no fixed-overlap
implementation. Zero-length matches advance by one UTF-8 sequence in text mode
and one byte in byte mode. Word boundaries are ASCII identifier boundaries;
RE2 case folding is Unicode in UTF-8 mode and Latin-1 in byte mode.

Trigrams use exact byte keys, unique sorted postings and smallest-posting-first
intersection. They select candidate documents, followed by exact verification.
Short patterns and case-insensitive queries use conservative scanning. Eligible
regex prefixes can select candidates and always require exact RE2 verification.
Index replacement publishes immutable snapshots; construction failure leaves
previous snapshots intact. Persistence uses a versioned, delta-coded stream
with bounded loading and CRC32C validation.

Native traversal is lazy, bounded by depth and entries, and excludes symlinks by
default. Native file opens reject special files. Hierarchical ignore rules and
include/exclude globs are policies of the filesystem prefab. Generic tree
providers use opaque identities and lazy child cursors. Native metadata remains
advisory during concurrent changes.

## Platform and feature matrix

| Facility | Linux | macOS | Windows |
|---|---|---|---|
| Memory, Cord, indexes, matching | portable C++20 | portable C++20 | portable C++20 |
| Positioned file access | pread/pwrite | pread/pwrite | overlapped ReadFile/WriteFile |
| Vectored file access | readv/writev | readv/writev | bounded scalar operations |
| Immutable and CPU shared mappings | mmap | mmap | section mappings |
| File-range transfer | runtime copy_file_range with fallback | buffered positioned ranges | buffered positioned ranges |
| Whole-file copy | reflink with fallback | clone with fallback | CopyFile2 with fallback |
| Raw file-to-socket transfer | sendfile | sendfile | TransmitFile |
| Bounded blocking workers | Thread | Thread | Thread platform support applies |
| Highway | default on supported toolchains | default on supported toolchains | default on supported toolchains |
| Native batch completion | runtime io_uring, eventfd wake | bounded positioned I/O workers | IOCP, cancellation packets |

Windows native sources have cross-compiler syntax validation, with no runtime
validation host. Full runtime availability follows Thread's platform support.
WebAssembly uses portable algorithms and available POSIX shims; this work has
no WebAssembly execution validation. The public guide contains feature flags
and the optional dependency matrix.

Mapping requires an explicit caller guarantee against truncation and incompatible
mutation for the entire retained lifetime. Ordinary search uses buffered reads.
Anonymous shared mappings provide storage and visibility, not interprocess locks.
Device coherence, TLS bypass, unrestricted remote filesystem Actions and a second
application stream runtime are outside these APIs.

## Validation and implementation sequence

1. Establish targets, ownership, source contracts and isolated configuration.
2. Implement scalar I/O, bounded records, transfers, navigation and tests.
3. Implement compiled matching, filesystem/tree search, bounded execution and
   differential tests against RE2 and intentionally compatible ripgrep modes.
4. Add revision-aware trigram snapshots, projected-object use and exact checks.
5. Measure optional acceleration and native transfers with scalar fallbacks.
6. Add native examples, install/source consumption checks and implementation
   results. Evaluate Actions after the base contracts have consumers.

Tests cover random segmentation, alias/lifetime behavior, partial/failing I/O,
large offsets, zero-length matches, cancellation, limits, source failures,
index replacement and stale coverage. Benchmarks use `a11_bench` and its shared
Recorder/Throughput/Latency metrics. Measurements distinguish setup, steady-state
scanning and index construction. Likely bottlenecks are storage latency, dense
result callbacks, regex record retention and posting memory. SIMD and mapping
remain optional; no throughput claim spans unmeasured hardware or cache states.

## References

- [Folly IOBuf](https://github.com/meta/folly/blob/main/folly/io/IOBuf.h):
  storage sharing and logical contents have separate lifetimes.
- [ripgrep searcher](https://github.com/BurntSushi/ripgrep/tree/master/crates/searcher):
  matching, record buffering, traversal and result sinks are separate mechanisms.
- [RE2 FilteredRE2](https://github.com/google/re2/blob/2025-11-05/re2/filtered_re2.h):
  extracted atoms require case-insensitive discovery and evaluation of the
  complete prefilter formula. Individual atoms are not independently mandatory.
  The implementation checks the public formula with no atoms and with each
  atom omitted. It chooses a proven mandatory atom, or conservatively admits
  any extracted atom. Discovery uses RE2 folding in the original encoding;
  exact verification uses the original complete record. Eligible queries also
  use exact common prefixes. Dense candidate batches bypass further filtering.
- [Highway](https://google.github.io/highway/en/master/quick_reference.html):
  target-specific vector code and runtime dispatch stay inside implementations.

## Optional shared-memory administration

`a11::io_shm` and `a11-shm-manager` provide an optional process-lifetime lease
service for named CPU memory. A manager creates names before clients map them,
tracks client connections and unlinks a region after its last lease disconnects
or releases it. Client crashes close their control connection. A mapped region
retains its client connection; dropping the public client does not release live
regions. Explicit attach acquires a lease before opening another process's name.

The service uses a private Unix-domain socket and same-user peer checks, bounds
clients, region count and total registered bytes, and runs independently of the
calling process. It is optional and absent from ordinary buffer and search paths.
Manager process failure is outside the lease guarantee; no durable database or
reboot persistence is claimed. Windows section objects already have kernel-managed
last-handle cleanup; a future named-section adapter can use handle duplication
and explicit access control without a POSIX unlink administrator.

[PyTorch's manager](https://github.com/pytorch/pytorch/blob/main/torch/lib/libshm/manager.cpp)
tracks named objects across client processes and cleans them after the client
group disconnects. A11's lease service applies that lifecycle pattern to native
byte regions with explicit resource bounds and Abseil errors.

## Persistent storage and integration

Persistent trigram snapshots use a versioned, bounded, checksummed binary stream
with delta-coded identifiers and trigrams. Loading builds a private generation
and publishes it only after integrity validation. File checkpoints replace a
same-directory temporary atomically; interrupted writes retain the old snapshot.
Typed key indexes retain projected identifiers and keys and support prefix and
bounded edit-distance lookup without adopting an object model.

Native asynchronous file batches borrow descriptors and spans for one structured
call. Linux io_uring, Windows completion ports and portable bounded workers share
completion records and drain accepted operations before returning. Cancellation
stops admission and requests native cancellation where supported; completion
still determines when a buffer can be released. Native transfer paths retain
partial progress and fall back only for capability rejection.

Git trees use a subordinate optional native adapter. Actions use another optional
target accepting caller-supplied source and tree factories. Registration grants
no native filesystem access. The adapter sends structured matches, issues and
progress through existing ports with their backpressure and cancellation rules.


## Index resource accounting

Builders cap resulting generation storage before a document mutation. Extractors
cap retained unique-key workspace before growth and preserve old document state
when a transaction fails. Shared replenishable work allowances charge once per
chunk or coarse sort/merge stage, independently of cancellation and deadlines.
StreamIndexer retains one pending chunk across work allowances, without holding
a builder transaction open. Parallel indexing uses per-worker extraction limits
and one shared allowance; index queries can fall back to exact scanning when
candidate-selection work or storage is unavailable. Accounting distinguishes
owned current generations, temporary workspaces and externally retained snapshots.
