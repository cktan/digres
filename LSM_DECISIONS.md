# LSM index scans: decisions for review

Work on branch `wip-lsmperf`, from `main` at `cd19ec96`,
2026-12-19. The aim: find why q1, q2 and q3 of
[`bench/run.sh`](bench/run.sh) are slower on an LSM index than on
PostgreSQL, and fix what can be fixed. The btree index is out of
scope.

**Summary.** Instructions a statement, against PostgreSQL's:

| Query | before | now | ratio now | with both open items |
| --- | --: | --: | --: | --: |
| q1 | 106.1k (1.71) | 90.2k | 1.45 | about 78k (1.26) |
| q2 | 678.0k (4.50) | 464.1k | 3.08 | about 428k (2.84) |
| q3 | 262.3k (2.94) | 208.2k | 2.34 | about 195k (2.19) |

- Built and committed: §3.1 to §3.7.
- Open, each measured with a prototype that was not committed:
  - §4.4: keep a scan's RocksDB iterator in the session, let go
    after 1 s idle (QUESTION.md 9). It needs your approval, as it
    holds disk.
  - §4.3: patch RocksDB's iterator. A vendored library's patch
    is your decision.
- The rest of the gap is RocksDB's cost of a step and of a
  `MultiGet` key (§6). Only a different row store changes it.
- The last column adds the two savings, measured one at a time.
- An alternative design, not built: read each LSM Index through
  a B-link tree in memory, never written out, built again from
  the LSM entries at a restart
  ([`sm/MEMTREE_PLAN.md`](sm/MEMTREE_PLAN.md)). It keeps the
  LSM Index's small writes and gives reads a tree's cost.

## 1. Measure

Instructions a statement, the slope of 5,000 and 25,000 prepared
statements under `perf stat`, the server on CPU 2
(`bench/build/lsmcount.sh`, a copy of `icount.sh` with LSM
indexes). Release build, aarch64.

| Query | What it reads | PostgreSQL | digres before | ratio |
| --- | --- | --: | --: | --: |
| q1 | about 10 entries of `lastname`, a count | 62,100 | 106,100 | 1.71 |
| q2 | 183 entries of `state`, a count | 150,800 | 678,000 | 4.50 |
| q3 | about 10 rows by `lastname` | 89,100 | 262,300 | 2.94 |

## 2. Where the instructions go

Callgrind, by the method of [`ISSUE.md`](ISSUE.md) §2.1.

- **An entry costs digres about 3,300 instructions, and
  PostgreSQL about 510.** q2 is almost all entries.
- Of an entry's 3,300:
  - RocksDB's iterator: about 1,400 (`DBIter`, the merging
    iterator, the block iterator, sm1's comparator).
  - sm1's `scan_next`: about 220.
  - sm2 decoding the entry's value: about 550. It decoded the
    row's key and copied it twice, and no index-only scan used it.
  - The key's columns decoded, then rechecked by `texteq`: about
    600, for a `count(*)` that reads no column.
- **A probe costs about 13,800 in RocksDB** (make, seek and free
  an iterator, and its snapshot). q1 to q3 make one probe each.
- **A row of q3 costs about 15,600; PostgreSQL's 2,700.**
  RocksDB's `MultiGet` takes about 9,000 of it. Each
  `sm_tbl_read_keys` call also made a RocksDB iterator, sought the
  first key, missed the second, and fell back to `MultiGet`: about
  12,000 a call, 3 calls a statement.

## 3. Decisions

### 3.1 sm2: an entry's row key is decoded at the first ask

- `idx_scannxt` of an LSM Index decodes only the cut flag. It
  keeps the value as sm1's view, valid until the next call, as
  sm1 promises. A keyless table's `_id` is still decoded at once,
  as `idx_scannxt` returns it.
- `idx_scan_row` decodes the row key when first asked, as a view
  into the value: no copy.
- `idx_scan_row` keeps its signature. A failed decode returns an
  empty key with the error set; `sm_idx_scan_row` and sm3's index
  build treat an empty key as the error. A row key is never empty.
- Rejected: changing `idx_scan_row` to return an `int`. It has 10
  callers in tests, and an empty key is never valid.
- Effect: q1 106.1k to 102.4k, q2 678k to 608.5k. q3 asks for
  every row's key, and does not change.

### 3.2 dg: an LSM index-only scan that reads no column reads no entry

The tree path already skipped the key's decode and recheck where
the plan wants no column (`smstore_index_nocols()`). The LSM path
now does the same.

- An entry is handed out unread if its key is not cut, and every
  scan key is held by the bounds. A held key is one of:
  - an equality on a short text value (at most 64 bytes) in a
    deterministic collation: the key is the sort key, then the
    bytes, so equal keys are equal strings (LSMINDEX.md §2.3);
  - an equality or an IN list on an integer column;
  - a range on an integer column **closed at both ends**.
- **A range open at one end is not held.** NULLs sort at one end
  of the index, so `n > 8` reaches the NULL entries. The new test
  found this on the first run (128 against 127).
- `text_eq` is renamed `whole_exact`, as it now holds integers too.
- Effect: q1 102.4k to 94.8k, q2 608.5k to 493.6k.

### 3.3 sm and dg: the read-ahead keeps a batch iterator

The tree's cursor already keeps one `sm1::batch_iter_t` from batch
to batch (ROWSTORE.md §7.3, §7.4). The LSM read-ahead in dg now
does too.

- New in `sm.h`: `sm_tbl_read_batch_new(tbl, index, &batch)`,
  `sm_read_batch_free(batch)`. `sm_tbl_read_keys` takes the batch
  as a last argument, default NULL, so other callers do not
  change.
- New in sm3: `tbl_batch_iter_new(table, index)`.
  `tbl_read_keys` takes the iterator, default `nullptr`.
  `tree_scattered` is renamed `index_scattered`, as an LSM index
  uses it too.
- The batch is made at the scan's first batch of two or more,
  scattered if ANALYZE found the index's rows far apart. Then no
  RocksDB iterator is made at all, and every batch goes to
  `MultiGet`.
- The batch sizes stay 1, 2, 4, 8, so a `LIMIT 1` still reads one
  row.
- Rejected: starting the batch at 8. It measured 226k for q3, the
  batch iterator 215k, and a `LIMIT 1` would read 8 rows.
- On an error, dg drops its scan without `smstore_endscan()`, so
  the batch's small allocation is not freed. sm1 lets go of its
  RocksDB iterator at the transaction's end. The index cursor
  (`icursor`) has the same leak today.
- Effect: q3 262.6k to 215.0k.

### 3.4 sm2: a key shorter than a cut key's is whole

- A cut entry's key is the relid, the columns cut to the whole
  budget, then the row's key (`entry_key()`). So a key shorter
  than the relid and the budget is never cut, and
  `idx_scannxt` does not decode the value for its cut flag.
- `index_scan_t::whole_below` holds that length, set when the
  cursor opens.
- Shown to matter: with the flag never read, sm2's
  `test_index.cc` fails at `CHECK(cut)`.
- Effect: q1 94.8k to 93.2k, q2 494k to 466.2k.

### 3.5 dg: a cast is found by a binary search

Not an LSM cost, but one PostgreSQL does not pay: dg's
`get_builtin_cast()` scanned about 230 compiled-in pg_cast rows,
and the planner asks at each execution (`IsBinaryCoercible()`),
about 1,800 instructions. PostgreSQL looks it up in a syscache.

- `gen_cat.py` writes pg_cast's rows in order of `castsource`,
  `casttarget`, with `cat_casts_by_pair()`: a binary search, the
  generator's existing kind of index (`INDEXES`, as for
  `pg_amop`).
- Effect: q1 93.2k to 91.5k, q3 214k to 212.4k. q2 has no cast.

### 3.6 sm1: an unchained scan takes no RocksDB snapshot

`access_scan()` took a RocksDB snapshot for its iterator, and
released it at the end. A RocksDB iterator made with no snapshot
already reads at the sequence number of its creation, taken after
it holds its memtables and files (`DBImpl::NewIteratorImpl()`).
The snapshot served the iterator alone.

- `GetSnapshot` and `ReleaseSnapshot` each lock RocksDB's DB mutex,
  one for the whole database: every scan of every session took it
  twice. Now only a chained scan does, as it also reads old
  versions by `Get` at the same view.
- sm1 opens a plain `rocksdb::DB` with default write options, so
  the last sequence is the last published one.
- ROWSTORE.md §5.6 said that without the snapshot, other sessions'
  writes would appear mid-iteration. That holds without a
  physical view; the iterator's own is one.
- Effect: q1 91.5k to 90.6k, q3 212.4k to 211.1k.

### 3.7 sm1: the block cache is a HyperClockCache

RocksDB's `LRUCache` locks a shard's mutex at each lookup and
again at each release. q3 reads about 11 data blocks a statement
through it: `Lookup`, `Release`, `LRU_Insert`, `GetCharge`, the
hash and the mutexes, about 3,500 instructions. BUFMGR.md §4 had
measured about 470 a hit.

- `HyperClockCacheOptions(capacity, 0).MakeSharedCache()`: a hit is
  a few atomic operations. 0 lets its table size itself
  (RocksDB's recommended form). The capacity is the same.
- Eviction is a clock, not LRU. Index and filter blocks are not in
  the cache, so only data blocks are evicted, as before.
- No sm code uses an LRU-only call; a test reads `GetUsage()`,
  which both have.
- Effect: q3 211.1k to 208.2k, q1 90.6k to 90.2k, q2 465k to
  464.1k. Under load, no mutex is shared by the sessions' reads.

## 4. Rejected, and not done

### 4.1 Rejected: a `Get` for each key of a scattered batch

PERF.md §3 gives a lone `Get` about 6,900 instructions, against
about 8,400 a key of `MultiGet` on scattered rows. Measured, q3
went from 215.0k to 218.8k. `MultiGet` stays.

### 4.2 Not done: dropping RocksDB's upper bound from a scan

A scan sets `iterate_upper_bound` at its end key. In the data
block that holds the bound, RocksDB compares each key with it
twice: `BlockBasedTableIterator::CheckOutOfBound()`, then `DBIter`,
as the block iterator answers "unknown" even after its own check.
That costs about 160 instructions an entry, near 30k of q2.

- sm1 could check its end key itself, for about 25.
- Rejected: with no bound, `DBIter` skips every deleted key past
  the end before it stops. After a large DELETE, until compaction,
  a scan that ends before the deleted keys would walk all of
  them. The bound is what stops it at the first key past the end.

### 4.3 Not done: patching RocksDB

RocksDB is built as downloaded (`ext/dl`), with no patches. Two
costs of an entry are RocksDB's own, and would need a patch:

- `BlockBasedTableIterator::UpperBoundCheckResult()` answers
  `kUnknown` after `CheckOutOfBound()` found the key in bounds, so
  `DBIter` compares again: about 60 an entry.
- `DBIter` asks `write_unix_time()` of every value, which parses
  the internal key again: about 65 an entry. No sm1 caller reads
  the write time.

Measured with both patched, then RocksDB rebuilt from its
pristine sources: q1 90.2k to 88.5k, q2 464.1k to 437.4k (2.90
times PostgreSQL), q3 208.2k to 206.0k. The patch as measured is
an experiment: the bound answer holds only where
`CheckOutOfBound()` ran at the iterator's position, and the write
time would have to be computed when its property is asked for.

A patch to a vendored library is the user's decision.
Recommendation: not now, for 6% of q2. Each is a candidate for an
upstream change.

### 4.4 Question for you: keep a scan's RocksDB iterator across transactions

A probe makes a RocksDB iterator, seeks it and frees it. q1 and
q3 make one a statement.

- RocksDB allows it: an iterator can be refreshed, and its upper
  bound changed before a seek. `BlockBasedTableIterator::SeekImpl()`
  checks the bound again on a reseek "as the iterate_upper_bound
  might have changed", and RocksDB's tests change it.
- pgbench runs one statement a transaction, so the iterator would
  be kept by the session after the transaction ends.
- Measured with a prototype, not committed: the session kept the
  last unchained scan's iterator, and the next scan on the column
  family refreshed it, set its bound and sought. q1 90.2k to
  79.9k (1.29 times PostgreSQL), q2 464.1k to 454.7k, q3 208.2k
  to 197.5k (2.22). That is about 10,300 a probe, not the 5,500
  the profile gave the iterator's make and free: a kept
  iterator also keeps its child iterators and their index
  iterators.
- The cost: a kept iterator pins its SuperVersion. An idle session
  holds the memtables flushed since, and the SST files a
  compaction made obsolete, until its next statement. A large
  compaction frees no disk while a session sleeps.
- Kept only to the transaction's end, it costs nothing new, but
  saves nothing on q1 to q3.
- Bounded: let go of it after the session idles 1 s. The disk is
  held at most 1 s past a session's last statement. dg needs an
  idle timer that calls sm.

**Recommendation: the bounded form, once you approve it.** It
holds disk, which CLAUDE.md says to ask about first, so it is not
built. QUESTION.md 9.

## 5. Results

Instructions a statement, measured as in §1 after each change.

| Query | PostgreSQL | before | after | ratio before | ratio after |
| --- | --: | --: | --: | --: | --: |
| q1 | 62,100 | 106,100 | 90,200 | 1.71 | 1.45 |
| q2 | 150,800 | 678,000 | 464,100 | 4.50 | 3.08 |
| q3 | 89,100 | 262,300 | 208,200 | 2.94 | 2.34 |

| Change | q1 | q2 | q3 |
| --- | --: | --: | --: |
| before | 106.1k | 678.0k | 262.3k |
| 3.1 row key at the first ask | 102.4k | 608.5k | 262.5k |
| 3.2 no-column entries unread | 94.8k | 493.6k | 262.9k |
| 3.3 kept batch iterator | 94.8k | 494.0k | 215.0k |
| 3.4 short keys are whole | 93.2k | 466.2k | 214.0k |
| 3.5 cast by binary search | 91.5k | 467.0k | 212.4k |
| 3.6 no snapshot for a scan | 90.6k | 465.0k | 211.1k |
| 3.7 HyperClockCache | 90.2k | 464.1k | 208.2k |

## 6. Where the gap stands

What is left is mostly RocksDB's own work, which sm1 calls as
designed. Callgrind, per statement:

- **q2, 183 entries: about 1,400 instructions an entry are
  RocksDB's `Next`.** PostgreSQL spends about 500 on its whole
  entry, reading a btree page's items in a loop.
  - `DBIter`'s walk of internal keys: `FindNextUserEntryInternal`,
    `IsVisible`, `ParseKey`, `Next`: about 550.
  - The merging iterator, as the memtable is a second child even
    when empty: about 210.
  - The block iterator, its key decode and the bound checks
    (§4.2): about 450.
  - `write_unix_time()`, which nothing reads (§4.3): about 75.
  - sm's and dg's part is now about 500 an entry: `scan_next`
    about 175, the userkey's copy and compare about 110, the
    wrappers about 90, dg's slot work about 155.
- **q1 and q3: a probe costs about 13,800 in RocksDB.** About
  5,500 make and free the iterator; the rest is the seek, mostly
  binary searches of the index block through sm1's comparator.
  PostgreSQL descends a btree of 3 or 4 levels. A kept iterator
  saves about 10,300 of it, measured (§4.4).
- **q3: a row costs about 11,800; PostgreSQL's about 2,700**
  (q3 less q1, over its 10 rows).
  RocksDB's `MultiGet` takes about 9,000: the filter, the index
  block's binary search (about 12 compares), the data block, and
  its hash index. A PostgreSQL index entry holds the heap address;
  an LSM entry holds the row's key, which costs a second search
  (PERF.md §4).
- PostgreSQL's own executor and planner cost the same in both
  systems: about 38,000 a statement in digres.
- Checked again after §3.7: q2 makes exactly one `DBIter::Next`
  an entry and one seek a statement, so no step is wasted. The
  store's table options are tuned already (16 KB blocks, a hash
  index in each data block, the userkey bloom filter). Rejected:
  `optimize_filters_for_hits`, which drops the last level's filter.
  It saves about 330 a row of q3, but each lookup of an absent
  key, as a unique check before an insert does, then reads a data
  block.

## 7. Found, not in scope

- **A btree index returns a NULL row for a one-sided integer
  range.** `select count(*) from tb where b > 600` with a btree on
  `b` and one NULL row gives 101, not 100, by an index-only scan
  and by an index scan. `exact` marks such a key as held by the
  bounds (`smstore_index_beginscan()`), and NULLs sort last. This
  predates this work.

## 8. Tests

- `dg/test/index_count_lsm.sql`: index-only counts by LSM indexes
  against sequential counts. It covers text around 64 bytes, cut
  entries, integer equalities, ranges, IN lists and cross-type
  keys, an expression index, keyed and keyless tables' rows, and
  a cursor whose reads ahead cross a rollback to a savepoint.
- `sm/sm3/test/test_tree.cc`, "an LSM index's rows read in batches
  keep one iterator, none when ANALYZE found them scattered".
  Shown to fail with the iterator not passed on.
- `sm/sm2/test/test_index.cc` already fails if the cut flag is
  never read (shown with the skip of §3.4 forced on).
- §3.5 and §3.6 change no result: every dg suite and the sm suites
  cover them. A scan's physical view is RocksDB's guarantee, so no
  test can tell §3.6 from what it replaced.
- §3.7: sm1's `test_page.cc` reads the cache's `GetUsage()`; every
  suite runs on the new cache.
- **dg's TLS check failed in three full dg runs** ("verify-full
  with the CA"), and passed each time `test/server.sh` ran alone.
  Not these changes: in the failed run's
  `dg/build/test/server/tls`, `verify.err` is dated 12:43:52.96 and
  `ca.crt` 12:43:54.16, though the test writes the CA first. The
  clock stepped back about 3 s, so the new certificate was not yet
  valid. The certificates and the server verified at once when
  started again by hand.
