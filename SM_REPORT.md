# SM_REPORT: review of `sm/`

This is a review of the storage stack at `aa62cf48`. It covers
the bugs found, the API, and the unit tests that are missing. No
code was changed, and the bugs are filed in `ISSUE.md`, by the
numbers in §2. The smaller faults of §3.9 and §3.10 are issue
1.96.

## 1. Scope and method

- **Read:** `sm/include/*.h`, `sm/src/sm.cc`, and the sources of
  sm0, sm1, sm2 and sm3. `sm1/src/pin.cc` and `sm1/src/error.cc`
  were not read on their own. `sm2.h` and `sm3.h` were read for
  the API only.
- **Run:** the unit suites of the four levels, built with `gcov`
  in a copy of the tree. All four passed. The mvcc scenarios and
  the `.rel` tests were not run again.
- **Reproduced** means that a script or a test showed the fault.
  **Read** means that the fault was found in the code, and
  nothing was run to show it. A finding marked "read" can be
  wrong.
- One finding that looked certain by reading was only half true
  when it was tested (the tree cursor's seek, §3.3). Treat the
  "read" findings with that in mind.
- Issues that `ISSUE.md`, `TEST_REVIEW.md` or a design document
  records already are cited, not repeated.

## 2. Summary

| # | Finding | Severity | State | Reached from digres | Issue |
|---|---|---|---|---|---|
| 3.1 | A SERIALIZABLE transaction can commit a write skew | High | reproduced in SQL | yes | 1.88 |
| 3.2 | A catalog value over 64 KB is refused: `CHECK (x IN (…450 numbers…))` | Medium | reproduced in SQL | yes | 1.90 |
| 3.3 | A forward seek of a tree index cursor can miss rows | Medium | reproduced in a unit test | no caller today | 1.93 |
| 3.4 | A session can abort another session's prepared transaction | Medium | reproduced in rel | no: digres calls no `sm_prepare` | 1.94 |
| 3.5 | A committed row can read as aborted, by a missing read epoch | High, very rare | read | yes | 1.91 |
| 3.6 | `finish_drops()` can drop a column family without its lock | Medium, rare | read | yes | 1.92 |
| 3.7 | One ICU upgrade makes a database with a collation impossible to open | Medium | read; documented | yes | 1.95 |
| 3.8 | `DROP TABLE` waits for a session that holds no lock, and can hang all DDL on the server until a restart | High | reproduced in SQL | yes | 1.86 |

Fix two first: the hang of `DROP TABLE` (§3.8), as two plain
sessions can stop the server's DDL, and the write skew (§3.1), as
it breaks the promise of SERIALIZABLE.

## 3. Bugs

### 3.1 A SERIALIZABLE transaction can commit a write skew

**High. Reproduced in SQL and in rel.**

- **Where:** `stamp_copy()` (`sm1/src/chain.cc:387`),
  `skip_version()` (`sm1/src/access.cc:117`) and `ssi_on_skip()`
  (`sm1/src/ssi.cc:411`).

The case, with `x = 0` and `y = 0` at the start:

| Session | Statement | Result |
|---|---|---|
| T1 | `BEGIN ISOLATION LEVEL SERIALIZABLE`, and a read of another key | the snapshot is taken |
| T2 | SERIALIZABLE: reads `y`, sets `x = 10`, commits | sees `y = 0` |
| T3 | SERIALIZABLE: sets `x = x + 1`, commits | `x = 11` |
| T1 | reads `x`, sets `y = 100`, commits | sees `x = 0`; **the commit succeeds** |

T1 read `x` before T2 wrote it, and T2 read `y` before T1 wrote
it. So no serial order gives this result. Without T3, sm fails T1
with "not serializable", which is right.

The cause:

1. T3's write moves T2's version out of the row's current place.
2. `stamp_copy()` puts T2's `commit_ts` in the copy at once,
   though T1's snapshot is older.
3. A stamped version has no writer xid. `skip_version()` passes 0
   to `ssi_on_skip()`.
4. `ssi_on_skip()` finds no node for 0, and records no edge from
   T1 to T2.

- **Reach:** each row of a chained store, so every row store
  table of digres.
- **Not affected:** the compaction's stamp. It stamps only at or
  below the watermark, where no snapshot is older.
- **Fix, one of two:**
  - Look the writer's node up by its `commit_ts` when the version
    is stamped. This costs nothing on the common path, as only a
    SERIALIZABLE reader that passes a version pays for it. This
    is the recommended fix.
  - Keep the xid in a stamped copy, which costs 8 bytes a
    version.

### 3.2 A catalog value over 64 KB is refused

**Medium. Reproduced in SQL.**

- **Where:** `sm3/src/catalog/blob.cc`. A part of a definition is
  one sm2 tuple, at most 65,535 bytes. Only a view's query is cut
  into pieces.

```
CREATE TABLE k (x int, CHECK (x IN (1, 2, …, 450)));
ERROR:  could not create a check constraint:
        tuple: a row of 67730 bytes is longer than 65535
```

- 400 numbers are accepted and 450 are refused.
- digres stores the node text, which is much longer than the SQL.
  A text default of 70,000 characters takes 280,208 bytes, so one
  of about 16 KB fails.
- The same limit refused each of these: a column's default, `ADD
  COLUMN` with a default, an index expression, a partial index's
  predicate, and a generated column.
- PostgreSQL stores such a value out of line.
- **Fix:** cut every long value into pieces, as
  `view_query_piece()` does. The pieces need one helper, not one
  for each kind.

### 3.3 A forward seek of a tree index cursor can miss rows

**Medium. Reproduced in a unit test. No caller today.**

- **Where:** `cursor_seek()` (`sm2/src/tree/tree.cc:858`). It
  does not reset `done`.

1. Open a cursor over `k1`..`k9` with the upper bound `k8`.
2. Read `k1`. The batch holds the end of the range, so `done` is
   set.
3. Seek to `k5`, and read. The cursor says "end". It must give
   `k5`.

With no upper bound the same steps give `k5`, which is why the
present test passes.

- `idx_scan_seek()` and `sm_idx_scan_seek()` pass this on.
  Nothing in dg, aa or rel calls `sm_idx_scan_seek()`.
- The seek also drops the cursor's `wide` flag, and it accepts a
  move back, which the LSM index refuses.
- **Fix:** set `cursor.done = false` in `cursor_seek()`, or
  delete `sm_idx_scan_seek()`, as no one calls it.

### 3.4 A session can abort another session's prepared transaction

**Medium. Reproduced in rel. Not reachable from digres.**

- **Where:** `pending_prepared()` and `resolve_own()`
  (`sm1/src/xct.cc:120`). A session remembers only the gid of its
  prepared transaction.

1. Session A prepares `g`. Session B resolves it.
2. Session C prepares a new `g`.
3. A still holds the name `g`. `A.begin` fails with
   `SM_ERR_INTRANS`, and `A.abort` aborts C's transaction.

- **Fix:** keep the xid beside the gid, and compare both.

### 3.5 A committed row can read as aborted

**High, but the window is very small. Read, not reproduced.**

- **Where:** `chain_restore()` called from `rollback()`
  (`sm1/src/xct.cc:637`), and `stamp_copy()` in `chain_write()`
  (`sm1/src/chain.cc:647`, `:675`).
- Both ask for the status of a version's writer outside a read
  epoch. The comment in `reap_one()` says why the epoch is
  needed.
- The case: the CF:txn sweep deletes the writer's status between
  the read of the version and the question. The copy is then
  written with no stamp, and with an xid that has no record. Such
  a version reads as aborted.
- **Fix:** hold `db_read_enter` around both. It is one atomic
  write on a path that takes a latch already. Measure it, as
  `chain_write()` is a hot path.

### 3.6 `finish_drops()` can drop a column family without its lock

**Medium, rare. Read, not reproduced.**

- **Where:** `sm1/src/catalog.cc:324`. It ignores the result of
  `begin()` and of `lock_store(X)`.
- Its own comment says what the lock is for: a write to a dropped
  column family fails the whole RocksDB write group, with another
  session's commit record in it.
- A cancel that is pending while a GC run holds IX ends the wait
  for X. The code then drops the column family anyway. digres
  sets the thread's wait mask once (`miscinit.c:122`), and
  `HOLD_INTERRUPTS` does not change it.
- Its wait for the files polls each 1 ms, has no limit, and
  ignores an interrupt.
- **Fix:** if the lock fails, leave the store on the queue for
  GC, which is the net for it already.

### 3.7 One ICU upgrade makes a database impossible to open

**Medium. Read. The behavior is documented in `CATALOG.md`
§6.1.**

- `cat_open()` opens each collation at the ICU version it
  recorded. One that differs fails the whole open.
- So an upgrade of the system's ICU closes the whole database,
  also the tables with no collation. There is no way in to fix
  it.
- **Fix:** open the database, mark the collation, and refuse only
  the indexes that use it, until a `REINDEX`. PostgreSQL warns
  and goes on.

### 3.8 `DROP TABLE` waits for a session that holds no lock

**High. Reproduced in SQL.**

- **Where:** `finish_drops()` (`sm1/src/catalog.cc:324`) waits
  until the last copy of the store's handle is gone. A session
  keeps its copies in `store_handles` to the end of its
  transaction.
- The design (`GC.md`) counts on the table lock: no reader holds
  a copy while the drop holds X. A rollback to a savepoint breaks
  this. It releases the lock, and keeps the copy.

The wait alone:

| Session | Statement | Result |
|---|---|---|
| B | `BEGIN; SAVEPOINT s; SELECT count(*) FROM t; ROLLBACK TO s;` | the lock on `t` is released |
| A | `DROP TABLE t` | commits, and does not return until B's transaction ends |

The hang, if B then makes a table in the same transaction:

| Session | Statement | Result |
|---|---|---|
| B | `CREATE TABLE u (a int)` | waits for aa's commit order, which A holds |
| any other | `CREATE TABLE` | waits too |

- The wait breaks `sm/CODE.md` §7, which allows one wait in sm1
  that no cancel ends. This is a second one.
- A waits for B, and B waits for A. No deadlock check sees it, as
  neither wait is a lock of sm's.
- The end of both clients does not help, and
  `pg_cancel_backend()` does not either. Only a restart does. The
  log has one warning: "the drop of store N waits for a copy of
  its handle".
- `CREATE ROLE` and temporary tables still worked.
- **Fix, both parts:**
  - When a rollback to a savepoint releases a store's lock, erase
    the session's handle of that store. This removes the cause.
  - Give the wait a limit, and end it at an interrupt. The drop
    is committed, and the files go when the last copy does.
- aa's half of the hang, a wait that no cancel ends, is in
  `AA_REPORT.md`.

### 3.9 Smaller faults

All are read, unless the table says otherwise.

| Where | Fault | Severity |
|---|---|---|
| `sm1/src/access.cc:851` | `scan_seek()` to an exclusive start key: a chained cursor returns the excluded row, and an unchained one fails with `SM_ERR_INVALID` (reproduced) | Low |
| `sm/src/sm.cc:559` | `start_builder()`: if the sealer's thread cannot start, the btree reaper and the builder stay attached. Its two other failure paths detach them. See 1.58 | Low |
| `sm/src/sm.cc:661`, `:781` | A failure of `start_builder()` is ignored, so a database runs with no workers and no message | Low |
| `sm/src/sm.cc:771` | `sm_rmdb()` of a database in use stops its workers before it finds out that it must fail. A waiter in `sm_cat_index_wait()` can then get `SM_ERR_INVALID` | Low |
| `sm/src/sm.cc:723` | `sm_set_reaper_workers(-1)` asks for a huge number of threads | Low |
| `sm1/src/env.cc`, `init()` | A crash after `mkdir(global)` leaves a home that neither `sm_init` nor `sm_attach` accepts. The directories are not fsynced | Low |
| `sm1/src/fileset.cc` | The directory loops use the `++` that throws. `fileset_committed()` is `noexcept`, so a disk error there ends the process after a commit | Low |
| `sm1/src/session.h:118` | A rollback to a savepoint does not cut `dropped_locked`. Only a direct caller of sm1 can meet it | Low |
| `sm2/src/rel/rel.cc:614` | A failed update can add empty pointers to `held`, if a caller mixes `hold` true and false. sm3 never does | Low |
| `sm3/src/table/table.cc`, `tbl_truncate()`, `tbl_reopen()` | A failure after `close_rels()` leaves the handle with `rel == nullptr` | Low |
| `sm3/src/builder/builder.cc` | `builder_set_max_workers(0)` queues builds that no thread runs, and `builder_wait()` waits forever | Low |
| `sm3/src/builder/builder.cc:build_one` | A retryable error is tried again at once, with no pause and no limit | Low |
| `sm3/src/ddl/ddl.cc` | `drop_column()` leaves the default, the identity and the collation in the dropped column's record | Low |
| `sm3/src/colstore/sealer.cc` | `counts`, `cut`, `marks` and `fruitless` keep the entries of dropped tables | Low |

### 3.10 Gaps between the code and its contract

- **The evaluator must not call sm, and `sm.h` does not say so.**
  `still_has()` (`sm3/src/table/table.cc`) keeps its buffers in
  `thread_local` variables while it calls the host. A host whose
  function reads a table on the same thread would overwrite them.
  digres is safe: its evaluator never reads sm (`dg/EXPRINDEX.md`
  §4.3). Another host of sm is not told.
- **A unique index on `interval` takes both `P1M` and `P30D`**
  (reproduced in rel). `TYPE.md` §5.4 chose this, and digres
  refuses an interval key. sm accepts one with no warning, though
  SQL calls the two equal. Refuse it in `create_index()`, or say
  it in `sm.h`.
- **`ssi_max_entries` and `group_commit_us` are options that do
  nothing.** So the memory of SERIALIZABLE reads has no bound.
- **Free of a statement view before `sm_stmt_end()`** is a use
  after free, and `sm.h` does not forbid it.

## 4. Performance and memory

These are read, not measured. A change to a hot path needs your
approval first.

| Where | Cost | Suggestion |
|---|---|---|
| `drop_index()` of an LSM index | Every key goes into one `vector<string>`, then one erase each. A 100 M row index needs several GB. `LSMINDEX.md` records the erases, not the memory | Read and erase in batches; better, drop at commit as a tree does |
| `commit_txn()` (sm3) | Holds `cat->mu` exclusive over the fsync of a DDL commit. Every catalog lookup waits for the disk | Fsync first, then publish under the mutex |
| `lock_wake()` (sm1) | Every commit wakes every waiting writer, by one condition variable | One for each lock partition |
| `db_next_seq()` | One mutex for all sequences, held over a synced write | One for each sequence |
| `db_drop_store_cf()` | Holds `store_mu` exclusive over `DropColumnFamily` | Take the entry out, then drop |
| The CF:txn sweep (`gc.cc:456`) | Compacts every store each 1 M commits, and `gc_stop()` cannot cancel it | Pass `CompactRangeOptions::canceled` |
| `cat_get_fkey()`, `cat_get_namespace()`, `drop_table()` | Walk or copy a whole catalog map for one lookup. See 1.81 | A map by the key that is looked up |
| `rg_read_next()` (column store, by row) | Loops over every column of the table for each row, whatever the scan reads | Keep a list of the columns read |
| `may_hold()` | Compares each bound with each column's metadata, twice | `lower_bound`, as `merge_sketch()` does |
| Row groups closed by bytes | A commit queues a compaction at 2,000 deletes, but such a row group can hold 500 rows. It waits for a scan that does not skip it | Count to a fifth of the version's own rows |
| `cleanup_pass()` | One transaction each second for each old version, while an old snapshot lives | Ask for the watermark once, and pass over the rest |
| `ssi_read_range()` | Adds a range at each call, with no check for one held already. Writers walk the list | Merge with the last range |
| `page_drop()` | `purge` walks every frame of the pool for one page | Look it up by its key |

## 5. The API

### 5.1 What is good

- One header, `sm.h`, is the only entry. The layers below do not
  leak through it.
- The error state is one for each thread, with a code, a message
  and a retry flag. It is the same at each level.
- Pins check their generation, so a stale one fails with an
  error.
- `SM_API.md` documents each call.

`sm.h` has 209 functions. dg and aa call 176 of them. The other
33 have no caller in the product. rel calls 26 of the 33. Nothing
calls the last 7: `sm_collation_open`, `sm_collation_close`,
`sm_collation_version`, `sm_idx_scan_seek`,
`sm_set_rg_total_bytes`, `sm_tbl_probes` and `sm_tup_encode`.

### 5.2 Suggested improvements, in order of value

1. **Move the test calls to `sm_test.h`.** These are
   `sm_set_qa_nowait`, `sm_tbl_row_groups`, `sm_tbl_rg_job`,
   `sm_tbl_rg_deletes`, `sm_tbl_parked`, `sm_tbl_probes`,
   `sm_set_rg_rows`, `sm_set_rg_bytes`, `sm_set_rg_total_bytes`,
   `sm_seal_wait` and `sm_reaper_run`. A host must not see them.
2. **Give the long calls a struct.** `sm_cat_create_index` takes
   11 parameters, the last three `bool`. A caller that swaps two
   of them compiles. `sm_cat_create_table` has the same fault
   with `column_store`.
3. **Put the settings that come before the first open into
   `sm_env_options_t`:** `sm_set_toast`, `sm_set_index_evaluator`
   and `sm_set_reaper_workers`. The order of calls then cannot be
   wrong. Delete the two options that do nothing.
4. **Give cursors the generation check that pins have.** A cursor
   closed after the next `sm_begin` is a double free today, as
   `sm.h` says.
5. **One way to read columns.** `sm_row_scanopen_columns`,
   `sm_filter_*` and `sm_vec_scan*` read the same row groups,
   with two types for a predicate (`sm_col_bound_t` and
   `sm_pred_t`). Only one of them drops the rows that fail. Keep
   the vector scan, give it `sm_pred_t`, and build the others on
   it. Let it open with no column, for `count(*)`.
6. **Say what 1 means, by name.** It means no row, end, blocked,
   not analyzed, and conflict, by the call. `sm_savepoint`
   returns a depth in the same place. Use a small enum.
7. **Follow `CODE.md` §4 for the outputs.** A required output is
   a reference. `sm_waits_for`, `sm_tbl_fetch`, `sm_toast_fetch`,
   `sm_cat_sequence_def` and `sm_cat_fkey` take a pointer, and
   `sm_cat_view_def` takes a reference.
8. **Name a column in one way.** `sm_cat_drop_column` takes a
   name. `sm_cat_own_sequence`, `sm_cat_column_use` and the
   constraints take an attnum. Take the attnum everywhere.
9. **Use enums, not letters,** for the identity, the generated
   kind, and the foreign key's actions. `sm_index_def_t.error` is
   an `int` and should be `sm_errnum_t`.
10. **Delete what has no caller:** `sm_idx_scan_seek`, and its
    fault (§3.3) with it. There are also two kinds of sequence.
    aa uses `sm_mkseq` and `sm_nextseq` for its oids, and digres
    uses the catalog's. If aa moves to the catalog's, the first
    kind can go.
11. **Let `sm_index_key_spec_t` name a collation.**
    `sm_collation_open` is exported, but an index cannot use what
    it opens.
12. **Name the column in a NOT NULL error,** as `sm_errdup` names
    the row of a duplicate key.
13. **Let `sm_checkpoint` and `sm_tbl_compact` be interrupted.**
    Every other long call can be.

### 5.3 Inside the stack

- **sm1:** 14 `chain_*` calls repeat the versioned ones, and
  `rel.cc` chooses between them in about 15 places. The inserts
  have six forms (`_new`, `_sealed`, `_moved_in`, `_tombstone`,
  and others). One write call with an operation enum, on a store
  that knows its own kind, removes both.
- **sm1:** `fileset_get()` returns 1 if it finds the set and 0 if
  not. Every other read is the reverse.
- **sm3:** five operations on a row have about 20 functions: by
  `_id`, by key, by encoded key, and with or without a pin. One
  name type for a row, and an optional pin, leaves five.
- **sm3:** four test hooks are global `std::function` variables
  in the product's code. Put them behind one test struct.
- **Comments:** a doc comment names its document twice in several
  files (`tree.cc`, `index.cc`, `internal.h`), as after a bad
  search and replace. In `sm.cc`, two comments are above the
  wrong function (`:1401`, `:2285`), and `sm_tbl_delete` has
  none.

## 6. Missing tests

### 6.1 Tests for the bugs above

| Test | Layer |
|---|---|
| Write skew with a writer between the two, on a chained store, for an update and for a delete | mvcc (new scenario), rel, dg |
| Random SERIALIZABLE histories, each checked against the serial orders | sm1 unit. `TEST_REVIEW.md` §5 asks for it too, and it would have found §3.1 |
| A default, a check, an index expression, a predicate and a missing value over 64 KB | sm3, rel, dg |
| A tree cursor with an upper bound: a seek in the last batch, a seek after the end, a seek back | sm2 |
| `scan_seek()` to an inclusive and an exclusive start, for both kinds of store | sm1 |
| A gid prepared again by another session | sm1 (`test_2pc.cc`), rel |
| The CF:txn sweep between the read and the stamp of a copy | sm1, with a test hook |
| `finish_drops()` with an interrupt pending, while a GC run holds the store | sm1 |
| `cat_open()` with a collation of another ICU version | sm3 |
| `DROP TABLE` after another session read the table, rolled back to a savepoint, and stayed in its transaction | sm1 (`test_savepoint.cc`), rel, dg |

### 6.2 Functions that no unit test of their own level calls

This is from the coverage run of the unit suites alone. Some are
reached from a level above, by rel or by dg. A fault there is
then hard to place.

| Level | Not called by its own unit tests |
|---|---|
| sm0 | all of `log.cc` (0% of 31 lines): `set_log`, `log_v`, `fatal_v`, `log_enabled`; `sm_vfd_raw_fd`; `rfile_registry_dir` |
| sm1 | `insert_tombstone`, `insert_moved_in`, `wrote_over_moved_in`, `read_settled_versioned`; `chain_insert_sealed`, `chain_erase_sealed`, `chain_insert_moved_in`, `chain_insert_tombstone`; `lock_self_modified`; `load_cancel`; `xct_resolve`; `stmt_advance` |
| sm2 | `catkv_get_latest`, `catkv_trylock`; `idx_insert_unique`, `idx_find_latest`, `idx_vacuum`, `idx_reap_leaf`, `idx_create_tree`, `idx_drop_tree`, `idx_tree_size`, `idx_scan_rebound`; `rel_insert_at`, `rel_reinsert_at`, `rel_movein_at`, `rel_hide_sealed`, `rel_seal`, `rel_read_batch`, `rel_read_latest`, `rel_read_newest`, `rel_read_settled`, `rel_trylock`, `rel_range_size` |
| sm3 | `tbl_row_groups`; `tbl_update`, `tbl_delete`, `tbl_read` and `tbl_read_latest` by `row_key_t`; `tbl_row_key`; `stmt_advance` |

- **The largest gap is sm2's row layer** (`rel.cc` 75% and
  `index.cc` 78% of lines). Its calls for the column store and
  for tree indexes have no unit test at sm2.
- **There is no unit test of `sm.cc`.** Only rel, aa and dg reach
  the wrapper. 58% of its branches are never taken
  (`TEST_REVIEW.md`), most of them a check of an argument.

### 6.3 Regions that no unit test reaches

| Where | What |
|---|---|
| `sm3/src/colstore/filter.cc:147-245` | The filter's tests of `smallint`, `real` and `boolean` columns, and `<>`, on delta rows |
| `sm3/src/colstore/filter.cc:345` | `IS NULL` on a column with no ty type |
| `sm3/src/colstore/colstore.cc:1415` | A lookup of a row by `_id` in a row group whose `_id`s are not sorted |
| `sm3/src/analyze/sample.cc:145`, `:454`, `:709` | A sample that lists the slots left; a missing value in TOAST; a second round of runs on a sparse table |
| `sm3/src/builder/builder.cc:304` | A thread that cannot start |
| `sm3/src/catalog/session.cc:684`, `:779` | A commit that fails after sm1's; a rollback that crosses a `stmt` |
| `sm1/src/chain.cc:322-356` | `chain_under_commit_ts()` |
| `sm1/src/fileset.cc:681`, `:743` | A malformed version value; a set dropped during the sweep |
| `sm1/src/gc.cc:133`, `:295`, `:505` | The filter's doubt path; a sweep that fails |

### 6.4 Cases with no test at any layer

These are from the reading, and from the names of the test cases.

- A disk error in the directory loops of `fileset.cc`, and in
  `init()` cut short.
- `rel_update()` with `hold` true, then false, then a failure.
- `sm_rmdb()` of a database in use, while a session waits for an
  index.
- `tbl_truncate()` that fails after the rels are closed, then a
  use of the handle.
- A row group closed by its bytes, with a fifth of its rows
  deleted.

## 7. What to do first

1. Fix the wait of `DROP TABLE` for a handle that a rollback to a
   savepoint left.
2. Fix the lost SERIALIZABLE edge, with an mvcc scenario that
   fails on the old code.
3. Hold the read epoch in `rollback()` and `chain_write()`. Ask
   first, as it touches a hot path.
4. Cut long catalog values into pieces.
5. Check the lock's result in `finish_drops()`.
6. Reset `done` in `cursor_seek()`, or delete the call.
7. Write the random SERIALIZABLE test.
