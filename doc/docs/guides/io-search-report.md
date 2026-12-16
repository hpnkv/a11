# I/O and search implementation report

## Architecture and reuse

`a11::io` and `a11::search` provide independently installed C++20 components.
`A11_BUILD_RUNTIME=OFF` omits application dependency discovery and compilation;
`A11_BUILD_SEARCH=OFF` also omits RE2. Installed consumers request components
explicitly. `a11::io_bytes` contains pure inline byte operations and imposes no
link dependency. Fresh configurations, first-include header canaries and
relocated installed consumers exercise these boundaries.

`a11::io_read` adds header-only bounded accumulation and reusable read storage
with Abseil status and the callback exception boundary. `a11::search_headers`
adds immutable ordered key/ID tables. Both omit Thread. Flow execution uses
the I/O runtime where appropriate; separate language tooling uses these small
helpers for discovery and catalogue lookup. The budgeted `SortedIndex` reuses
the ordered table implementation.

I/O uses Abseil Cord for immutable retained storage, external ownership and
slices. Borrowed segmented views store descriptors and prefix ends; cursors
locate logarithmically and traverse without coalescing. Independent sequential,
positioned and sink interfaces permit application adapters without meaningless
operations. Bounded record/transfer pumps, sparse newline navigation, range
caches, owned native files, vectored access, atomic replacement, mappings and
shared CPU memory build on those capabilities. Mapping requires a stable extent;
ordinary mutable-file searches use buffered reads.

Search prepares reusable literal and RE2 queries. Literals up to 4096 bytes use
selected byte-pair filtering with a bounded verification allowance and KMP
fallback. Longer needles and short-read streaming use KMP. Regex acceleration
uses conservative exact prefixes or public FilteredRE2 atom formulas, with RE2
folding in the original encoding. Literal alternatives can use a small covering
set of byte anchors. Every candidate record receives complete exact verification
with unmodified RE2; dense candidates bypass further discovery. Direct RE2
remains the differential correctness reference.

The native content-search prefab combines lazy tree discovery, hierarchical
ignore/glob policies, binary handling, bounded parallel work, result modes,
offsets, optional lines/context, progress, limits and callbacks. TreeProvider
uses opaque identities and separate content access. MemoryTree, NativeTree and
optional GitTree demonstrate custom buffers, native files and Git revisions.
No external search executable or Rust runtime participates in execution.

Trigram snapshots retain document IDs, revisions, unique keys and sorted
postings, without owning source content. Updates share unchanged posting lists;
dirty bulk postings sort once at publication. Snapshot directories are copied
when constructing an updater. Candidate intersection starts with selective
postings and always requires exact verification. Only equal immutable revisions
permit pruning or unchanged-source reuse. Observed native metadata, stale
revisions and missing coverage fall back to reading.

IndexSource, IndexFile, IndexTree, IndexFiles and StreamIndexer provide indexing
prefabs. Source transactions commit at EOF; failed reads preserve prior content.
Tree indexing reuses worker extraction storage and serializes publication.
Immutable unchanged sources skip opening and report `reused`; removals require
an explicitly supplied previous ID set and a complete error-free traversal.
StreamIndexer retains one pending chunk and extraction state across replenished
work allowances. Typed SortedIndex projections and bounded fuzzy lookup retain
caller IDs/keys without an application value model.

The v2 persistent index uses canonical varints, delta-coded IDs/keys, explicit
coverage, CRC32C and a completion marker. Readers accept v1 and v2, reject
truncation/corruption/trailing bytes and publish only validated generations.
Atomic checkpoints preserve the prior destination on failure. This format stores
candidate metadata rather than exact match positions or source contents.

## Execution, ownership and budgets

`a11::blocking` supplies bounded caller-owned OS workers using Thread mutexes
and condition variables. It isolates sustained CPU/blocking filesystem work
from cooperative workers. Search submits bounded worker loops, not one future
or fiber per source. Callbacks execute serially with backpressure; accepted work
is joined before borrowed buffers/providers expire. Nested calls on the same
blocking worker execute inline. Callers retain pools through operation lifetime.

Native batches park A11 fibers on Thread events while a scoped worker pumps
io_uring or IOCP completions. Linux eventfd/readiness and Windows completion
ports wake directly; cancellation signals native wake mechanisms, stops admission
and drains accepted operations before releasing resources. Portable blocking
syscalls can delay cancellation. Synchronous memory operations start no workers.

Control composes existing Thread cancellation/events and Abseil deadlines.
Work allowances count coarse bytes, key/posting visits and sorting units, not
CPU nanoseconds. Index budgets distinguish storage, extraction workspace,
per-worker buffering, discovery metadata and computation. Reservations precede
allocation or mutation. Documented memory accounting excludes allocator overhead,
caller-owned contents and separately retained old generations; it is not an RSS
limit. Work exhaustion can resume StreamIndexer; other errors terminate it.

Callback adoption uses the existing exception boundary, extracted into a small
independent target. Public interfaces return Abseil statuses and compile with
exceptions disabled. No Actions, Sessions, AsyncNodes or streaming runtime enter
the foundational dependency graph.

## Platform facilities

| Facility | Linux | macOS | Windows | Portable fallback |
|---|---|---|---|---|
| Positioned/vectored access | pread/pwrite, readv/writev | pread/pwrite, readv/writev | overlapped ReadFile/WriteFile; bounded vectors | capability-specific errors |
| Native completion batches | io_uring when headers/kernel permit | bounded positioned worker batch | IOCP, cancellation draining | inline/shared BlockingPool |
| File transfer | clone, copy_file_range, sendfile | clone, sendfile | dynamic CopyFile2, TransmitFile | bounded positioned copy |
| Mapping/shared CPU memory | mmap, memfd and extent seals | mmap, POSIX shared memory | file/anonymous sections and duplicated handles | explicit unsupported status |
| Byte acceleration | Highway runtime targets | Highway runtime targets | Highway on supported compilers | scalar/compiler-vectorized loops |
| Shared-memory manager | optional same-user service | optional same-user service | kernel handle lifetime | separate optional component |

Highway 1.3.0 and supported optimizations are enabled by default, with opt-outs
and compiler/OS gating. Hardware vector types stay private. Linux probes the
required io_uring ABI at configuration and handles runtime rejection. Optimized
file/socket paths are selected only for eligible operations; they do not bypass
TLS, integrity observers or transformations. Protected-page tests cover SIMD
tails and unaligned spans. ARM masking selects the measured faster portable loop.

The optional `a11::io_shm` and `a11-shm-manager` administer named region leases
across processes. Same-user connections, a private socket, page-rounded limits
and disconnect cleanup bound ownership. The manager remains outside ordinary
I/O calls and has no automatic global process registry. Its event wait wakes
on cancellation directly. Administration survives client exit while another
lease remains; manager SIGKILL/reboot recovery has no durable journal.
Windows shared-memory capability transfer uses DuplicateHandle and explicit
receiver ownership. Device/DMA coherence and interprocess mutation locks remain
caller responsibilities.

## Measurements

Native a11_bench rows and environment metadata reside in `bench/runs/`.
Apple M5 Max uses Apple clang 21; native x86-64 Linux uses an i7-12700K,
Ubuntu 24.04 and GCC 13.3. Builds use C++20 RelWithDebInfo (`-O2`), pinned
Abseil 20260526.0, RE2 2025-11-05, Highway 1.3.0 and libgit2 1.9.7.
Warm-cache results describe memory/cache-resident processing, not cold storage
or durability throughput. Consumer before/after binaries and artifacts are
preserved without resetting or committing the working tree.

The 4,259,906-byte memory corpus has 65,536 records. Initial same-workload
portable/Highway comparisons yield these rounded warm-memory GiB/s rates:

| Workload | M5 portable | M5 Highway | Linux portable | Linux Highway |
|---|---:|---:|---:|---:|
| Byte counting | 8.2 | 50.6 | 4.4 | 61.2 |
| Sparse literal count | 3.0 | 17.1 | 2.6 | 19.5 |
| Direct RE2 sparse count | 0.85 | 0.85 | 0.82 | 0.80 |
| Prefix-filtered RE2 sparse count | 2.3 | 13.2 | 1.8 | 16.1 |

Dense regex matching stays around 0.4–0.5 GiB/s; exact verification remains.
A corpus of 64 files and 68,158,464 bytes contains 1,024 exact matches. Initial
warm native count rates are about 6 GiB/s inline and 18 GiB/s with four workers
on M5 Max. A separate eight-run median process comparison, including startup,
measures 18.4 ms inline, 14.1 ms with four workers and 13.1 ms for ripgrep with
four threads. Library-resource reuse and CLI startup are separate measurements.

The expanded index benchmark records 998,544 accounted storage bytes and 65,999
serialized bytes for 1,000 tiny documents. In the final macOS sample, rebuilding
the descending-ID tree takes 2.49 ms inline and 9.39 ms with four workers;
reusing immutable revisions takes 0.118 ms and reads zero content bytes.
Linux unchanged reuse takes 0.143 ms. Parallel coordination loses on tiny inputs;
parallelism is caller-selected and useful at larger source granularity.

The native Linux positioned-batch row actually selects io_uring. Including ring
creation/teardown, this warm 4.26 MB batch takes 184 us versus 150 us for the
portable path. Native submission is a capability with lifecycle costs, not a
promise of higher warm-cache throughput. BatchBackend::kPortable remains an
explicit override; cold-storage benefit is not established by these samples.

The resumable 4,096-work-unit stream slices have final p50/p99 of approximately
9.46/40.5 us on macOS and 9.28/14.1 us on Linux. First-result p50 is 1.08 us
and 0.63 us with a hit in the first record. These figures exclude query
compilation and do not predict latency for a distant match. See
`IO_AND_SEARCH_IN_A11.md` for repeated consumer measurements, CPU/context-switch
observations, cross-host networking and rejected integrations.

Cold-cache storage, per-allocation tracing, precise peak RSS, high-latency remote
providers and sustained background/foreground scheduling require additional
workload-specific measurements. No universal throughput claim follows from the
present cache-resident corpora.

## Validation and compatibility

- All 24 macOS native CTest targets and all 20 native Linux targets pass,
  including existing Thread, networking, Flow and Action tests.
- Foundational I/O/search, shared-memory and Git suites pass ASan/UBSan.
  Full-runtime core, Flow, filesystem Actions, search Actions and I/O/search
  targets also pass ASan/UBSan. An earlier unrelated full Thread sanitizer run
  reports the existing stack walker issue in `stack_walk.cc:155` during
  FiberIntrospectTest.SnapshotIsSafeWhileFibersChurn.
- Scalar-only search and Thread configurations pass. Accelerated tests compare
  reference byte operations, random segmentation and protected-page tails.
- MinGW GCC 13 C++20 syntax checks cover 22 Windows/generic I/O/search/Git
  translation units with exceptions disabled. Windows execution and complete
  A11/Thread integration remain unvalidated; no Windows host is available.
  WebAssembly runtime validation is also unavailable.
- Tests cover ownership/slices, aliasing, empty/long records, short/zero progress,
  callback exceptions, native cancellation draining, immutable mappings, shared
  handles, broken pipes, cache invalidation and atomic publication.
- Search tests compare direct/accelerated RE2, contiguous/segmented input and
  indexed/exhaustive results. Index tests cover stale/partial/observed coverage,
  corruption/truncation, concurrent snapshots, transaction failures, storage/
  workspace/work exhaustion and resumable extraction.
- The native prefab passes 18 compatible ripgrep offset/count comparisons.
  Native and synthetic tree tests exercise filters, cycles and missing sources;
  Git tests cover loose and packed objects.
- Independent first-include public headers compile without exceptions. Fresh
  foundations-only and I/O-only builds omit unrelated discovery; relocated
  installed search, I/O and pure-header consumers pass. The full package smoke
  test and standalone native index example pass.
- Doxygen builds the native guide and header reference. Existing diagnostics
  outside the new I/O/search headers remain. Configured clang-tidy checks run
  over foundation and consumer changes; new move/cleanup findings are resolved.
- Full Python validation records 2,132 passed, 58 skipped, one xfailed and one
  unchanged Session test failure: it expects two dispatch-error fragments where
  the current native Session emits three. No Session code changes in this work.


A native Linux stress repeat intermittently fails the unchanged
`SessionTest.DispatchRejectionClosesMappedOutputsAndCompletionStorage` assertion
at `session_test.cc:441` (one retained client node instead of zero). The full
20-target suite passes on rerun; 100 isolated repetitions expose the failure.
The preserved pre-integration macOS baseline passes 1,000 repetitions, which
does not establish its Linux baseline behavior. Attribution remains unresolved;
no Session implementation or test changes are made. This limits a blanket
concurrency-clean claim for the repository.

## Integration and limits

The separate `a11::search_actions` target provides capability-authorized content/
tree search and indexing, range reads, transfers and structured output. Hosts
supply source/tree/sink factories and shared blocking resources; no unrestricted
filesystem service is registered. LogTree adapts an authorized retained log set
outside the logging path, with stable caller IDs, metadata selection and bounded
adapter metadata. Flow, HTTP, framing, log parsing and MessagePack integrations
are described with compatibility contracts in `IO_AND_SEARCH_IN_A11.md`.

The public facilities support Whim-like unsaved/segmented buffers, workspace and
Git searches, incremental indexing, large-file navigation and unavailable-source
reporting through native adapters. Whim is not a build dependency. Remote retry,
authorization, revision pinning and cache policy remain with the host.

Limits include bounded materialization for arbitrary regex records/multiline
input, conservative record filters, uncompressed in-memory postings,
copying snapshot directories on updater construction and a documented subset
of Git ignore semantics. Native symlinks are skipped. Persistent indexes are
versioned snapshots, not a database/WAL. Kernel zero-copy is operation-specific;
shared ownership supplies no mutation safety. These contracts are explicit in
public headers and the native guide.

## Unindexed scan measurements

The follow-up scan experiments reuse worker buffers, omit unused position
accounting, extend bounded byte-pair discovery to 4096-byte literals, prepare
small covering byte sets for literal alternatives, and use public FilteredRE2
atoms for eligible regexes. Native unordered traversal distributes independent
top-level subtrees through the caller's existing bounded worker pool. Generic
tree discovery remains serialized.

Three alternating native runs compare equal byte and result counts. On the
1 MiB sparse synthetic stream, a 64-byte literal improves 778 → 48 µs on macOS
and 243 → 52 µs on Linux. Prepared `.*needle[0-9]+` scans improve 1762 → 293 µs
and 1541 → 387 µs respectively. A Linux small-file tree improves 19.66 → 6.34 ms
with four workers. Allocation sampling records substantially less C++ allocation
traffic with worker scratch reuse. Regex preparation costs more, and explicitly
parallel cheap memory sources can remain slower than inline execution.

The warm 68 MB process comparison gives 3.51 ms for four-worker A11 and 4.99 ms
for ripgrep on Linux; ripgrep leads on macOS, 10.88 versus 13.53 ms. Both count
1024 matches. Startup is included, and A11's aggregate count differs in output
shape from ripgrep's per-file counts. These measurements establish workload
results rather than a general performance ranking. Raw artifacts are in
`bench/runs/reference-a11-search-*`; `IO_AND_SEARCH_IN_A11.md` records fixtures,
compiler/dependency versions, preparation costs, scalar results, syscall
diagnostics, compatibility checks and remaining workload limits.
