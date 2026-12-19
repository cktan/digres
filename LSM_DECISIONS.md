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

## 4. Results

| Query | PostgreSQL | before | after | ratio before | ratio after |
| --- | --: | --: | --: | --: | --: |
| q1 | 62,100 | 106,100 | 94,800 | 1.71 | 1.53 |
| q2 | 150,800 | 678,000 | 494,000 | 4.50 | 3.28 |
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
