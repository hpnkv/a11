# Read, search and index application bytes

Build four native recipes against an installed A11 package:

```sh
cmake -S examples/016-native-byte-recipes -B /tmp/a11-byte-recipes \
  -DCMAKE_PREFIX_PATH=/path/to/a11
cmake --build /tmp/a11-byte-recipes
ctest --test-dir /tmp/a11-byte-recipes --output-on-failure
```

The executable checks bounded accumulation with short reads, literal matching
across segments, exact verification with stale and partial index coverage, and
resumable stream indexing under a replenished computation allowance. It uses
in-memory data, creates no files or worker pool, and returns zero on success.

The [I/O and search recipes](../../doc/docs/guides/io-search-recipes.md) explain
the lifetimes and completion conditions for each function. The guide includes
the implementation snippets directly from `main.cc`.
