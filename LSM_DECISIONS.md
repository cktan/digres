# LSM index scans: decisions for review

Work on branch `wip-lsmperf`, from `main` at `cd19ec96`,
2026-12-19. The aim: find why q1, q2 and q3 of
[`bench/run.sh`](bench/run.sh) are slower on an LSM index than on
PostgreSQL, and fix what can be fixed. The btree index is out of
scope.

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
- **A probe costs about 5,000 more in RocksDB** (make, seek and
  free an iterator). q1 to q3 make one probe each.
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

### 3.5 Rejected: a `Get` for each key of a scattered batch

PERF.md §3 gives a lone `Get` about 6,900 instructions, against
about 8,400 a key of `MultiGet` on scattered rows. Measured, q3
went from 215.0k to 218.8k. `MultiGet` stays.

### 3.6 Not done: dropping RocksDB's upper bound from a scan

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

### 3.7 Not done: patching RocksDB

RocksDB is built as downloaded (`ext/dl`), with no patches. Two
costs of an entry are RocksDB's own, and would need a patch:

- `BlockBasedTableIterator::UpperBoundCheckResult()` answers
  `kUnknown` after `CheckOutOfBound()` found the key in bounds, so
  `DBIter` compares again: about 60 an entry.
- `DBIter` asks `write_unix_time()` of every value, which parses
  the internal key again: about 65 an entry. No sm1 caller reads
  the write time.

Together, about 22k of q2's 466k. A patch to a vendored library is
the user's decision. Recommendation: not now. Each is a candidate
for an upstream change.

### 3.8 Question: keep a scan's RocksDB iterator across transactions

A probe makes a RocksDB iterator, seeks it and frees it: about
13,800 instructions, of which about 5,500 make and free it. q1
and q3 make one a statement.

- RocksDB allows it: an iterator can be refreshed, and its upper
  bound changed before a seek. `BlockBasedTableIterator::SeekImpl()`
  checks the bound again on a reseek "as the iterate_upper_bound
  might have changed", and RocksDB's tests change it.
- pgbench runs one statement a transaction, so the iterator would
  be kept by the session after the transaction ends.
- The cost: a kept iterator pins its SuperVersion. An idle session
  holds the memtables flushed since, and the SST files a
  compaction made obsolete, until its next statement. A large
  compaction frees no disk while a session sleeps.
- Kept only to the transaction's end, it costs nothing new, but
  saves nothing on q1 to q3.

**Recommendation: do not keep it.** About 6% of q1, against disk
space an idle session holds. Not built.

| Query | PostgreSQL | before | after | ratio before | ratio after |
| --- | --: | --: | --: | --: | --: |
| q1 | 62,100 | 106,100 | 93,200 | 1.71 | 1.50 |
| q2 | 150,800 | 678,000 | 466,200 | 4.50 | 3.09 |
| q3 | 89,100 | 262,300 | 215,000 | 2.94 | 2.41 |

## 5. Found, not in scope

- **A btree index returns a NULL row for a one-sided integer
  range.** `select count(*) from tb where b > 600` with a btree on
  `b` and one NULL row gives 101, not 100, by an index-only scan
  and by an index scan. `exact` marks such a key as held by the
  bounds (`smstore_index_beginscan()`), and NULLs sort last. This
  predates this work.

## 6. Tests

- `dg/test/index_count_lsm.sql`: index-only counts by LSM indexes
  against sequential counts. It covers text around 64 bytes, cut
  entries, integer equalities, ranges, IN lists and cross-type
  keys, an expression index, keyed and keyless tables' rows, and
  a cursor whose reads ahead cross a rollback to a savepoint.
- `sm/sm3/test/test_tree.cc`, "an LSM index's rows read in batches
  keep one iterator, none when ANALYZE found them scattered".
  Shown to fail with the iterator not passed on.
