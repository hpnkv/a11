# Index a native file

Build against an installed `a11::search` with the CMake project here. Run
`native_index INPUT CHECKPOINT` to build a bounded content index and publish a
checksummed snapshot durably. No input content is stored in the snapshot.

The native file has observed coverage: it describes bytes read, with advisory
mutation detection, and never authorizes excluding a subsequently changed file.
Pinned editor revisions and Git trees can supply authoritative immutable
coverage through `IndexSource` and `IndexTree`. Reuse IDs across revisions.

Use `StreamIndexer::Step` with a replenishable `IndexWorkBudget` to split
background construction into work allowances. Share execution resources for
`IndexTree`, and provide `previous_documents` for collection retention updates.
