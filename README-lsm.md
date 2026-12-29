# libsql on an LSM tree

This branch adds a second storage back end to libsql. Instead of the B-tree
in `src/btree.c`, table and index data live in the LSM key/value store from
`ext/lsm1` — the storage engine SQLite4 was built on.

Nothing above the storage layer changes. The parser, the query planner, the
VDBE and libsql's vector code are the same source in both builds; only the
shape of the bytes on disk differs. That is what makes the two builds
directly comparable.

## Building

    make sqlite3      # the b-tree build, unchanged
    make lsmsql       # the LSM build

The two cannot coexist in one binary: `btree.c` and `src/btree_lsm.c` define
the same 93 functions. `tool/mksqlite3c.tcl --lsm` emits a separate
amalgamation, `sqlite3-lsm.c`, with `btree_lsm.c` in place of `btree.c` and
with `btmutex.c` and `backup.c` dropped, so that `btreeInt.h`'s definitions
of `Btree` and `BtCursor` never meet the ones `btree_lsm.c` declares.

The store is the database file itself, under the name given, so a path
names the same database in either build. LSM keeps a `-log` and a `-shm`
beside it.

A database written by `lsmsql` is **not** an SQLite file, though: `sqlite3`
cannot read it, nor the other way round. Each reports the other's file as
not a database, so a mix-up fails cleanly rather than corrupting anything —
but one path must not be handed to both engines, not least because `-shm`
is also the name SQLite's WAL gives its own index file.

## Testing

    sh test/lsm_btree_diff.sh     # differential test, b-tree vs LSM
    sh test/lsm_bench.sh          # DiskANN load/query benchmark on both

`lsm_btree_diff.sh` runs the same workload through both binaries and diffs
the output. Since both share every line above the storage layer, any
difference is a bug in `btree_lsm.c`. It covers type ordering across
NULL/integer/real/text/blob, the three built-in collations, multi-column and
DESC keys, UPDATE and DELETE driven by index scans, transactions and nested
savepoints, constraint conflicts, joins and subqueries, and rows larger than
a page.

## How SQLite's trees map onto one flat keyspace

An SQLite database is many b-trees in one file, each identified by its root
page number. LSM is a single ordered keyspace. Every key is therefore
prefixed with the 4-byte big-endian root page number:

    key := BE32(iTable) || payload

`iTable` 0 is reserved for this layer's own records: the 16-entry header
meta array and the root page allocator. Real trees start at 2, which is
where vanilla SQLite puts `sqlite_schema`, so root page numbers agree across
the two engines.

| tree kind | payload | value |
|---|---|---|
| `BTREE_INTKEY` (rowid tables) | `BE64(rowid ^ 2^63)` | the row record |
| `BTREE_BLOBKEY` (indexes) | sort key (below) | the index record |

The XOR flips the sign bit so that `memcmp` over the 8 bytes reproduces
signed 64-bit order, negative rowids included.

## The sort key, and why the record is stored as the value

LSM orders keys with `memcmp` and holds exactly one comparator per database
handle, with no way to vary it per tree. An SQLite index record is not
`memcmp`-ordered: its leading header of serial types defeats byte-wise
comparison, and column order depends on collation and on DESC.

Hooking `lsm_db.xCmp` with a KeyInfo-aware comparator was rejected. That
comparator would also be called by background merges, by recovery and by
other processes, none of which can know the KeyInfo of an arbitrary tree.

Instead each record is reduced to an order-preserving **sort key**, which
becomes the LSM key, while the original record is stored as the LSM
**value**. Two things follow:

1. Ordering needs no comparator hook. Plain `memcmp` is correct.
2. The sort key never has to be decoded. `sqlite3BtreePayload()` on an index
   cursor returns the value, which already is the record the VDBE expects.
   A lossy sort key is therefore harmless.

Each column contributes a tag byte and an order-preserving body:

| type | tag | body |
|---|---|---|
| NULL | `0x05`, or `0xF0` under `KEYINFO_ORDER_BIGNULL` | — |
| INTEGER / REAL | `0x10` | BE64 of the sortable IEEE-754 image |
| TEXT | `0x20` | collation-folded bytes, `0x00`-escaped, `0x00 0x00` terminated |
| BLOB | `0x30` | bytes, escaped and terminated the same way |

Tags ascend with SQLite's type ordering. No tag is `0xFF`, which leaves
`0xFF` free as a "past this prefix" sentinel: appending it to a probe key
steps over an entire group of records sharing that prefix in one seek, which
is what `OP_SeekGT` needs when `UnpackedRecord.default_rc` is negative.

A DESC column is the bit-inverse of its whole chunk. The `0x00 0x00`
terminator becomes `0xFF 0xFF`, which is what reverses the "shorter sorts
first" rule along with everything else.

A seek still reports `*pRes` by running SQLite's own
`sqlite3VdbeRecordCompare()` against the stored record. The sort key only
locates a position; the comparison semantics the VDBE depends on come from
SQLite itself.

## Transactions

LSM's nested transactions map onto SQLite's directly. `lsm_begin(iLevel)`
has the same contract as `sqlite3PagerOpenSavepoint()`: ensure at least that
many levels are open.

| SQLite | LSM level |
|---|---|
| write transaction | 1 |
| SQL savepoint *i* | *i* + 2 |
| statement journal (`iStatement`) | `iStatement` + 1 |

A read transaction needs nothing: an LSM cursor opens its own read snapshot.

SAVEPOINT statements reach the back end lazily. SQLite only increments
`db->nSavepoint` and leaves the engine to catch up, which it does on the next
`sqlite3BtreeBeginTrans()`.

## Two behaviours of LSM that SQLite does not expect

**Cursors are directional.** After a `LSM_SEEK_GE` only `lsm_csr_next()` is
allowed, after `LSM_SEEK_LE` only `lsm_csr_prev()`, and after `LSM_SEEK_EQ`
neither. An SQLite cursor steps whichever way the plan asks. Every seek
records its direction, and a step against it re-seeks the current key in the
needed direction first (`lsmCursorReorient()`).

**Values are written whole.** LSM cannot write part of a value, so
`sqlite3BtreePutData()` reads the value, patches it and writes it back. Every
partial write is a full-record rewrite. This is exactly where libsql's
DiskANN node updates land — `BlobSpot` writes one node block at a time
through this path — so the resulting write amplification is a property of the
storage model, not an accident of this implementation.

Writing with open cursors is fine: `doWriteOp()` calls
`lsmSortedSaveTreeCursors()` on every write, so cursors survive it.

## Persisted bloom filters

`ext/lsm1` is modified here: each segment can carry a bloom filter over its
keys, which an `LSM_SEEK_EQ` seek consults to skip the segment's b-tree
descent. The design follows LSMoVe's — the filter lives in a block of its
own outside the segment's page run, several filters pack into one block, the
build scans the segment once keeping one hash per key, 10 bits per key with
4 probes, and an 8-byte header names the hash scheme so that a filter
written by a different scheme is ignored rather than trusted.

Build with `-DLSM_BLOOM=0` to compile them out (`make lsmsql-nobloom`). The
switch controls only the work — no filter built, none read. The two
Segment fields go into the checkpoint either way, so one store can be opened
by either build and the two are directly comparable.

**The checkpoint format changed.** A segment record grew from 8 to 12
integers. Stock `ext/lsm1` misparses a store written here and vice versa, so
create stores fresh with this build. `lsmCheckpointSaveWorker()` now refuses
a checkpoint too large for the meta page instead of asserting, since the
longer records make that bound easier to reach.

### The retained search root

A skip produces no fraction-cascade pointer for the level behind it, so that
level has to be searchable on its own. `Segment.iRoot` is cleared the moment
a newer level absorbs a segment's separators, which would disqualify exactly
the segments worth skipping past, so `Segment.iSearchRoot` keeps a
search-only copy and `seekInBtree()` descends from
`lsmSegmentSearchRoot()`. `seekInSegment()` uses the retained root only when
no pointer arrived — where a pointer exists it is still preferred, being a
precomputed answer.

`bloomSegCanSelfSeek()` and `seekInSegment()` must stay in step: the
predicate may only say yes where the seek can actually find the page without
a pointer. If they drifted apart, a skip would silently report a present key
as missing.

### Status

Correctness is checked three ways. All eight differential workloads match
the b-tree build byte for byte; a 20,000-row workload with churn returns
identical rows under the b-tree, the filtered build and the unfiltered build
(7,996 rows each); and a 200,000-row workload with 30,000 point lookups,
half of them for keys that are not present, returns identical rows with
filters on and off (12,015 each).

The gain is small. On that 200,000-row workload:

| | load | probe | on disk |
|---|---|---|---|
| `LSM_BLOOM=0` | 1774 ms | 928 ms | 58368 KB |
| `LSM_BLOOM=1` | 1806 ms | 882 ms | 59392 KB |

A 5% faster probe phase for one extra block of storage and 2% on the load.
That is in line with what LSMoVe measures on much larger data: its filters
rule out 42–62% of candidate positions, and its query phase moves by a
similar few percent. A high skip rate does not convert into proportional
time.

### Why the b-tree interior page cache is not ported

LSMoVe pairs the filters with a resident cache of b-tree interior pages
(`lsmFsBtreeGet()`), and a comment there reports the retained-root descent
costing 170.3s against 129.4s without skipping — which reads as though the
cache were load-bearing. It is not, except under memory pressure. That
figure was measured under a 1GB cgroup, where the mapping cannot stay
resident.

Two of LSMoVe's own benchmark logs settle it: with the cache on, it avoids
99.9–100.0% of interior-page reads across all sixteen dataset/page-size
configurations, and the query phase moves by −0.9% to +3.7%, averaging about
+0.3%. The reason is in the same logs:

    file-system page fetches: 9226478 total = 0 from the fs cache
                              + 9226478 mapped + 0 read()

Every page already comes from the mapping; there are no `read()` calls to
avoid. Caching interior pages holds a second copy of memory the kernel is
already holding, which is why a 100% hit rate buys no time.

## What is left out

`sqlite3BtreePager()` returns NULL, and the callers that reach for a pager
have been guarded rather than removed: `attach.c`, `main.c`, `pragma.c`,
`status.c`, `util.c`, `vdbe.c`, `vdbeapi.c`, `vdbeaux.c`.

* **The backup API** is stubbed out and reports an error. `VACUUM`, its only
  internal user, fails the same way. (VACUUM is not compiled out: both builds
  share one generated parser, which still reduces the statement.)
* **`sqlite3_deserialize`** is omitted (`SQLITE_OMIT_DESERIALIZE`).
* **Shared cache** is omitted (`SQLITE_OMIT_SHARED_CACHE`).
* **auto_vacuum and incremental_vacuum** have no analogue; an LSM store
  compacts itself by merging.
* **`PRAGMA integrity_check`** reports "ok" without checking: there are no
  pages to cross-check.
* **`PRAGMA journal_mode`** reports `off`. LSM keeps its own log.
* **`PRAGMA page_count`** reports the number of trees, not pages.
* **A temporary database still needs a file.** LSM has no in-memory mode, so
  every ephemeral table gets a store under the temp directory, removed on
  close. `:memory:` is backed by a file too.

### Limits of the sort key

* Integers beyond 2^53 may order incorrectly against REAL values whose
  IEEE-754 image collides with them. Integer-to-integer order is exact.
* Only BINARY, NOCASE and RTRIM can be reduced to a sort key. An index on a
  user-defined collation is rejected when its cursor is opened.
* Only `SQLITE_UTF8` databases are supported.

### Durability

A transaction that spans the main database and an attached one is not
atomic: each store commits on its own and there is no super-journal.
`sqlite3BtreeCommitPhaseOne()` does nothing, and all the work happens in
phase two.

## Status

All eight differential workloads match the b-tree build byte for byte, and
libsql's DiskANN vector index works on LSM storage: on a 2 000-row,
64-dimension index, all 200 `vector_top_k` queries return identical results
under both engines.

First measurements on that workload, on one machine, with each engine using
its native durability machinery (the b-tree build in WAL mode, the LSM build
with its own log) and with no compaction forced at the end:

| | load | query | on disk |
|---|---|---|---|
| b-tree | 8 s | 1 s | 17 MB |
| LSM | 11 s | 2 s | 81 MB |

The ~4.8× size difference is not a sparse-file artifact — `du` confirms the
blocks are committed. Obsolete versions left by whole-value rewrites are the
thing to look at first; `lsm_work()` is never called to compact, and
`LSM_CONFIG_AUTOWORK`, `LSM_CONFIG_AUTOMERGE` and `LSM_CONFIG_AUTOCHECKPOINT`
are all at their defaults.

### Not yet addressed

* No compaction is forced, and the LSM tuning knobs are untouched.
* An ephemeral table costs a file create and delete; a query with several of
  them pays for each.
* `sqlite3BtreeRowCountEst()` returns -1, so the planner falls back on its
  default guess for every index.
* `sqlite3BtreeCount()` walks the tree; LSM keeps no per-tree entry count.
* Concurrency is untested. Only one process has ever had a store open.

### Debugging aid

Building with `-DLSMBT_TRACE_ALLOC=1` makes `sqlite3BtreeClose()` print the
outstanding count of Btree objects, cursors, key buffers and unpacked
records. All four must reach zero when the last database closes.
