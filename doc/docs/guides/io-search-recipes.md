# Read and search application data

Use these recipes to adapt existing storage, search unsaved segmented data and
verify indexed candidates. The snippets come from the runnable
`examples/016-native-byte-recipes` example.
Build it against an installed package:

```sh
cmake -S examples/016-native-byte-recipes -B /tmp/a11-byte-recipes \
  -DCMAKE_PREFIX_PATH=/path/to/a11
cmake --build /tmp/a11-byte-recipes
ctest --test-dir /tmp/a11-byte-recipes --output-on-failure
```

The executable uses the public headers `a11/io/read_all.h` and
`a11/search/indexing.h`, returns Abseil statuses, and runs without a scheduler.
The complete source includes its standard-library and Abseil dependencies.

## Adapt a source that returns short reads

Implement `io::Source::Read` over the existing storage mechanism. This adapter
borrows its input and returns at most three bytes per read, exposing the same
short-read behavior as a pipe or remote range provider. Its backing string stays
alive and immutable through the consuming operation. A nonempty request returns
zero only after the source reaches EOF; unavailable bytes require a status or
waiting for availability in the provider.

```cpp
--8<-- "examples/016-native-byte-recipes/main.cc:short-reader"
```

`ReadAll` writes directly into its result string and continues after short reads.
The size hint supplies allocation policy; the reader's EOF establishes
completion. The 1 KiB hard result bound applies independently of that hint.
Checking EOF at the limit can consume one extra byte. A failed operation returns
a status and discards its output.

```cpp
--8<-- "examples/016-native-byte-recipes/main.cc:bounded-read"
```

A file-backed adapter can delegate to `io::File::Read`. For sustained blocking
reads in a fiber, use caller-owned blocking resources. Synchronous computation
over already available memory can stay inline.

## Search across segment boundaries

Keep an editor's piece buffers in their existing representation and provide
borrowed segment views. `SegmentedView` copies the descriptors and builds prefix
ends; the backing strings remain application-owned. Both matches below cross a
segment boundary. The callback retains owned ranges, whose offsets refer to the
whole logical document.

```cpp
--8<-- "examples/016-native-byte-recipes/main.cc:segmented-search"
```

`result.complete()` checks both status and coverage. A result limit, visitor stop
or binary-data policy can end a successful scan before EOF. The default binary
policy stops on NUL; set `BinaryMode::kSearch` to process arbitrary bytes and
select `Encoding::kBytes` when RE2 should use byte-oriented matching.

## Verify candidates against current revisions

Assign stable IDs to application objects and authoritative immutable revisions
to their content. `TrigramBuilder::Add` retains projected IDs, revisions and
trigrams. Objects and source text remain outside the index.

The example builds a snapshot of two documents. The current collection then
contains an edited document, an unchanged document and an uncovered document.
`MayContain` admits stale and uncovered revisions, so exact scanning finds all
three occurrences. Iterating `indexed_candidates()` alone cannot search a
partially covered collection correctly.

```cpp
--8<-- "examples/016-native-byte-recipes/main.cc:indexed-verification"
```

For general queries, consult `Query::index_literal()` before selecting
candidates. An absent required literal means all sources need exact matching.
Budgeted selection can fail; a fallback scan remains complete. `SearchTree`
applies these rules using `TreeOptions::index` and a stable `identify` projection.

Native file metadata supplies advisory observations. Use observed coverage for
mutable files; immutable coverage requires a pinned editor revision, a Git blob
OID or another content identity guaranteed by the provider. Every source used
for exact verification must honor the revision passed to `MayContain`.

## Resume indexing after computation exhaustion

Retain a `StreamIndexer` across work allowances. A `kWorkBudget` result preserves
its extracted keys and the unread suffix of one bounded input chunk. `Step`
does not leave a document transaction active in the builder, so other documents
can be committed between calls. The source remains at its consumed position.

```cpp
--8<-- "examples/016-native-byte-recipes/main.cc:resumable-index"
```

The example grants more work immediately to finish the fixture. An interactive
application can return to its existing scheduler between grants. Computation
units account bytes and coarse sorting/posting work; they do not enforce CPU
nanoseconds. Cancellation, deadlines and memory quotas remain independent.
Publication and `Finish` also require work allowance.

Dropping the indexer discards uncommitted work. Other failures end that indexing
operation; only `kWorkBudget` permits continuation. A final progress callback
can fail after commit, so inspect `indexed` before reporting whether a document
was published.

See [the public API guide](io-search.md) for context delivery, native completion,
shared-memory leases, persistence and platform availability.
