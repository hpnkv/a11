# I/O and search in A11 consumers

This report tracks native consumer integrations alongside the foundational
`a11::io` and `a11::search` implementation. Raw benchmark-run artifacts remain local. Unrelated working-tree changes
remain in place.

## Investigation and compatibility contracts

The foundational libraries provide descriptor ownership, bounded pumps,
atomic destinations, retained and borrowed buffers, prepared matching,
revision-aware indexes and caller-owned execution resources. Integration
depends on those mechanisms; neither foundation depends on its consumers.

| Consumer | Existing mechanism and proposed investigation | Contract |
|---|---|---|
| Flow filesystem Actions | POSIX descriptor wrapper, explicit read/write loops, line splitter, sibling temporary files; measure scanning and transfer costs before choosing replacements | Capability checks, canonical containment, symlinks, metadata, append/offset/length behavior, port finality and backpressure |
| HTTP downloads | Streaming HTTP fetch callback, SHA-1 observer, buffered C++ streams, PID-named temporary | Cache hit rules and SHA-1 stay unchanged; independent concurrent downloads need exclusive temporaries and atomic publication |
| WebSocket/channel framing | Specialized parser, owned strings, suffix framing, bounded out-of-order reassembler | Wire bytes, duplicate/error behavior, ordering, bounds and event-loop ownership |
| Action logs | Borrowed chunk metadata, lazy output creation, case-insensitive level parsing | Levels, provenance, serialization, filtering and finality; optional indexes use caller-authorized retained records |
| Flow tooling | Per-line byte/UTF-16 offsets, catalogue and native language services | One parser/resolver; identical diagnostics, source ranges and envelopes; `flow_lang` keeps its lightweight dependency graph |

The baseline download temporary name includes only the PID and destination.
Concurrent requests in the same process can therefore open the same temporary.
An exclusive same-directory `io::AtomicFile` addresses that ownership race.
Digest verification must finish before publication. TLS, redirects and HTTP
stream processing stay in the existing fetch implementation.

The existing WebSocket parser already transfers a complete owned frame buffer
when possible. Replacing it wholesale with a generic stream adds no established
benefit. Packet reassembly, long-line navigation and repeated metadata lookup
have distinct workloads and receive separate measurements.

## Baseline and methodology

The pre-integration native benchmark executable is preserved at
`/tmp/a11-consumer-baseline/a11_bench`. Additional benchmark coverage is built
before consumer changes; its executable and raw JSON are preserved separately.
No reset, stash or commit is used to obtain a baseline.

Measurements use the native `a11_bench` Recorder and its throughput/latency
formats. Runs retain byte counts, match counts, integrity work, configuration,
compiler, dependency versions and host information. Warm memory and warm file
cache results are labelled separately from network measurements. Repeated runs
establish variation before a difference is described as an improvement.

Linux validation uses the authorized native host `helena@192.168.1.209`, an
isolated task build tree and task-owned ports. Windows has syntax validation
but no available runtime host. Results never imply unavailable platform tests.

## Implementation and validation status

All five consumer areas and MessagePack have implemented changes, focused
regression coverage and native measurements. The foundational implementation
report is `doc/docs/guides/io-search-report.md`; public usage appears in
`doc/docs/guides/io-search.md` and `doc/cpp/io-search.md`. Neither library depends
on its consumers. Raw benchmark-run artifacts remain outside the release commit.

## Implemented consumer changes

- Flow's shared `LineSplitter` uses header-only `io::RecordBuffer`. Complete
  records borrow the current chunk; split records retain only their accumulated
  bytes. Each incoming chunk is searched once. CR stripping, trailing partial
  lines, empty lines, finality, encoding and Sink backpressure remain in the
  existing adapter. Filesystem policies can supply a shared `BlockingPool` to
  isolate whole blocking handlers; the existing execution path remains the
  default. Authorization/path handling, append/write modes and native copying
  are unchanged.
- Downloads use `io::AtomicFile` with exclusive sibling names and publish only
  after existing SHA-1 verification. Creation retains `0666 & umask` behavior;
  publication remains non-durable as before. Redirect/TLS/fetch processing,
  cache decisions, SHA-1 and progress remain in the existing code. Optional
  caller-owned blocking resources isolate cache reads, hashing and file writes.
- WebSocket masking uses `io::XorMask`, with exact tails, unaligned spans and
  continuation offsets. x86 uses Highway for large spans; ARM keeps the faster
  compiler-vectorized portable loop measured here. The protocol parser, transport
  state machines and wire suffixes remain in place. Owned packet parsing detaches
  excessive unused receive capacity before retaining a small payload.
- Log-level parsing avoids constructing a normalized string. The optional
  `LogTree` adapter receives an explicitly authorized retained set of immutable
  chunks and shares their payload backing. It does no work in Action::Log and
  observes no process sink. Caller IDs/revisions, metadata selection, bounded
  adapter metadata, explicit retention and ordinary stale/partial index fallback
  preserve the underlying reader's visibility boundary.
- Flow position indexes record ASCII lines and use arithmetic on those lines;
  mixed/malformed input keeps the existing UTF-8 stepping semantics. This adds
  no link dependency to `flow_lang`. The shared ASCII test is header-only.
- MessagePack integer output uses header-only bulk endian append. String/binary
  fields use alias-safe prefixed append: an input view can borrow the output
  even when growth reallocates it. Encoded markers, lengths, integer widths,
  field order and decoder errors remain unchanged.

## Final benchmark methodology and results

The benchmark-only coverage is shared by baseline and updated binaries. The
preserved optimized macOS baseline is
`/tmp/a11-consumer-baseline/release/bench/a11_bench`; its library sources are a
pre-integration snapshot. The native Linux baseline is
`/home/helena/a11-io-search.XG1A8P/consumer-baseline/a11_bench-before`.
Updated binaries use separate build outputs. Baselines are retained; the source
working tree is never reset or stashed to construct a baseline.

Both hosts use C++20 RelWithDebInfo (`-O2`) and the system allocator. macOS uses
Apple M5 Max, 128 GiB RAM, Darwin 25.3 and Apple clang 21. Linux uses i7-12700K,
Ubuntu 24.04 and GCC 13.3. Dependencies include Abseil 20260526.0,
RE2 2025-11-05, Highway 1.3.0 and libgit2 1.9.7. JSON records compiler,
architecture, OS/release and runtime. No system configuration is changed.

Three final alternating baseline/updated consumer runs per host use `--scale 3`.
The workload uses warm memory/filesystem cache, 4 MiB files and the same record,
byte and integrity work. Download comparison includes SHA-1 verification on both
sides. Each throughput batch records process CPU time and context switches;
position lookups record p50/p90/p99 latency. Process CPU includes the server in
loopback runs. Per-allocation counts and syscall tracing are not measured.

Raw final rows:

- `bench/runs/reference-a11-consumers-{before,after}-final-mac-{1,2,3}.json`
- `bench/runs/reference-a11-consumers-{before,after}-linux-{1,2,3}.json`
- Earlier macOS repetitions remain as `reference-a11-consumers-*-mac-*.json`.

| Workload | macOS before → after median | Linux before → after median |
|---|---:|---:|
| Read one 4 MiB line through Flow | 3.825 → 1.745 ms | 12.454 → 10.396 ms |
| Read 4 MiB bytes through Flow | 1.461 → 1.490 ms | 1.094 → 1.164 ms |
| 100 typed integer/binary MessagePack pairs | 2.501 → 1.740 us | 2.232 → 1.901 us |
| Parse lowercase info | 5.53 → 2.80 ns | 12.35 → 6.47 ns |
| Parse uppercase WARNING | 16.03 → 8.63 ns | 13.32 → 11.29 ns |
| Verified 4 MiB HTTP/2 loopback download | 12.328 → 7.622 ms | 3.869 → 3.873 ms |

The long-record workload improves about 2.19x on macOS and 1.20x on Linux;
MessagePack improves about 1.44x and 1.17x. Byte-only Flow shows no improvement:
the macOS difference is small, and Linux records about 6% additional elapsed
time in these runs. Its native read/output loop remains unchanged; the retained
changes provide shared descriptor ownership and optional workload isolation.
This is a measured limitation, not a throughput claim.

The macOS download ranges are 10.040–12.703 ms before and 5.960–7.817 ms after.
Linux before/after ranges overlap (3.828–3.876 and 3.802–3.931 ms). The atomic
sink removes the concurrent-publication race independently of throughput.
SHA-1 cache reads and channel reassembly show no material improvement. Invalid
log-level handling also shows no established gain. The common `info` fast path
resolves the earlier small regression; mixed-case/error semantics remain tested.

64 KiB ASCII-line UTF-16 lookup changes from approximately 31.4 us median on
macOS and 20.1 us on Linux to below 42 ns and approximately 29 ns respectively.
macOS timing resolution is about 42 ns: zero-valued samples mean below that
resolution, not zero work. Small position lookups approach timing overhead.
Non-ASCII/malformed conversion retains its original stepping path and tests.

### Byte acceleration and index measurements

Linux masking compares the same portable loop with Highway: warm 64 KiB spans
measure approximately 27,271 versus 77,859 MiB/s, and 4.26 MB spans 21,214
versus 35,560 MiB/s in the initial backend experiment. Apple Silicon favors the
compiler-vectorized portable loop (approximately 123,626 versus 64,501 MiB/s at
64 KiB). Default ARM masking retains portable code; x86 selects Highway for
large spans. These are cache-resident microbenchmarks, not network bandwidth.
Protected-page and scalar-Highway-target tests verify accessible tails and key
continuation. Final native Linux I/O rows are
`reference-io-search-io-final-linux.json`. They confirm actual io_uring selection
and also expose its lifecycle cost: the warm 4.26 MB batch takes 184 us versus
150 us through portable positioned reads. Native submission remains available
with an explicit portable override; these samples establish no cold-storage
speedup.

A 1,000-document index accounts 998,544 storage bytes and serializes to 65,999
bytes. In the final macOS sample, tree rebuild takes 2.49 ms inline and 9.39 ms
with four workers; unchanged immutable revisions reuse postings in 0.118 ms,
read zero bytes and retain exact coverage. Linux unchanged reuse takes 0.143 ms.
The repeated-update speedup depends on the provider's immutable revision promise;
native mutable files never skip reads based on advisory metadata. Tiny-source
parallel indexing loses to inline work, so worker selection remains explicit.

Resumable stream-index steps with a 4,096-unit allowance have p50/p99 of
9.46/40.5 us on macOS and 9.28/14.1 us on Linux in final samples. These are
coarse work allowances, not portable CPU-time enforcement. Storage, extraction,
per-worker input and discovery metadata have independent accounting budgets.
Raw samples appear in `reference-io-search-index-final-mac.json` and
`reference-io-search-search-final-linux.json`.

### Cross-host HTTP and WebSocket/channel workloads

A task-owned native Linux peer serves generated 4 MiB bodies and native
WebSocket wire-message credits. Client benchmarks retain the same SHA-1,
framing, payload sizes, result counts and pipeline window. Baseline and updated
macOS clients use the same running peer. Task-owned listeners and SSH forwarding
processes are closed after measurement.

Direct client attempts return EHOSTUNREACH in one direction and a bounded HTTP
probe times out in the other; localhost HTTP on the same peer succeeds. A fiber
report from the blocked-probe reproduction contains zero live fibers. No network
configuration or existing service is changed. Cross-host measurements therefore
use explicitly labelled SSH TCP forwarding and include its encryption/latency.
They do not establish raw-LAN throughput or attribute that limitation to A11.

With OS network permission granted to a11_bench_peer, a direct native Linux
client reaches the macOS peer. A bounded HTTP probe returns 200 and all
4,194,304 bytes. Direct HTTP and WebSocket/channel benchmark pairs use the same
running macOS peer, generated data, SHA-1 verification and 32-message window.
The consumer suite uses --scale 0.3 and wire uses --scale 0.01. The peer closes
after measurement; no SSH tunnel participates in these direct runs.

The direct single-pair samples are
`reference-a11-{consumers,wire}-{before,after}-direct-linux-to-mac.json`.
Verified 4 MiB HTTP downloads take 108.6/120.6 ms before/after. WebSocket p50
round trips are 3.71/3.52 ms at 64 bytes, 4.00/4.05 ms at 4 KiB and 6.55/6.50 ms
at 64 KiB. Pipelined 64 KiB throughput is 115.9/90.7 MiB/s. Tail latency varies
substantially in this short network sample; these measurements establish direct
interoperability and retain the observed differences without establishing a
network speedup or a stable regression estimate.

`reference-a11-consumers-{before,after}-mac-to-linux-ssh.json` records roughly
70.0/75.5 ms per verified 4 MiB download. Native WebSocket/channel rows in
`reference-a11-wire-{before,after}-mac-to-linux-ssh.json` record about 4.2 ms
p50 for 64-byte round trips, 6.3 ms for 4 KiB and 7.7/8.2 ms for 64 KiB.
Pipelined 64 KiB throughput is 76.6/72.0 MiB/s. These single cross-host samples
show no speedup; connection/tunnel costs dominate. Loopback and byte-backend
measurements isolate different costs and are reported separately.

## Rejected approaches and preserved mechanisms

- Explicit Highway masking on ARM loses to the compiler-vectorized portable
  loop. ARM default dispatch retains the portable implementation.
- A Cord/segmented rewrite of the specialized WebSocket parser has no measured
  justification. Whole-buffer moves, existing state machines, pending-byte
  accounting and wire framing stay in place. Excess unused receive capacity is
  detached only beyond the documented size/slack threshold.
- Flow copying retains metadata/permission and containment behavior. Native
  cloning is not substituted for an existing operation with different semantics.
- MessagePack retains its contiguous writer and borrowed binary decoder.
  General Cord materialization or per-field SIMD dispatch adds costs to small
  fields without an established benefit. Inline endian/alias-safe append shares
  concrete work without adding an I/O link dependency to serialization.
- The segmented source already uses one Cursor per positioned read, followed
  by sequential segment traversal. A persistent-cursor refactor has no measured
  justification. `segmented_source_read` adds 17/4,096-byte segmentation coverage
  without changing this implementation; its baseline artifact is retained.
- Thread sleeps and readiness polling intervals are not completion mechanisms.
  Native waits use actual readiness/completion and explicit cancellation wakeups.
- Action log indexing remains an optional authorized adapter outside Action::Log.
  Automatic critical-path indexing has no measured justification.

## Compatibility and correctness validation

The full macOS native suite passes all 24 CTest targets; native Linux passes
all 20. This includes existing filesystem policy, Flow, HTTP/TLS, WebSocket,
channel, logging, MessagePack and concurrency tests. The fresh scalar-only
foundation build passes all four targets, including Thread tests. Optimized and
fallback implementations retain the same public contracts.

Focused ASan/UBSan runs pass core, Flow, Flow filesystem Actions, search Actions
and I/O/search, plus separate shared-memory/Git suites. The new cancellation
batch test fixes its own repeated notification during completion draining;
accepted completions still reach the callback after a cancellation request.
An earlier full Thread sanitizer run reports an existing parked-stack walker
issue at `stack_walk.cc:155`; that unrelated implementation is unchanged.

Additional regression coverage includes:

- Concurrent downloads to one cache destination; independent temporary cleanup;
  digest mismatch/truncation; unavailable cache metadata returned as a status
  through nonthrowing filesystem overloads; cancellation during an idle response
  using a supplied blocking pool; draining work before borrowed state expires.
- Future completion-case registration races and cancellation selection without
  polling or an extra waiter fiber. Fetch cancellation closes its active client.
- Long Flow records split into small chunks, caller-owned blocking execution,
  native path/offset/append policy, errors, backpressure and output finality.
- Random byte/record segmentation, scalar/accelerated masking offsets, protected
  pages, aliased MessagePack fields and mixed/malformed UTF-8 positioning.
- Authorized/stale/filtered log trees, bounded metadata, tree-index Action output
  round trips and additive progress fields. Cancellation registration handles a
  callback racing the initial cancelled-state check idempotently.
- Memory/work limits before copying a base index directory or mutating documents,
  worker/discovery bounds, partial coverage, immutable reuse, resumable
  extraction and persistent-index integrity.

The complete Python run records 2,132 passed, 58 skipped, one xfailed and one
failure, identical to the recorded baseline:
`test_default_stream_reports_action_dispatch_failure_without_abort` expects two
fragments where native Session emits three. Session code and that test are
unchanged. No blanket Python-pass claim is made.

Fresh foundations builds disable OpenSSL, JSON, uvw and telemetry discovery.
The I/O-only configuration additionally disables RE2. Benchmark targets are
disabled for that discovery check; the native benchmark harness uses JSON for
result reporting. Relocated external search,
I/O and `io_bytes` consumers pass, as do the full static-package installation
smoke test and standalone native index example. Public headers compile as first
includes with exceptions disabled. Flow tooling links the pure byte-header
target without acquiring I/O, Thread or network dependencies.

Doxygen generates the native guide/reference; no warnings originate in the new
I/O/search headers. Existing unrelated warnings remain. clang-format and the
configured clang-tidy checks run over the changes; meaningful new move/ownership
findings are resolved. Windows/generic sources pass MinGW GCC 13 syntax checks
for 22 translation units. Windows and WebAssembly runtime tests are unavailable;
no execution result is claimed for those platforms.


A native Linux stress repeat intermittently fails the unchanged
`SessionTest.DispatchRejectionClosesMappedOutputsAndCompletionStorage` assertion
at `session_test.cc:441` (one retained client node instead of zero). The full
20-target suite passes on rerun; 100 isolated repetitions expose the failure.
The preserved pre-integration macOS baseline passes 1,000 repetitions, which
does not establish its Linux baseline behavior. Attribution remains unresolved;
no Session implementation or test changes are made. This limits a blanket
concurrency-clean claim for the repository.

## Final implementation status

The foundations, content-search prefab, indexing prefabs/budgets, persistent
snapshots, typed projections/tree providers, native completion/transfer paths,
optional shared-memory administration and thin capability-based Actions layer
are implemented. All requested consumer areas have concrete changes and tests.
Public headers, direct-consumption guides and examples document ownership,
capabilities, completion, consistency and resource limits.

Remaining limitations are explicit: arbitrary streaming regex requires bounded
records/materialization, snapshots copy updater directories, postings remain
uncompressed in memory, shared-memory administration has no reboot journal, and
Windows full-runtime validation requires a host. Remote retry/authorization,
device coherence and application revision pinning remain host policies. Cold
storage, precise allocation accounting and sustained workload-specific fairness
need additional measurements; the reports make no claim for those workloads.

## Additional consumers investigated

These candidates extend the initial integrations. The table records their
investigation and compatibility boundaries; measured implementation outcomes
for blobs, SSE, pipes, discovery and catalogues follow below.

| Priority | Consumer and current evidence | Suitable reuse and compatibility boundary |
|---|---|---|
| 1 | SQLite external blobs: sqlite_database.cc WriteBlob duplicates exclusive temporary creation, a short-write loop, file fsync, rename and parent fsync; ReadBlob constructs a whole string with stream iterators | AtomicFile and bounded reads share failure/cleanup mechanisms. Preserve blob-before-row durability, transaction rollback, UUID references, DataLoss errors and orphan grace periods. Range access is additive because existing ChunkStore reads return complete fragments. |
| 2 | SSE receive framing: http_sse_wire_stream.cc copies each line and erases consumed prefixes; the outbound framed request compacts accumulated bytes | RecordBuffer borrows complete lines and retains split records. Preserve CRLF, multiline data fields, comments, terminal events, EOF handling, size limits, cancellation and existing event-loop ownership. Keep the HTTP state machines. |
| 3 | Process pipes: process/internal/pipe.cc allocates a char array for each libuv read, then copies it into the returned string | Reusable/retained backing can remove an allocation and copy through an additive buffer-read path. Preserve the current string API, one-pending-read/write limits, EOF/error semantics and native callback resource lifetime. |
| 4 | Workspace Action discovery reads candidate source files on each scan; Catalogue::Action/Type scan vectors and completions iterate names | Reusable traversal/revision metadata, bounded index construction and projected name indexes can serve repeated scans and large catalogues. Existing discovery/parser/resolver judgments stay authoritative; heavyweight integration belongs outside flow_lang. Small exact lookups may only need a hash map. |
| 5 | Stored byte outputs and retained stream history already expose sequence/arrival identities, metadata and explicit removal | Optional Source/TreeProvider adapters can index byte chunks incrementally under work/memory budgets. Preserve reader authorization, revision identity, clear/forget/expiry and partial coverage. Native object chunks retain their in-process fast path. |
| 6 | LLM context line encoding copies each line before comparing it with the previous line | Borrowed record views can copy only when emitting a new run; byte scanners may help large text transforms. Measure against the existing bounded loops. Preserve byte-reversible envelopes, JSON lexemes, duplicate keys, validation and expansion limits. |

The follow-up baseline covers blob sizes with matching fsync modes, fragmented
SSE and long events, pipe output, tiny/large catalogues and workspace scans.
Catalogue construction and repeated lookup have separate measurements.

The audio callback's SampleRing is already bounded, preallocated and lock-free.
General shared ownership or scheduling in that callback adds no established
benefit. Audio model downloads inherit the implemented HTTP improvements;
offline asset access can use I/O independently of the real-time sample path.

## Measured adoption experiments: blobs, SSE, pipes and Flow metadata

The follow-up scope tests the five remaining consumers against preserved native
baseline executables. The adoption benchmark suite measures the existing public
or internal operation, including matching byte/result counts. It covers empty,
4 KiB and 4 MiB blob reads/publication with file and directory fsync; 64-byte,
4 KiB and 64 KiB pipe exchanges; small and large catalogue construction/lookup;
128-file discovery with 1/64 KiB sources; and SSE batches/long events over
loopback HTTP/2. Allocation sampling is separate from timing samples.

The experiments preserve blob UUIDs, durable blob-before-row publication,
rollback cleanup and DataLoss statuses. SSE keeps its transport state machines,
CRLF/multiline/comment/EOF behavior and direct readiness notifications. Pipe
storage remains owned by the libuv endpoint until accepted callbacks finish.
Discovery preserves its parser, ordering, counters, skip policy and limits.
Catalogue lookups preserve duplicate/alias precedence and copy/move lifetimes.

Candidate changes reuse bounded contiguous accumulation, record framing and
prepared ordered lookup. Header-only computational/storage primitives keep Flow
language tooling independent of I/O workers, network stacks and Actions. Each
candidate receives repeated before/after measurements and regression tests;
changes with no repeatable benefit are removed while retaining their benchmark
coverage and recorded outcome. Production sources under experiment are backed
up under /tmp/a11-adoption-20261215 without resetting or stashing the working tree.

### Retained mechanisms and compatibility

- SQLite blob reads adopt the existing symlink-following descriptor policy into
  `io::File` and accumulate directly with `io::ReadAll`. The capped stat size is
  an allocation hint; reading continues to EOF through growth or truncation.
  Missing/unreadable blobs retain DataLoss status. Publication, fsync, UUIDs,
  rollback and orphan cleanup retain their existing implementation.
- Process pipes reuse `io::ReadBuffer` for libuv reads. The public result is
  still an owning string. Each warmed read avoids a temporary 64 KiB allocation;
  the endpoint can retain 64 KiB until EOF or closure. The close callback
  releases storage after accepted callbacks drain. Pending-read, EOF, error and
  cancellation behavior uses the existing state machine and readiness events.
- SSE uses `io::RecordBuffer` to borrow complete lines and retain split records.
  Event assembly moves the first data field into the payload and appends later
  fields. CRLF, comments, unknown/bare fields, multiline data and the existing
  special handling of an unterminated final `data:` line are preserved.
- Workspace discovery reads directly into bounded accumulation while retaining
  the existing traversal, prefilter, parser, counters and ordering. A file that
  grows beyond the configured size limit is reported as too large.
- Catalogues with at least 128 entries prepare immutable `SortedTable` lookup
  metadata. Smaller collections keep linear lookup. Stable sort preserves
  duplicate precedence; exact type tags and source aliases select the earliest
  original entry. Metadata owns keys and positional IDs, allowing value copies
  to share it safely. Serialization and merge judgments remain unchanged.

`ReadAll`/`ReadBuffer` form the lightweight `a11::io_read` target. The ordered
table forms `a11::search_headers`; budgeted `SortedIndex` composes that same
implementation. Neither target requires Thread or application runtime types.
Flow execution already has Thread and uses the I/O runtime in filesystem
Actions. The separate language tooling target needs only these smaller
mechanisms; this boundary does not restrict Flow execution.

### Measurement controls and rejected changes

The adoption suite uses the same native Recorder, C++20/O2 configuration,
hosts and dependencies listed above. `A11_BENCH_ADOPTION` selects `blob`, `pipes`,
`discovery`, `catalogue` or `sse`. Three alternating runs use `--scale 2`.
Warm blob reads return identical complete bytes; publication includes file and
directory fsync on both sides. Discovery validates 128 files and eight Actions.
Pipe measurements drain the exact payload before awaiting the next exchange.
Catalogue lookup measures one action/type pair, including misses, separately
from copying and preparing a catalogue.

Allocation samples run separately from timed batches. They count process-wide
C++ allocation calls and requested bytes, including codec/network work, using
the native benchmark allocation counter. They do not measure C malloc, RSS,
retained memory, exact bytes copied or syscall counts. The pipe's retained
capacity bound follows its storage contract rather than an RSS measurement.

The original attempt to replace blob publication with `io::AtomicFile` shows no
repeatable gain: initial medians at 4 MiB are 1.791/1.675 ms on macOS and
7.565/7.620 ms on Linux; fsync variability dominates. That change is removed.
The original publication implementation and its benchmark remain. General
indexed workspace discovery is also unnecessary for this measured improvement:
bounded direct accumulation removes stream-iterator overhead without adding a
second parser, filesystem model or stale workspace index.

Initial experimental artifacts are
`bench/runs/reference-a11-adoption-{before,after}-{mac,linux}-{1,2,3}.json`.
Their updated side includes the rejected publication experiment. Final retained
artifacts use `reference-a11-adoption-final-{before,after}-HOST-N.json`.
Baseline executables remain at `/tmp/a11-adoption-20261215/a11_bench-before`
and the native Linux task tree's `a11_bench-adoption-before`.

SSE receives an additional controlled comparison: only `ReceiveSseLoop` changes
between separately retained reference/candidate binaries; the current harness
and all other consumers are identical. Three alternating runs use `--scale 5`,
including 32 small events and individual 64 KiB, 1 MiB and 8 MiB payloads.
`reference-a11-framing-{reference,candidate}-{mac,linux}-{1,2,3}.json` stores
these samples. Source restoration completes before normal builds resume.

For 8 MiB SSE payloads, macOS median elapsed time is 98.038/82.691 ms
(ranges 92.744–101.106/82.256–86.348 ms), about 16% lower. Linux elapsed
medians are 95.405/95.063 ms, with overlapping ranges
95.028–96.262/86.665–102.633 ms; no Linux throughput gain is established.
Median requested allocation traffic falls from 212.54 to 190.26 MB on macOS
and 219.12 to 196.81 MB on Linux, about 10%. These are total allocation
requests per operation, not simultaneous memory usage. Smaller events show
mixed/noisy timing, including a Linux 1 MiB regression sample. The change is
retained for measured large-event allocation savings and the macOS latency
benefit; it carries no universal SSE speedup claim.

### Final retained results

The final three-run medians below use the retained production implementations.
Elapsed times include the complete operation. The macOS repetitions have wider
ranges under varying host load; large improvements reproduce in the initial
series and native Linux series, while small changes remain unclassified.

| Operation | macOS before → after | Native Linux before → after |
|---|---:|---:|
| Warm 4 KiB blob read | 33.221 → 21.443 us | 4.703 → 1.735 us |
| Warm 4 MiB blob read | 10.586 → 0.243 ms | 4.333 → 0.217 ms |
| Discover 128 × 1 KiB files | 4.035 → 3.329 ms | 0.286 → 0.283 ms |
| Discover 128 × 64 KiB files | 28.534 → 6.501 ms | 1.691 → 1.211 ms |
| Action/type lookup pair, 8 entries each | 0.213 → 0.216 us | 0.276 → 0.274 us |
| Action/type lookup pair, 128 entries each | 3.147 → 0.143 us | 3.942 → 0.141 us |
| Action/type lookup pair, 8,192 entries each | 208.320 → 0.481 us | 248.473 → 0.594 us |
| Build catalogue, 128 entries each | 2.073 → 13.669 us | 7.623 → 37.082 us |
| Build catalogue, 8,192 entries each | 0.145 → 1.183 ms | 1.058 → 3.247 ms |
| Exchange 64 KiB through a process pipe | 21.476 → 29.828 us | 24.363 → 24.677 us |

Large blob reads improve about 44x/20x on these macOS/Linux samples by replacing
per-character stream iteration and repeated growth with bounded direct reads.
Requested C++ allocation traffic for 4 MiB falls from 12.588 to 4.195 MB on
macOS and 15.738 to 4.196 MB on Linux. Empty inputs and concurrent truncation
remain supported; the operation does not turn the stat hint into a fixed extent.

Large-file discovery improves about 4.4x/1.4x. Linux's small-file case is level;
directory and file-opening costs remain. Catalogue lookup amortizes preparation
after roughly 4–9 action/type lookup pairs in these fixtures, depending on size
and host. Tiny catalogues retain their existing path. These measurements do not
establish the threshold for every distribution of key lengths or hit rates.

Pipe timing is mixed: the initial macOS series improves 64 KiB exchanges from
17.07 to 12.65 us, the final series regresses, and native Linux stays within
about 1%. No stable throughput improvement is claimed. Separate warm samples
consistently remove one allocation and 65,536 requested bytes per exchange
on both hosts. The change is retained for this measured allocation reduction;
it trades retained endpoint capacity for allocation churn while leaving the
public owning-string copy and native readiness mechanism in place.

Additional pipe-only `--scale 10` repetitions are retained as
`reference-a11-adoption-pipes-{before,after}-mac-{1,2,3}.json`. The 64 KiB
medians are 42.333/43.334 us under varying host load, again without a timing
gain. Requested allocation traffic remains exactly 65,536 bytes lower per
exchange. Other task-owned build processes are not paused for these samples;
they do not support an isolated pipe-latency claim.

Blob publication's final rows remain a control: the production implementation
is restored. Linux's 4 MiB medians are 7.531/7.546 ms. macOS fsync rows have
substantial variance; their differences do not justify a publication speedup.

### Follow-up validation and completion

The final full native macOS build passes 24/24 CTest targets, and native Linux
passes 20/20. Focused core, SQLite store, Flow, native-process and I/O/search
suites also pass ASan/UBSan. The rebuilt scalar-only foundations pass all four
targets, including the cooperative concurrency tests.

New regressions cover hinted reads with arbitrary short reads, empty input,
byte-limit probes, reader errors/overreads, reusable-buffer moves and release;
blob growth/truncation/removal; independently owned pipe results and closure
with a pending read; fragmented SSE with CRLF, comments, split/multiple data
fields and an unterminated terminal event; and catalogue duplicate/alias
precedence, copies, moves, JSON round trips and merges. Existing framing,
language and store tests continue to verify their high-level contracts.

The complete Python rerun again records 2,132 passed, 58 skipped, one xfailed
and the same Session fragment-count failure documented above. This consumer
pass changes no Session implementation or test. Public APIs retain their
exception-disabled header canaries. Configured clang-tidy finds no new
production findings in the five changed consumers; pre-existing recursive
parser/JSON helpers and unrelated loop-style suggestions remain.

Relocated full-package/core consumption, installed Flow-only consumption and
installed lightweight-helper consumption pass. The latter rejects imported
I/O runtime/Thread targets and disables unrelated dependency discovery. It
exposes and verifies the corrected `io_read` export of `absl::status_macros`.
Fresh foundations configuration and relocated search, I/O, pure-byte and
lightweight-header consumers also pass; the separate I/O-only configuration
builds with RE2 discovery disabled.
The new helpers have API comments and native-guide coverage. No Windows runtime
result is claimed; these consumer measurements run on macOS and native Linux.

All five requested follow-up areas have measured, retained changes. Blob
publication is the rejected sub-operation. Baseline executables, raw samples
and task-owned source backups remain available for review. Raw benchmark-run artifacts remain local.

## Public documentation and code commentary

Public headers document ownership, invalidation, thread compatibility, short
I/O, partial output, callback lifetimes, completion draining, byte/text matching
and revision-safe candidate exclusion. The review corrects cursor complexity,
64-span vectored prefixes, logical versus retained buffer bounds, implemented
Windows capabilities and persistent-index support. Implementation comments
explain ring publication, cancellation draining, segmented boundaries, literal
filtering, transactional quota checks and shared-memory lease retirement.

The guide includes operation-selection and completion tables, whole-line context
and platform contracts. `examples/016-native-byte-recipes` supplies the snippets
in `doc/docs/guides/io-search-recipes.md`; its external CMake/CTest executable
passes on macOS and native Linux with exceptions disabled. Strict MkDocs builds,
Doxygen generates no warnings originating in I/O/search, and the first-include
header canaries plus focused foundation tests pass. Existing unrelated Doxygen
warnings remain. The runnable recipes exercise borrowed short reads, arbitrary
segments, revision-safe candidate verification and budgeted indexing.

## Unindexed search performance experiments

The experiments preserve the implementation and its binaries as a new baseline.
They cover five mechanisms: skipping unused scan metadata and redundant passes,
per-worker scratch reuse, adaptive literal/multiple-literal matching, public-API
RE2 filtering, and bounded filesystem discovery improvements.
Prepared query state and transient worker buffers retain operation lifetimes;
no content index or persistent workspace state is added.

Exact verification, captures, anchors, Unicode/byte modes, empty/overlapping
matches, binary detection, result limits, callback backpressure, mutable-source
checks, hierarchical ignore rules and cancellation retain their contracts.
Scalar/direct RE2 and serial discovery remain correctness references. Changes
are measured separately on native macOS/Linux and retained only where their
benefit justifies the implementation and resource costs.

### Implemented mechanisms

1. Count/existence scans omit position and newline accounting when no result
   consumer needs it. The internal record reader also omits record-number scans
   in that mode. Public record iteration still reports exact record numbers.
   Binary detection retains its original chunk/record rejection semantics.
2. Each search worker owns reusable uninitialized read storage, a split-record
   accumulator, literal boundary scratch and bounded multiline storage. Contents
   reset between sources, including after failures; capacities survive only
   until that search drains. There is no global pool or cross-query cache.
3. Selected byte-pair filtering covers literals up to 4096 bytes. Verification
   consumes an allowance tied to input length and forward progress; exhausted
   allowances hand control to KMP. Short producers switch long needles to KMP
   rather than repeatedly moving boundary windows. Sensitive literal
   alternatives without a useful prefix can prepare up to four ASCII byte
   anchors covering every alternative. Records containing none are excluded;
   RE2 exactly verifies admitted records. `io::FindAnyByte` supplies bounded
   Highway discovery for two-to-four-byte sets and a portable fallback.
4. Wildcard regexes can prepare filters from unmodified public `FilteredRE2`.
   Evaluation of the empty atom set and each omitted atom proves a necessary
   atom or a conservative disjunction. A separate RE2 matcher discovers those
   atoms with case folding in the original encoding. The original expression
   verifies the complete candidate record, preserving captures and assertions.
   Dense consecutive candidates bypass further filtering. Atom extraction is
   bounded to 16 KiB expressions and 16 atoms; other queries use existing paths.
5. POSIX discovery uses known `dirent` types, with `fstatat` for unknown types.
   Descriptor-relative final opens retain type/symlink checks and source-change
   detection. Native unordered searches distribute top-level subtrees through
   the existing bounded worker queue. Immutable inherited ignore scopes are
   shared; each worker owns descendant rules. Generic providers retain serial
   discovery. Workers process files inline when their own queue fills, and take
   up to four queued files per lock acquisition. No additional execution pool,
   per-entry future or fiber is introduced.

Queue, result, depth, source and byte limits remain separate bounds. Each worker
can additionally hold four file entries or one subtree,
its traversal stack and scratch; file contents open one at a time. Record limits
bound logical length, not exact string capacity. Slow callbacks retain serialized
backpressure. Accepted work drains before return, including cancellation and
visitor stops. Existing condition-variable signals wake waiting work promptly;
no readiness notification is replaced by a sleep.

### Measurement method and artifacts

The `search_scan` suite uses the native runner, Recorder, CPU/context-switch
metrics and separate allocation samples. `A11_BENCH_SCAN_CASE` selects `literal`,
`regex`, `multi`, `anchors` or `tree`. Scan inputs contain 1 MiB of crafted text,
16 sparse matches or the stated dense match count, and checked exact totals.
Literal needles contain repeated `a` bytes and a selective final `b`; these
measure the intended filter case rather than a representative corpus average.
Tree inputs contain 1024 immutable sources of 64 B or 64 KiB. Preparation and
scanning are measured separately. Allocation counts cover C++ `new`, including
workers, rather than all malloc calls or peak resident memory.

The hosts, compiler/dependency versions and system allocator match the consumer
measurements above. Three alternating runs use `--scale 2`; queue experiments
also use scales 3 and 4. All inputs are memory-resident or warm filesystem-cache
workloads. This pass makes no cold-cache claim and changes no system cache or
CPU configuration. The baseline source snapshots and executables remain under
`/tmp/a11-search-perf-20261216-bkdfr_np` and Linux's isolated
`/home/helena/a11-io-search.XG1A8P/consumer-baseline`.

Raw samples in `bench/runs/reference-a11-search-*` include `scan-final`,
`multi-final`, `anchors`, `discovery-batched`, `tree-final`, `directories`,
`batches`, `producer`, `syscalls` and `cli-final`. Earlier `step`/probe samples
remain exploratory artifacts. The controlled Linux multiple-literal comparison
uses the same final harness/build settings with byte anchors disabled; it also
retains the corrected KMP fallback. Changed fixture dimensions are not compared
against incompatible baseline rows.

### Results and limits

Medians below compare equal byte and result counts. Scan times are microseconds
per 1 MiB; filesystem times are milliseconds per complete operation.

| Workload | macOS before → after | Linux before → after |
|---|---:|---:|
| Sparse 8-byte literal, stream count | 48.1 → 47.2 µs | 52.4 → 48.7 µs |
| Sparse 64-byte literal, stream count | 777.7 → 47.6 µs | 243.0 → 51.9 µs |
| Sparse 1024-byte literal, stream count | 1119.3 → 48.4 µs | 533.7 → 47.3 µs |
| Sparse `.*needle[0-9]+`, prepared filter enabled | 1761.6 → 293.2 µs | 1540.6 → 387.1 µs |
| Sparse `(alpha\|gamma).*needle[0-9]+`, filter enabled | 1694.0 → 294.1 µs | 1528.9 → 388.5 µs |
| 1024 × 64 B memory sources, inline | 1169.5 → 227.4 µs | 1190.0 → 357.0 µs |
| Native small-file tree, four workers | macOS timing varies | 19.66 → 6.34 ms |

The native tree contains 128 directories × 32 files of 64 B, root `*.omit`
rules and hidden files: both versions report 3584 matches. Inline Linux traversal
improves 16.51 → 12.47 ms. Isolating parallel subtree discovery from other
changes gives 18.77 → 7.27 ms with four workers. A diagnostic `strace` sample
keeps 136758 opens and 86042 positioned reads on both versions while traced
`newfstatat` calls fall from 52236 to zero. Final open/stat checks remain; the
trace covers a selected syscall set. Traced timings are excluded from results.

For 1024 tiny memory sources, macOS C++ allocation requests fall from 67,314,128
to 270,856 bytes on the inline path; Linux falls from 67,888,130 to 844,762.
These are allocation traffic, not retained-memory or RSS measurements. The
four-worker Linux memory-tree cases remain slower than the original baseline:
8.63 → 9.59 ms for 64 B sources and 3.27 → 4.09 ms for 64 KiB sources.
Inline execution is the default and the appropriate measured choice for the
tiny memory workload. Scratch reuse still removes repeated 64 KiB allocations;
native parallel traversal supplies the substantial filesystem improvement.

Controlled Linux literal alternatives without a common prefix improve
1551–1571 → 37.6–39.0 µs for 4/32/256 sparse patterns. Dense inputs improve
2346–2364 → 2163–2186 µs; common-prefix paths stay approximately level.
An independent disjoint-alphabet fixture requires four anchors: three repeated
macOS runs give 79–86 µs versus 1719–1725 µs with filtering disabled. The scalar
fallback takes 846–926 µs versus 1718–1771 µs. Dense inputs approach direct RE2
cost after the adaptive bypass; the largest scalar case is about 2% slower.
An earlier four-pattern scalar probe shows a larger regression that does not
repeat in these medians; that sample remains in the raw artifacts.

Atom extraction adds preparation work. macOS wildcard regex preparation costs
12–21 µs with filters versus 3–4 µs without; Linux costs 15–28 µs versus 3–5 µs.
Prepared-query reuse amortizes this cost. Very small one-shot regex inputs can
prefer `literal_prefilter=false`. Filtered and direct paths remain observable
through `has_prefilter()`/`strategy()` and directly comparable in the suite.

The process comparison includes startup, one warmup and 12 alternating runs
over 68,158,464 ASCII bytes in 64 files. All variants count 1024 matches. A11
emits one aggregate count; ripgrep emits per-file counts summed by the driver.
On native Linux the four-worker A11 median is 3.51 ms versus ripgrep 4.99 ms;
inline A11 takes 8.27 ms. On macOS the updated four-worker median is 13.53 ms
versus ripgrep 10.88 ms, with substantial run variation. This establishes a
specific Linux workload win, not general superiority. The Linux reference is
the official ripgrep 16.0.0 musl release binary; A11 uses GCC/glibc. The asset's
SHA-256 is retained in the JSON. No PCRE2 mode is used. The reference source is
[ripgrep's release](https://github.com/BurntSushi/ripgrep/releases/tag/16.0.0).

Fusing binary detection with matching is rejected here: current whole-chunk
rejection would otherwise require pending result retention or change callbacks.
A content automaton, corpus-trained filters, persistent discovery cache and
explicit indexes are outside these five experiments. Expanding to every atom
formula or specialized regex engine has no measured justification here.

### Compatibility and completion

Full native CTest passes 24/24 on macOS and 20/20 on Linux. The standalone
foundations pass 6/6 targets; the scalar-only configuration passes 4/4. Focused
ASan/UBSan passes the updated search suite. Differential coverage compares
arbitrary segmentation/short reads, adversarial pair candidates, overlapping
and zero-length matches, captures, binary data, malformed encodings and Unicode
folding (including Kelvin sign, long s and Greek sigma). A regression verifies
handoff from the pair verification allowance to KMP. Worker tests verify that
file tails and failed split records never contaminate subsequent files.

Parallel tree tests compare serial results with inherited/negated ignore rules,
hidden/pruned directories, depth limits, queue capacities 1/2/32, global source
and result bounds, visitor stops and cancellation. Both hosts pass 18 ripgrep
differential comparisons. Public exception-disabled header canaries, installed
package consumption, source recipes, strict MkDocs and Doxygen validation pass.
Configured clang-tidy has no remaining new production finding in the changed
algorithms; existing by-value API suggestions remain. Windows runtime testing
is unavailable; no Windows throughput claim is made. Earlier Python Session
fragment-count limitations remain documented above; this pass changes no Session
implementation. Raw benchmark-run artifacts remain local.

Whim's configured native GUI/release and browser builds point
`ADE_A11_SOURCE_DIR` at this checkout. Rebuilding recompiles the A11 code they
consume. Existing `Literal::Find` callers receive its faster literal path;
library-internal I/O consumer changes also propagate when linked. Whim's regex
adapter calls `Query::Find` directly, and its filesystem adapter owns discovery.
Those adapters need explicit adoption to use `Scan` record filters or native
`SearchFiles` discovery; a rebuild alone does not select a different API.
Browser builds compile a lightweight A11 subset with scalar fallbacks. No Whim
source or build configuration is changed by this work.
