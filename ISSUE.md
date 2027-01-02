# Issues

Open items found in the reviews of 2026-11-04 and 2026-11-05.
Each states what the code does now, and what closes it.

## 1. Bugs found by reading the code

Found 2026-11-05, while the module documents were written.

**Not reproduced, from reading alone:**

None open.

**Closed 2026-11-06:**

1. **A failed prepare leaked an SSI node.** `prepare` now does
   every step that can fail before `ssi_precommit`
   ([`XCTMGR.md`](sm/XCTMGR.md#101-prepare) §10.1). A test fails
   the prepare by a hook.
2. **The `CF:txn` sweep had no back-off**
   ([`GC.md`](sm/GC.md#86-the-pass-under-a-production-load-open)
   §8.6). A sweep now sets `sweep_floor` to the records it left,
   and the next starts only past that plus `txn_sweep_records`.

**Thread sanitizer, closed 2026-11-06.** Found by the dg review
(review at `bc43915c`); reproduced with `digres-tsan`
(`server.sh`) and a program that grows the session set.
`server.sh` and `run.sh` now pass under it with no report.

3. **`sm_detach()` raced `sm_closedb()`.** It read
   `env->sessions` without `env->mu`, which a session's thread
   holds to erase its own. It now reads a copy taken under the
   mutex.
4. **`start_builder()` raced the builder's threads.** A builder
   thread read `cat->btree_reaper` while `btree_reaper_attach()`
   set it, and the btree reaper's fields were set after the
   pointer. The btree reaper is now attached first, before any
   builder thread exists. Not in that review.
5. **`sm1::lock_status()` took sessions' `fp_mu` in the order of
   an `unordered_set`.** A rehash changes that order, so two
   calls took two in opposite orders: a cycle for the sanitizer,
   not a deadlock today, as the environment's `mu` serializes the
   calls and no other path holds two. It now takes them in
   address order ([`LOCKMGR.md`](sm/LOCKMGR.md#311-mutex-order)
   §3.11). The test lists the locks of a set that grows and
   shrinks; only the sanitizer sees the order.

**Closed 2026-11-08:** `resolve_own()` cleared `prepared_gid`
before it resolved. After a lease failure the transaction stayed
in doubt, and only its gid could resolve it. The session now
clears the gid only once the transaction is resolved, or gone. A
test fails the lease by a hook, then commits again.

**Closed 2026-11-08:** `drop_owned_sequences()` could miss an
`own_sequence` committed after the drop's snapshot, and leave a
Sequence that named a dropped table, which nothing could remove.
A test reproduced it at REPEATABLE READ. A commit that dropped a
table now sweeps the table's Namespace for such orphans, and
opening a database sweeps all Namespaces, for a crash between the
commit and the sweep
([`sm/SEQUENCE.md`](sm/SEQUENCE.md#35-orphan-sequences) §3.5).
The sweep costs a read of each Sequence record in the Namespace;
keeping the owners in memory would remove that cost (§3.5,
"Improvement").

**Closed 2026-11-08:** a write that conflicted at REPEATABLE READ
or above ran `xct_fail_retryable`, and so `discard`, with the
key's write latch held, in versioned and in chained stores.
`discard` takes no key latch, so it could not deadlock, but it
drops stores, and [`LOCKMGR.md`](sm/LOCKMGR.md#35-write-latches)
§3.5 says the latch is held only to check a key and put a
version. Another writer of any key that hashed to the same latch
waited for the drop. The latch is now released first. A hook
shows the latch free during the abort, in a test for each kind of
store. Only the error path changed.

**Closed 2026-11-08:** a Sequence's lease renewal held
`alloc_mu` across a synced write, once a block. `alloc_mu` is no
longer the commit sequencer's mutex (`commit_mu` is), but a
commit that renews the timestamp lease takes it under
`commit_mu`, so it waited for the Sequence's write. Sequences now
have a mutex of their own, `seq_mu`. A renewal still holds it
across the write, so draws on other Sequences wait; the mutex
is never held with `alloc_mu`. A hook shows `alloc_mu` free
during a renewal. No test at the mvcc, rel or dg layer can
express it: each needs the hook inside a renewal.

**Closed 2026-11-08:** a prepare after a bulk load was refused
for a reason that no longer held: the PREPARED record lists
explicit locks alone, not the keys written. A closed load now
prepares; an open one still does not (`XCTMGR.md` §10.1). A test
loads into two stores, as one batch and as files, prepares,
restarts, shows a writer of a loaded key blocked, and commits or
aborts by gid; `rel` prepares and aborts a load. The session's
`loaded` flag, which only barred the prepare, is gone. digres
refuses `PREPARE TRANSACTION`, so `dg` cannot reach it.

**Closed 2026-11-08:** a prepared `sm1::rmseq` leaked its lease
row in `CF:meta`: the prepared transaction did not carry its
dropped seqids, so its commit never deleted the leases. It
carries them now, and the PREPARED record lists them after
`dropped`, only if there are any, so an older record reads as
none (`sm/DBMGR.md` §6.5). A test for each case, in one process
and across a restart. Only sm1 can reach it: sm3 does not prepare
DDL, and `rel` and `dg` cannot read `CF:meta`.

**Closed 2026-11-08:** a cursor ended after its transaction was a
double free: the end of a transaction freed sm1's cursor, and
`sm_row_scanclose` and `sm_idx_scanclose` then freed it again.
The end of a transaction now closes its cursors and frees none. A
read on one fails with `SM_ERR_SCANCLOSED`; the caller's end
frees it, and the session's next begin or its close frees one
nobody ended. So a cursor ended between the end and the next
begin is safe, for sm2, sm3 and raw handles alike; one ended
after the next begin is still a double free. The cost is that a
cursor nobody ends lives until the next begin. A test in sm1 and
one in sm3 crashed with SIGSEGV before the change
(`sm/XCTMGR.md`, `sm/include/sm.h`).

**Closed:** `find_now()` at READ COMMITTED, with a row moved
since the statement's snapshot, gives the conflict with both
kinds of index. A test showed no failure. A move in the narrower
gap between its lookup and its read was not forced.

### 1.1 Bulk-load fallback ignores `lock_timeout`

**Closed 2026-11-08** by `09b80676`, reproduced the same day.
Found on branch `wip-insert-select-bulk`, at `62e7a3f2`. An
`INSERT ... SELECT` into a table with rows uses the loader's
ordinary insert fallback. A conflicting uncommitted key makes it
wait, but `lock_timeout` does not end that wait.

**Reproduce in two sessions:**

1. Create a nonempty table, then hold an uncommitted key in
   session A. Keep its transaction open.

   ```sql
   CREATE TABLE timeout_test (id int PRIMARY KEY);
   INSERT INTO timeout_test VALUES (1);
   BEGIN;
   INSERT INTO timeout_test VALUES (2);
   ```

2. Run the query insert in session B.

   ```sql
   SET lock_timeout = '100ms';
   SET statement_timeout = '900ms';
   INSERT INTO timeout_test
   SELECT i FROM generate_series(2, 2) i;
   ```

3. Observe `canceling statement due to statement timeout`
   (SQLSTATE `57014`). The expected error is
   `canceling statement due to lock timeout`
   (SQLSTATE `55P03`), after about 100 ms.
4. Run `ROLLBACK` in session A to release the key.

**Cause.** `smstore_load()` in
`dg/src/backend/access/sm/smstore.c` calls
`waiting(..., false)` for `sm_tbl_load_add()`. This disables
the lock timer even when `tbl_load_add()` falls back to
`tbl_insert()` in `sm/sm3/src/table/table.cc`.

The timer is disabled to keep sorting and file writes from
triggering a lock timeout. Arming it around every load call
would also count time spent doing that work, without a lock
wait. The fix must distinguish lock waits from load work.

**Regression test.** `dg/test/server.sh` now holds a key in
one session and checks that the query insert gets `55P03`
before its statement timeout. Both conflicts now pass: an
uncommitted key and an explicit row lock.

**Fix.** sm now reports lock waits to digres through
`sm_set_lock_wait_hook()`. The hook runs outside the wait mutex.
It arms a timer only when no caller armed one already. An
unexpired timer is disarmed when the wait ends. An expired
timer stays armed until the alarm handler reports it.

The tests also release a holder before the timeout, then run a
later query to confirm that the timer was disarmed. A bulk load
of 50,000 rows with a one millisecond lock timeout passes alone
and in eight sessions. The separate data-modifying CTE fallback
remains in place.

Smaller points:


### 1.2 A bulk load's sort was interrupted by a stale timer

**Closed 2026-11-09.** `dg/test/server.sh` failed once in a full
`make test` on `main` at `57991774`: a `COPY` into an empty keyed
table, a bulk load, failed with

```text
ERROR:  could not end a bulk load: sort: interrupted
```

**Cause.** A session's timeouts share one sm timer
(`timeout.c`), which raises `INTERRUPT_ALARM` on the session's
thread. PostgreSQL leaves that timer armed when a timeout is
disabled, as a SIGALRM that finds nothing due is harmless
(`schedule_alarm()`). In digres the stale ALARM still lands, and
a load's final sort (`check_interrupt()`, `sm/sm0/src/sort.cc`)
stops on any bit in the wait mask and cannot be retried.
`server.sh` starts its server with `authentication_timeout=1`:
each session's authentication timeouts, disabled at once, rang a
second later, in a COPY that had just started.

1. A session disables its last active timeout, or one of several;
   the timer stays set for the one disabled.
2. The timer fires with nothing due, during the load's final
   sort.
3. The sort fails with `SM_ERR_INTERRUPTED`, and the COPY with
   it.

Reproduced by `statement_timeout` set around a `SELECT 1`, then
cleared, then a COPY of 100,000 rows: 11 of 31 delays from 300
to 600 ms failed, every run.

**Fix.** `timeout.c` cancels the timer and takes its ALARM bit
when a timeout is disabled (`cancel_alarm()`), then arms it again
for the earliest timeout left, if any. No timer stays set for a
timeout that is gone.

**Test.** `dg/test/copy_alarm.sh`, sourced by `server.sh`, times
a COPY, then runs 16 COPYs with a stale `statement_timeout`
across the last half of that time: alone, and inside a
transaction whose `transaction_timeout` stays active. Without the
fix both fail; with only the cancel of the last timeout, the
second fails.

### 1.3 A bulk load failed under a harmless timeout, and could add a row twice

**Closed 2026-11-09.** Found while closing the stale timer above.

1. **With `client_connection_check_interval` set, every COPY bulk
   load failed**, `could not end a bulk load: sort: interrupted`,
   3 of 3. The check is an active timeout whose handler only
   looks at the client's socket, but its `ALARM` stopped the
   load's final sort, which cannot be retried.
2. **A load's row could go in twice.** `tbl_load_add()` puts a
   row into its rows' stream, then each index's. An index's sort
   could stop for an interrupt after the row went in, and
   digres's `waiting()` hands the row again when
   `CHECK_FOR_INTERRUPTS()` raises no error: a keyless table
   would hold it twice, under two `_id`s. Not seen, as the first
   failed the load first.

**Fix.** sm0's `sm_set_stop_fn()` and `sm_should_stop()`
(`sm/sm0/INTERRUPT.md` §5.1): work that cannot be retried asks
the host whether what is pending stops it. digres's
`InterruptsStopWork()` runs the `ALARM` handler, then says
whether `ProcessInterrupts()` would raise an error. A load's
streams stop for no interrupt as rows go in
(`interruptible_input`), and `tbl_load_add()` checks once, before
the row goes in.

**Tests.** sm0: the stop function judges a sort's interrupt, and
a sort with its input not interruptible stops only at its end.
sm3: a load's row interrupted leaves nothing, and goes in once
again. dg (`test/copy_alarm.sh`): a COPY under a 1 ms connection
check loads every row once, in each index; `statement_timeout`
still ends a COPY.

### 1.4 Small Sort runs skip interrupt checks

**Closed 2026-12-20 (was P2), introduced by `b71190a7`, and
fixed in part by `c0256206`.** After `b71190a7`, the Sort
checked for an interrupt when the number of unread records in
a run was a multiple of 4,096. A shorter run could reach EOF
without checking, even when the merge read more bytes. See
[the merge reader](sm/sm0/src/sort.cc).

**Reproduction on `b71190a7` and `83e33a34`.**

1. Spill a run of 26 records with 128-byte values and a
   32-byte read buffer.
2. Start the merge.
3. Read its first record.
4. Enable an interrupt in the thread's wait mask.
5. Raise that interrupt on the calling thread.
6. Continue reading. The merge returns all 25 remaining
   records and reaches EOF. On `9a493ce7`, the next call
   returned `SM_ERR_INTERRUPTED`.

**Partial fix.** The merge reader now checks after it has
consumed a buffer's worth of bytes. The sm0 test
"an interrupt stops the merge of a small run" passes.

**Mixed-size reproduction on `c0256206`.**

1. Spill one run with keys `a` and `b` and a 32-byte read
   buffer. Give `a` a 1-byte value and `b` a 128-byte value.
2. Start the merge.
3. Read `a`.
4. Enable an interrupt in the thread's wait mask.
5. Raise that interrupt on the calling thread.
6. Read the next record. The merge reads and returns `b`.
   On `9a493ce7`, this call returned `SM_ERR_INTERRUPTED`.

**Fix.** The merge reader also checks before it reads a record
that is not all in the buffer. That read takes more bytes from
the file than a buffer holds ([`SORT.md`](sm/SORT.md#111-interrupts)
§1.11).

**Tests.** sm0: "an interrupt stops the merge before a big record
is read" is the mixed-size reproduction, and fails on the reader
of `c0256206`.

### 1.5 Spill cleanup can crash during allocation failure

**Closed 2026-12-20 (was P2), found by inspection of
`83e33a34`.** `spill_open()` created the bucket ID vector
before the file vector. If allocation of the file vector
failed, the RAII deleter called `spill_free()`. The loop used
the ID vector's size to index the empty file vector. This could
crash the process before the caller handled the allocation
failure. See [spill construction and cleanup](sm/sm0/src/spill.cc).

**Fix.** A spill keeps its buckets in one vector of
`{id, file, rows}`, so one allocation can fail and
`spill_free()` walks what exists.

**Tests.** sm0: "spill: an allocation failure at any point"
fails each allocation of an open and 40 puts in turn, and
checks that no file is left. On the old code it aborts.

### 1.6 File set listing does not pin the statement snapshot

**Closed 2026-12-23 (was P1), found by inspection of `12acd6db`.**
`sm1::fileset_list()` calls `xct_view()` instead of
`xct_read_view()`. Under READ COMMITTED with a statement
boundary, a statement whose first read is `fileset_list()` does
not pin `stmt_snapshot_ts`. The next `sm1::read()` or
`sm1::scan()` pins a newer snapshot.

**Cause.** [The file set listing][fs-list-view] reads at
`xct_view(s)`. Two concrete failures follow:

1. In [a column store filter][filter-open-order],
   `col_scan_open()` lists RGs before `tbl_scan_delta()` pins
   the statement snapshot. Rows sealed between the two calls
   vanish from the scan.
2. In [columnar ANALYZE][sample-col-list], `sample_columnar()`
   lists RGs before `col_stats()` pins the snapshot. A
   concurrent compaction or elimination erases the stats key,
   and `col_stats()` fails with `SM_ERR_CORRUPT`.

Without a statement boundary, `tbl_filter_open()` and
`tbl_scan_columns()` also open the RG list and delta cursor in
opposite orders, risking missing or duplicate rows on a
concurrent seal.

**The fix.** `sm1::fileset_list()` now calls `xct_read_view()`,
unless `view_latest` is set. Under a statement boundary the
first listing of a statement takes its snapshot. The callers
in the filter and in ANALYZE need no change: the listing now
comes first and pins the snapshot for the reads after it.

**Test.** A test in `test_fileset.cc` lists in a statement,
commits a new file set and erases the first from another
session, and lists again. The second listing sees the first
set alone; before the fix it saw the second. The next
statement sees the second alone. The `mvcc` scenarios cannot
express file sets, and the sm3 and dg layers reach the same
call, so they have no test of their own.

**Not closed.** Without a statement boundary, `tbl_filter_open()`
and `tbl_scan_columns()` still open the RG list and the delta
cursor in opposite orders. A concurrent seal can then show a
row twice or not at all. Tracked as issue `1.24`.

**What closes it.** Call `xct_read_view()` in
`sm1::fileset_list()` when `view_latest` is false. Test a
READ COMMITTED statement that starts with `fileset_list()`
across a concurrent seal and a concurrent compaction.

[fs-list-view]: sm/sm1/src/fileset.cc#L861
[filter-open-order]: sm/sm3/src/colstore/filter.cc#L865
[sample-col-list]: sm/sm3/src/analyze/sample.cc#L428

### 1.7 Write by `_id` races with concurrent compaction and elimination

**Closed 2026-12-23 (was P1), found by inspection of
`12acd6db`.** `col_write()` looked up a row's place and read the
old row without locks, then ran `shadow_seen()` and
`hide_sealed()` after `tbl_delete_at()` or `tbl_update_at()`.

**Cause.** An elimination could move the row into the delta
store after the lookup found it in a row group, and before
`mark_deleted()` locked it. Reproduced with a test hook there
(`col_found_hook`):

1. **Double shadow marker.** For a writer older than a
   compaction, `eliminated_write()` wrote the moved-in row and
   its shadow marker, and the outer `col_write()` inserted the
   same marker again: an update failed with `key already exists`
   (`SM_ERR_DUPKEY`).
2. **A second tombstone** on a delete older than the seal: not
   reproduced. The delete went once, and `hide_sealed()` wrote
   nothing more.
3. **Unlocked `col_read()`.** A delete that pins the old row read
   it after the elimination, and failed with `column store: no
   row n` (`SM_ERR_NOTFOUND`).

**Fix.** [`col_write()`][col-write-race] takes the row's lock
before the lookup. An elimination only tries the lock
(`col_eliminate()`), and gives up on it if it is held, so a row
found in a row group stays there, and the old row read there is
the one written. An elimination before the lock leaves no row
in a row group, and the row is written in the delta store again
(`moved_back()`), as before.

**Tests.** `sm/sm3/test/test_colstore.cc`: "an update by _id
holds its row past its lookup", "a pinned delete by _id holds its
row past its lookup", "a delete by _id older than the seal holds
its row". Each fails without the lock. No other layer can put an
elimination between the lookup and the lock.

[col-write-race]: sm/sm3/src/table/table.cc#L1834

### 1.8 Batch scan breaks varlena alignment and over-reads by-ref fixed types

**Closed 2026-12-23 (was P2), found by inspection of `12acd6db`.**
`tbl_vec_batch_next()` copies delta rows into vector buffers
without aligning 4-byte varlena headers, and reads fixed-width
values from `&value` even for pass-by-reference types.

**Cause.** In [the delta batch packer][vec-batch-delta]:

1. Varlenas are appended back to back into `b.bytes` with no
   padding, violating [`ty_chunk_vec_t`][ty-vec-align]'s rule
   that 4-byte varlena headers are 4-byte aligned.
2. Fixed-width values copy `widths[i]` bytes from `&value`, an
   8-byte `sm2::datum_t`. For pass-by-reference fixed types
   (`decimal128`, `uuid`, `interval`, `name`), `value` is a
   pointer and `widths[i] > 8`. This copies pointer bytes plus
   8 to 56 bytes past the stack variable. `sm_vec_scanopen()`
   currently hides this by whitelisting only 8-byte-or-smaller
   fixed types.
3. For sealed RGs, `std::exchange(rg.cgs[attnum], nullptr)`
   turns any duplicate `attnum` from a direct `sm3` caller into
   a `missing_vec` of nulls or missing values.

**The fix.** In `tbl_vec_batch_next()`:

1. A 4-byte varlena header starts on a 4-byte boundary in
   `b.bytes`, padded with zero bytes.
2. A fixed type by reference copies its `widths[i]` bytes from
   the pointer, and a null is zero bytes. A fixed type by value
   copies from the datum as before.
3. A column named twice in `attnums` shares the vector of its
   first place, and `sm3.h` says so. `sm.h` still tells its
   callers to name a column once; that rule is unchanged.

**Tests.** In `test_colstore.cc`: delta rows of `w` with a
uuid and 1-byte and 4-byte varlenas mixed, whose bytes, nulls
and alignment are checked; and a sealed row group read with
`{0, 0}`. Before the fix both failed: the uuid bytes were
wrong, a header was misaligned, and the second vector was null.
`sm_vec_scanopen()` still takes only fixed types of 8 bytes or
less, so no test reaches this from `sm.h` or from dg; its
whitelist is unchanged.

**What closes it.** Align 4-byte varlena headers to 4 bytes in
`b.bytes`, check `type->byval` and zero-fill nulls for fixed
types, and reject or share duplicate `attnums`. Test mixed
1-byte and 4-byte delta varlenas and `decimal128` delta rows.

[vec-batch-delta]: sm/sm3/src/table/table.cc#L3620
[ty-vec-align]: ty/include/ty_chunk.h#L153

### 1.9 Temporary column store tables leak unput annex files on commit

**Closed 2026-12-23 (was P2), found by inspection of
`12acd6db`; reproduced on `da1a906c`.** A bulk load into a
temporary column store table that spilled annexed rows
(`> 2,048` bytes) to the delta store leaked its `annex.*` files
until the table was dropped or the session closed.

**Cause.** [The pending-key writer][fs-pending-temp] returns
early for temporary stores (`st.owner != nullptr`) without
adding the set to `s->fs_pending`. [Commit cleanup][fs-commit]
unlinks unput file sets only from `s->fs_pending`. For
permanent tables too, `rg_build_to_delta()` leaves abandoned
annex file descriptors open in `s->fs_appends` until commit or
abort.

**Fix.** [The pending-key writer][fs-pending-temp] lists a
temporary store's file set too, with no key, and a put of one is
listed. So [the commit][fs-commit] unlinks a temporary set that
no put names, as it does a permanent one's. The erase of the
pending keys skips a temporary store. An annex file that a load
leaves stays open until the transaction ends, as before: at most
one set of files for each load.

**Tests.** `sm/sm1/test/test_fileset.cc`, "a commit unlinks a
temporary store's file set it did not put";
`sm/sm3/test/test_colstore.cc`, "a temporary table's bulk load
leaves no annex of its delta"; and `dg/test/server.sh`, the
check of `tannex` (11 annex files for 10 row groups on the old
code). Each fails on the old code. It is no concurrency case,
so no mvcc scenario.

[fs-pending-temp]: sm/sm1/src/fileset.cc#L187
[fs-commit]: sm/sm1/src/fileset.cc#L368

### 1.10 Interleaved file sets across a savepoint can erase a live pending key

**Closed 2026-12-23 (was P2), found by inspection of
`12acd6db`; reproduced on `ff626c1f`.** Rolling back to a
savepoint could erase the pending key of a file set whose
pre-savepoint files remain on disk.

**Cause.** [The pending-key writer][fs-pending-dedup] checks
only `s->fs_pending.back()`. If a transaction writes to set A,
creates a savepoint, writes to set B, and writes another file
to set A, it appends a duplicate entry for A past the
savepoint. Rolling back to the savepoint calls
[file set discard][fs-discard], which erases A's pending key in
RocksDB while A's earlier files stay on disk unguarded against
a crash.

**Fix.** [The pending-key writer][fs-pending-dedup] lists a set
once, at its first file: it looks for the set in the whole list
(`made_files()`), not in the last entry alone. A new set costs a
pass over the transaction's sets, which is small beside the
writes of its files.

**Tests.** `sm/sm1/test/test_fileset.cc`, "a rollback keeps the
pending key of a set written before it". It fails on the old
code: the rollback erases the key of (1, 0), whose first file
stays. No level above sm1 interleaves the files of two sets
across a savepoint, and mvcc and dg cannot see a file, so only
sm1 tests it.

[fs-pending-dedup]: sm/sm1/src/fileset.cc#L187
[fs-discard]: sm/sm1/src/fileset.cc#L319

### 1.11 File set erase ignores RocksDB iterator errors

**Closed 2026-12-23 (was P3), found by inspection of `12acd6db`.** An I/O error
during `sm1::fileset_erase()` is reported as `SM_ERR_NOTFOUND`.

**Cause.** [The file set erase loop][fs-erase-iter] never
checks `it->status()` after iterating. When RocksDB stops early
on an error, `live` stays false and the call returns
`SM_ERR_NOTFOUND`.

**The fix.** `fs_write()` checks `it->status()` after the loop
and returns `set_status_error()`, as `fileset_list()` does. A
corrupt block now gives `SM_ERR_CORRUPT`.

**Test.** `test_fileset.cc` flushes and compacts a store, reopens
it so that no block is cached, flips a byte in its data file, and
erases the file set. Before the fix the call gave
`SM_ERR_NOTFOUND`; now `SM_ERR_CORRUPT`. The other layers reach
the same call, and `mvcc` cannot corrupt a file, so they have no
test.

**What closes it.** Check `it->status()` after the loop and
return `set_status_error()`.

[fs-erase-iter]: sm/sm1/src/fileset.cc#L728

### 1.12 Annex reader does not validate pointer fields before reserving memory

**Closed 2026-12-23 (was P2), found by inspection of
`12acd6db`.** A corrupt annex pointer could make `annex_read()`
request up to 4 GB and abort the process via `sm0::fatal()`, or
truncate the annex file number.

**Cause.** Neither [`parse_annex_ptr()`][annex-parse] nor
[`annex_read()`][annex-read] checks `p.size <= annex_max_value`,
`p.ver <= sm1::fileset_last_ver`, or `p.address` overflow
before calling `record.reserve(4 + p.size)` and computing
`static_cast<uint32_t>(address / file_bytes)`.

**Fix.** [`annex_read()`][annex-read] refuses, with
`SM_ERR_CORRUPT`, a pointer that `annex_add()` makes none of,
before it reserves memory or reads a file: a size past
`annex_max_value`, a version past `sm1::fileset_last_ver`, or a
record that ends past the last address or in a file past the
last file number. `parse_annex_ptr()` still says only whether
the bytes are an annex pointer, so a caller does not take a
corrupt one for a TOAST pointer.

**Tests.** `sm/sm2/test/test_annex.cc`, "an annex pointer no
annex makes is corruption": five bad pointers each fail without
a read of a file. On the old code each one is read, and two
return a value: the bad version, and the address whose file
number wraps to file 0. No other layer can write a corrupt
annex pointer without damaging the store's files.

[annex-parse]: sm/sm2/src/col/annex.cc#L130
[annex-read]: sm/sm2/src/col/annex.cc#L182

### 1.13 Chunk varlena decode relies on `std::string` avoiding SSO on move

**Closed 2026-12-23 (was P3), found by inspection of `12acd6db`.**
`ty_chunk_open()` stores raw pointers into a stack-local
`std::string body` and then moves `body` into `chunk->body`.

**Cause.** [`get_varlenas()`][chunk-varlena] populates
`chunk->ptrs` with addresses inside the local `body`, before
[moving `body` into `chunk`][chunk-move]. On libstdc++ this
avoids dangling pointers only because `rawlen + body_spare` is
at least 19 bytes (above libstdc++'s 15-byte SSO buffer). Under
libc++ (22-byte SSO) or a smaller `body_spare`, the move copies
inline bytes and leaves dangling pointers into the stack frame.

**The fix.** `ty_chunk_open()` makes the chunk first and
decompresses the body into `chunk->body`. The chunk lives on the
heap and never moves, so the pointers stay valid under any
string implementation. A fixed type, whose values are copied out,
frees the body at the end.

**Test.** `test_chunk.cc` reads back plain and dictionary text
chunks of 0 to 4 rows of 0 to 2 bytes. This test cannot fail
before the fix on libstdc++: no body there is short enough to
stay inline while it holds a varlena, as the issue says. It
guards a build on libc++, or a smaller `body_spare`. The whole
`ty` suite passes.

[chunk-varlena] populates
`chunk->ptrs` with addresses inside the local `body`, before
[moving `body` into `chunk`][chunk-move]. On libstdc++ this
avoids dangling pointers only because `rawlen + body_spare` is
at least 19 bytes (above libstdc++'s 15-byte SSO buffer). Under
libc++ (22-byte SSO) or a smaller `body_spare`, the move copies
inline bytes and leaves dangling pointers into the stack frame.

**What closes it.** Decompress directly into `chunk->body`, or
store the body in `std::unique_ptr<char[]>` as `chunk->fixed`
does.

[chunk-varlena]: ty/src/chunk.cc#L588
[chunk-move]: ty/src/chunk.cc#L1114

### 1.14 Column store filter, stats, and sealer validation gaps

**Fixed 2026-12-30 (was P3), found by inspection of `12acd6db`.**
There were four gaps in `sm3`:

1. **The assertion on the width of a dictionary code was off by
   one.** It allowed 32,768 rows in a CG, and the end of a run of
   codes is cast to `int16_t`. It did no harm: a CG has at most
   10,000 rows. The limit is now `INT16_MAX`.
2. **`tbl_scan_pruned()` did not check its filters.** A list
   longer than the table's columns crashed the process. No SQL
   reached it, as `sm.h`'s wrapper makes the list from the table's
   columns. It now refuses such a list, and a predicate on a
   dropped column, with `SM_ERR_INVALID`, as `tbl_filter_open()`
   does (`check_filters()`).
3. **`draw_rows()` rounded a small RG's share up.** 100 RGs of 11
   rows, where a full one has 100, stored 400 rows for `ANALYZE`,
   and their share is 330. The share is now rounded up as often
   as its fraction says. An RG stores at least one row still, so
   one of fewer than 334 rows, of a full 10,000, counts for more
   than its rows. That needs rows of 400 KB or more.
4. **`sealer_wait_idle()` could use a sealer that
   `sealer_detach()` had deleted**, or wait for ever. It now
   shares the sealer, and ends when the sealer is detached.

Tests: `sm/sm3/test/test_colstore.cc`. The first gap has no test
but its assertion. The scripts of `rel` and digres cannot reach
the others: the wrapper checks their columns, they see no stored
row, and a `rel` script has one thread, so it cannot detach while
it waits.

### 1.15 FX join API skips null, failed-state, exception, and plan checks

**Closed 2026-12-23 (was P2), found by inspection of `12acd6db`.** The FX join
entry points omit guards that `fx_open()` and `fx_next()`
enforce.

**Cause.** Three gaps exist in `fx/src/fx_join.cc`:

1. [`fx_join_next()`][fx-join-next] dereferences `join` without
   checking for null.
2. `fx_join_next()` records no `failed` flag, so a call after
   `-1` re-enters corrupted state instead of returning
   `FX_ERR_INVALID` as `fx.h` requires. It also catches only
   `std::bad_alloc` instead of `...`, letting other exceptions
   cross the API.
3. [`check_join_plan()`][fx-check-join-plan] never validates
   `p.kind` against `FX_JOIN_INNER..FX_JOIN_ANTI` and never
   checks `fx_type_width(t) != 0` on `probe_columns` or
   `build_columns`. An unknown column type gives width 0 and
   corrupts layouts.

**The fix.** In `fx/src/fx_join.cc`:

1. `fx_join_next()` returns `FX_ERR_INVALID` for a null join.
2. `fx_join_t` has a `failed` flag, set when a call returns -1
   or throws. A later call returns `FX_ERR_INVALID`. The call
   catches `...`, as `fx_next()` does, and gives `FX_ERR_NOMEM`.
3. `check_join_plan()` refuses a kind outside `FX_JOIN_INNER`
   to `FX_JOIN_ANTI`, and a probe or build column of a type
   with no width, as `FX_ERR_INVALID`.

`fx.h` says so.

**Tests.** In `test_join.cc`: four more plans the join refuses
(an unknown kind, an unknown type off the key on each side, an
unknown type as the key), and a case with a null join, a source
that throws a `std::runtime_error`, and a call after the
failure. Before the fix the four plans were accepted, and the
null join crashed with SIGSEGV. dg calls `fx_join_next()` in
`fx_scan.c`, so its suite ran too.

**What closes it.** Mirror `fx_next()` and `fx_plan_check()`: add
a null check, a `failed` flag, and `catch (...)` in
`fx_join_next()`, and validate `kind` and all column types in
`check_join_plan()`.

[fx-join-next]: fx/src/fx_join.cc#L930
[fx-check-join-plan]: fx/src/fx_join.cc#L254

### 1.16 Dictionary-encoded `d128` columns make misaligned reads in FX

**Closed 2026-12-23 (was P2), found by inspection of
`12acd6db`.** Gathering a dictionary-encoded `TY_EVAL_D128`
column in FX dereferenced a possibly 8-byte-aligned
`ty_int128_t *`.

**Cause.** [`load_column()`][fx-load-col] aligns flat
`TY_EVAL_D128` vectors to 16 bytes, but [the dictionary
branch][fx-load-dict-d128] passed `vec.values` straight to
[`gather<ty_int128_t>()`][fx-gather]. `ty_chunk_vec_t`
guarantees only 8-byte alignment for `values`, so `d[codes[r]]`
was an unaligned 128-bit load (undefined behavior). In addition,
`col.flat` was a `std::vector<uint8_t>`, whose type does not
guarantee 16-byte alignment.

**The fix.** `gather()` copies each entry with `memcpy`. `flat`
now uses an allocator that aligns its block to 16 bytes. A test
gives a dictionary of `d128` values 8 bytes into its buffer; under
`make -C fx asan` it reported `load of misaligned address` before
the change, and reports nothing now.

[fx-load-col]: fx/src/fx_exec.cc#L346
[fx-load-dict-d128]: fx/src/fx_exec.cc#L373
[fx-gather]: fx/src/fx_exec.cc#L246

### 1.17 `RIGHT` and `FULL` hash joins fail when NULL build keys exceed memory

**Closed 2026-12-23 (was P2), found by inspection of
`12acd6db`.** A `RIGHT` or `FULL` hash join whose NULL-key build
rows exceeded `memory_limit` failed with `FX_ERR_LIMIT` instead
of emitting those rows.

**Cause.** [`build_all()`][fx-join-build] kept NULL-key build
rows when `outer_build` was true and put them into the hash
partitions. Every NULL key hashes to `NULL_HASH`, and
`mix64(NULL_HASH ^ seed)` sends all of them to the same bucket at
every spill level. When they exceeded `memory_limit`,
[`open_next_child()`][fx-join-hot-key] rejected the partition as
one hot key that cannot split (`the build rows of one key outgrow
the memory limit`), even though NULL build keys never match any
probe row.

**The fix.** `build_all()` gives a NULL-key build row to the
result as it reads it, with a null for each probe column, and
keeps it in no partition. When the result is full, `build_all()`
returns, `fx_join_next()` gives the batch, and the next call
resumes in the same build batch. A join with no spill also gives
these rows now, as they use no memory. The hot-key check no
longer counts them.

**Test.** `test_join.cc` joins 3,000 and 25,000 NULL-key build
rows under a limit of 20,000, with a spill and with none, for
`RIGHT` and `FULL`. It failed with `FX_ERR_LIMIT` before the
change.

[fx-join-build]: fx/src/fx_join.cc#L420
[fx-join-hot-key]: fx/src/fx_join.cc#L818

### 1.18 `fx_sm_next()` interns deleted rows of flat text key columns

**Closed 2026-12-23 (was P2), found by inspection of
`12acd6db`.** A query that groups by a flat text column could
retain deleted keys in memory, or fail on a deleted row's value
stored out of line or compressed.

**Cause.** [The text-key loop in `fx_sm_next()`][fx-sm-text]
called `interned[i].number_of(in[r])` for every non-null row of a
flat column without checking `src->deleted[r]`. Deleted rows
stayed in `interned_t` for the full scan, and a deleted row stored
out of line or compressed could raise `a key of a column store
table is out of line` even though the row is invisible to the
query.

**The fix.** The loop skips a deleted row of a flat column before
`number_of()`. A dictionary's entries are all interned, as the
codes of a live row name them.

**Test.** `fx_decimal.sh` deletes the delta rows of the third key
and compares the groups with the row store. It cannot fail before
the change: the deleted rows' values are fetched without error,
and an interned key that no live row has makes no group. The
error needs a key that is compressed or external, and no such key
was found to reach fx: an unbounded `text` key stayed on
PostgreSQL's executor in the trials.

[fx-sm-text]: dg/src/backend/access/sm/fx_scan.c#L197

### 1.19 `fx_group_table_t` rejects small `memory_limit` values

**Closed 2026-12-25 (was P3), found by inspection of `12acd6db`,
reproduced on `282adead`.** Grouped aggregation failed with
`FX_ERR_LIMIT` (`the memory limit holds no group`) whenever
`memory_limit` was below about 288 KiB.

**Cause.** Unlike `fx_join.cc`, which scales `block_bytes` to
`min(256 KiB, memory_limit / 64)`, `fx_group_table_t::init()`
fixed a block of rows at 256 KiB, and the first table at 4,096
entries (32 KiB). `entries_fit()` was always false below 288
KiB, even when the limit could hold many groups. dg kept fx's
budget at 1 MiB or more for this reason, below `work_mem` times
`hash_mem_multiplier` when `work_mem` is small.

**The fix.**

- **A block is a sixty-fourth of the limit,** at most 256 KiB,
  and at least one row ([`init()`][fx-group-init]), as in
  `fx_join.cc`. At dg's default budget of 8 MB a block is 128
  KiB, and the table holds more groups before it spills.
- **The first table may be smaller than 4,096 entries,** down to
  2, the smallest that takes a group
  ([`find_or_create()`][fx-group-least]). A limit with room for
  4,096 entries takes them, as before.
- **dg gives fx `work_mem` times `hash_mem_multiplier`** with no
  floor ([`scan_memory()`][fx-scan-memory]): 128 kB at the least
  `work_mem` of 64 kB.

**Tests.** `test_spill.cc`: 1,000 keys under limits from 1 KB to
280 KB give the groups of the run with no limit, through files;
before the fix 1 KB failed. Four tests are moved to 170 KB and
300 KB, so that the table keeps the shape they test: it holds
about 1,180 groups at 300 KB, and at 170 KB it fills to its
threshold of 2,730 groups. `fx_scan.sh`: 2,700 groups with
`work_mem` of 64 kB give the row store twin's answer through fx's
files; with the floor no fx file was made.

[fx-group-init]: fx/src/fx_group.cc#L141
[fx-group-least]: fx/src/fx_group.cc#L322
[fx-scan-memory]: dg/src/backend/access/sm/fx_scan.c#L442

### 1.20 Skipped and abandoned FX join spill files stay on disk until root close

**Closed 2026-12-25 (was P3), found by inspection of `12acd6db`,
reproduced on `6a886176`.** Unneeded join spill files remained on
disk and counted against `temp_file_limit` until the join level
that wrote them closed: for level 0, the root join.

**Cause.** [`open_next_child()`][fx-join-skip] skipped
partitions with `!run` without dropping their spill files, and
[`~concat_t()`][fx-concat-dtor] closed only `cur`, and did not
call `sm0::rfile_drop()` on the unopened files in
`files[next_file..]`. The writer of the level dropped them when
the level closed.

**The fix.** `open_next_child()` drops the files of a skipped
partition at once. `~concat_t()` drops every file it did not
open. A file dropped twice is safe: sm0 never reuses an id, and
the second drop finds an empty entry. No child is closed today
before it reads its files to the end, so the second part has no
test.

**Tests.** `test_join.cc`: an inner join of 3,000 build rows of
900 keys with 20 probe rows of one key, under a limit of 20,000,
has no live file at its end, before its close. Before the fix 12
files were live.

[fx-join-skip]: fx/src/fx_join.cc#L882
[fx-concat-dtor]: fx/src/fx_join.cc#L140

### 1.21 `columnar_values()` skips type-length checks on stats rows

**Closed 2026-12-23 (was P2), found by inspection of
`397f983e`.** A corrupt stats row could make `ANALYZE` read out
of bounds past its aligned scratch buffer instead of returning
`SM_ERR_CORRUPT`.

**Cause.** [`rg_row_next()`][rg-row-next] checks only that the
2-byte length fits in `cur.rest`, and
[`columnar_values()`][col-vals] copies the slice into `own` and
passes it to [`to_datum()`][col-to-datum] with no type check:

1. Fixed-width columns (`col.type->len >= 0`): `bytes[i].size()`
   is not compared against `col.type->len`. A corrupt short value
   for a by-reference fixed type (`decimal128`, `interval`,
   `uuid`) leaves fewer than `len` bytes in `own`, and
   `sm2::datum_bytes()` reads `len` bytes past `own`. A
   wrong-size `byval` value silently decodes the wrong width.
2. Varlena columns (`col.type->len < 0`): `bytes[i]` is not
   checked to be non-empty or to match its varlena header length.
   A corrupt 0-byte value or oversized header makes
   `sm2::datum_bytes()` read past `own`.
3. Trailing data: neither `rg_stats_decode()` nor
   `analyze_table()` checks that `cur[i].rest` is empty after the
   last column.

Previously, `sm2::tup_decode()` validated fixed widths and
varlena bounds before returning a datum.

**Fix.** [`columnar_values()`][col-vals] checks each value: a
fixed-width one has its type's width, before its datum is made; a
varlena is not empty, and is as long as its header says, read by
`sm2::datum_bytes()` from a zeroed copy. `analyze_table()` checks
that no row holds a value past the table's columns. Each mismatch
is `SM_ERR_CORRUPT`.

**Tests.** `sm/sm3/test/test_colstore.cc`, "ANALYZE refuses a
stored row its types do not frame": an int4 of 3 bytes, an empty
varlena, a varlena whose header says 5 bytes of 2, and a value
past the last column. Each is accepted without the checks.

[rg-row-next]: sm/sm3/src/colstore/colstore.cc#L259
[col-vals]: sm/sm3/src/analyze/analyze.cc#L138
[col-to-datum]: sm/sm3/src/colstore/colstore.cc#L132

### 1.22 Wide-row `dg` tests fail when `sm` has `NDEBUG`

**Closed 2026-12-28 (was P3).** Found by inspection of
`397f983e` and `21b30211`. `dg/test/estimate_drift.sh` and
`dg/test/fx_decimal.sh` failed on a release build, or on a `dg`
build linked against an `sm` built without `DEBUG=1`.

**Cause.** A release sm's row groups are full at 10,000 rows or
128 MiB ([`rg_default_bytes`][rg-def-bytes]). A debug sm's are
full at 1,000 rows or 1 MiB. dg cannot set them. Five checks need
the debug sizes:

1. The 20 ranges of `id` in `estimate_drift.sh`. The table has
   30 row groups, not 300, so `ANALYZE` samples 900 rows: 9 for
   a range of 3,000. Two of the 20 estimates fell outside 40%.
2. The wide rows in `estimate_drift.sh`: 32 rows of
   72 KB fill no row group, so `ANALYZE` writes no column
   statistics.
3. Step 5 of `fx_decimal.sh`, and step 6 on its
   tables: 2,000 wide rows fill no row group, so the planner
   declines fx.
4. Step 7 of `fx_decimal.sh`: 2,000 rows fill no row group, for
   the same result.

**The fix.** Each script reads `digres --build`. On an sm built
with `-DNDEBUG`, it skips those checks
([`estimate_drift.sh`][drift-skip],
[`fx_decimal.sh`][fx-dec-skip]), and says so in its `PASSED`
line. The suites run on the debug build, which runs every
check.

[drift-skip]: dg/test/estimate_drift.sh#L178
[fx-dec-skip]: dg/test/fx_decimal.sh#L248
[rg-def-bytes]: sm/sm3/src/colstore/colstore.h#L71

### 1.23 `sq` shares one `.flags` stamp across debug and release, and `.flags` omits `CXX`

**Closed 2026-12-25 (was P3), found by inspection of `ccd759be`,
reproduced on `23228f8b`.** The flag stamps in `dg/Makefile` and
`sq/Makefile` made needless rebuilds across flavors and missed
compiler switches.

**Cause.** Three gaps were in the stamp rules:

1. `sq/Makefile` made `$(LIB_OBJS)`, `$(TEST_OBJS)` and
   `$(REL_OBJS)` share one `build/.flags` file. Alternating
   `make -C sq OPT="-O0 -g"` and `make -C dg release` rewrote
   `build/.flags` on every switch and rebuilt the unchanged
   flavor: 14 release objects.
2. `REL_LIB_CXXFLAGS` stripped only `-O1 -g` from
   `LIB_CXXFLAGS`, so other flags passed in `OPT` leaked into
   release objects.
3. Neither `dg/Makefile` nor `sq/Makefile` had `$(CXX)` in its
   stamp, so a change of compiler reused objects built by the old
   compiler.

**The fix.** sq's release objects have a stamp of their own,
[`build/rel/.flags`][sq-flags]. Their flags are built from
`BASE_CXXFLAGS` with `REL_OPT`, and not from `LIB_CXXFLAGS`, so
`OPT` does not reach them ([`REL_LIB_CXXFLAGS`][sq-rel-flags]).
Each stamp of sq and [dg][dg-flags] starts with `$(CXX)`.

**Tests.** By hand, on a copy of sq: after a build of both
flavors, `make OPT="-O0 -g" build/libsq.a` then `make
build/libsq-release.a` compiles no release object (14 before); an
`OPT` of `-fno-inline` does not reach `build/rel/src/error.o` (it
did before); `CXX=/usr/bin/g++` compiles every release object
again; a second make with nothing changed compiles nothing. No
suite tests the Makefiles: such a test builds sq twice, and would
add about 30 seconds to each run.

[sq-flags]: sq/Makefile#L131
[sq-rel-flags]: sq/Makefile#L117
[dg-flags]: dg/Makefile#L267

### 1.24 Column store scans without a statement boundary lose or duplicate rows on a concurrent seal

**Closed 2026-12-23 (was P2), split from closed issue `1.6`
after `96d5078b`; reproduced on `7d78f06f`.** Under READ
COMMITTED with no `sm1::stmt_begin()`, a column store scan
opened its RG list and its delta cursor at two different
snapshots, so a concurrent seal dropped or duplicated rows.

**Cause.** Without a statement snapshot, neither open order is
safe on its own:

1. [`open_filter()`][filter-open-rg] (`tbl_filter_open()`) calls
   `col_scan_open()` before `tbl_scan_delta()`. A seal between
   the two calls moves rows out of the delta store into a new RG
   not in the list, so those rows vanish from the scan.
2. [`tbl_scan_columns()`][scan-cols-delta] and
   [`tbl_scan_filtered()`][scan-filt-delta] open the delta cursor
   (`sm2::rel_scan()`) before `col_scan_open()`. A seal between
   the two calls leaves rows in the delta snapshot and puts them
   in the new RG, so those rows appear twice.

Note that changing the open order alone trades missing rows for
duplicate rows (or vice versa): both opens must share one
snapshot.

**Fix.** Each of the three opens runs in [a statement of its
own][one-snapshot] under READ COMMITTED when no statement runs:
the RG list and the delta cursor take its one snapshot, which the
cursors keep after it ends. A statement that runs already gives
that snapshot, so nothing changes for digres, whose every scan is
in one. A statement of an open costs no read and no write.

**Tests.** `sm/sm3/test/test_colstore.cc`, "a scan with no
statement reads past a seal between its opens": a test hook
(`col_open_hook`) runs a seal between the two opens, for each of
the three. On the old code, `tbl_scan_columns()` and
`tbl_scan_filtered()` give 250 of 150 rows, and the filter 50.
digres always scans in a statement, and mvcc and rel cannot run
a seal between two opens, so only sm3 tests it.

[filter-open-rg]: sm/sm3/src/colstore/filter.cc#L865
[scan-cols-delta]: sm/sm3/src/table/table.cc#L2807
[scan-filt-delta]: sm/sm3/src/table/table.cc#L2839
[one-snapshot]: sm/sm3/src/colstore/colstore.h#L598

### 1.25 `at_one_snapshot()` ends its snapshot before RG reads, and `sample_columnar()` omits it

**Closed 2026-12-24 (was P2), found by inspection of
`e8a158a9`; reproduced on `43e837c2`.** Under READ COMMITTED
with no statement boundary, a column store scan could still lose
a concurrently updated RG row after open, and
`sample_columnar()` split its snapshot across reads.

**Cause.** Three gaps remain in
[`at_one_snapshot()`][one-snap-25] and its callers:

1. `at_one_snapshot()` calls `stmt_end(s, outer)` as soon as
   `col_scan_open()` and `sm2::rel_scan()` return. The delta
   cursor keeps that snapshot (`T0`), but
   [`col_scan_advance()`][col-scan-adv] calls `may_hold()` and
   [`col_dead()`][col-dead-25] later, after `stmt_end()` unpins
   the statement. If another session updates an RG row at
   `T1 > T0`, `col_dead()` reads the delete marker at `T1` and
   skips the row, while the delta cursor at `T0` misses the new
   version: the row vanishes from the scan. A concurrent
   compaction and cleanup can also erase the RG's filter keys and
   markers before `col_scan_advance()` reads them.
2. [`sample_columnar()`][sample-col-25] is not wrapped in
   `at_one_snapshot()`. With no statement, a concurrent
   compaction or elimination between `fileset_list()` and
   `col_stats()` still fails with `SM_ERR_CORRUPT`, and a
   concurrent seal before `tbl_scan_delta()` miscounts rows.
3. If `open()` fails with an error that aborts the transaction,
   `(void)stmt_end(s, outer)` fails with `SM_ERR_NOTRANS` and
   overwrites `sm1::errnum()` and `sm1::errmsg()`.

**Fix.**

1. `at_one_snapshot()` keeps its statement on the scan's
   `col_scan_t`. [`col_scan_advance()`][col-scan-adv] resumes
   it for its reads ([`at_snapshot()`][at-snap-25]):
   `may_hold()` and `col_dead()` read at `T0`. The transaction's
   own snapshot holds back GC, so the versions `T0` sees stay.
2. `sample_table()` runs `sample_columnar()` in
   `at_one_snapshot()`.
3. [`end_keeping()`][end-keeping] ends the statement, and keeps
   the error of a call that failed.

A statement that runs already gives the snapshot, so nothing
changes for digres, whose every scan is in one. The cost is two
copies of a statement's state for each RG a scan opens, only with
no statement.

**Tests.** `sm/sm3/test/test_colstore.cc`:

- "a scan with no statement reads past an update after its
  opens": another session updates an RG row after each of the
  three opens. On the old code, each scan gives 149 of 150 rows,
  without the updated row.
- "a sample with no statement reads past a seal between its
  reads": `col_open_hook` seals between the RG list and the delta
  store. On the old code, the sample counts 50 of 150 rows.

No test shows the lost error. sm3's tests can end a transaction
in the open only by `abort` or `prepare`, and then the open and
`stmt_end()` fail with the same error. digres always scans in a
statement, and mvcc and rel cannot run a write between a scan's
open and its reads of an RG, so only sm3 tests it.

[one-snap-25]: sm/sm3/src/colstore/colstore.h#L598
[col-scan-adv]: sm/sm3/src/colstore/colstore.cc#L1034
[at-snap-25]: sm/sm3/src/colstore/colstore.h#L628
[end-keeping]: sm/sm3/src/colstore/colstore.h#L573
[col-dead-25]: sm/sm3/src/colstore/colstore.cc#L745
[sample-col-25]: sm/sm3/src/analyze/sample.cc#L420

### 1.26 Hot-key join fails with `FX_ERR_LIMIT` when `group_fits()` disagrees with `fits()`

**Closed 2026-12-24.** A hash join whose build side was one hot
key failed with `FX_ERR_LIMIT` after 10 spill levels, if its
rows and their table passed `group_fits()` but not `fits()`.
`fits()` also counts one more block and a larger table. In
digres, 86,500 rows of one key failed at the default join budget.

`open_next_child()` now keeps the rows in memory when one
partition holds all the build rows, one level or more down,
whatever their size. When the rows pass `group_fits()`, the join
goes past its limit by part-full blocks only: at most 16 blocks,
a quarter of the limit. Tests are in `fx/test/test_join.cc` and
`dg/test/fx_scan.sh`.

### 1.27 A shutdown after `join.sql` aborts with a double free

**Fixed 2026-12-28** (`dg/WORKNOTE.md` step 513). Reproduced at
`b797e3e0`, debug build. Found by running, not by reading. The
release build was not tried.

The server aborts in its fast shutdown with `double free or
corruption (!prev)`.

**Reproduce.** On a fresh data directory, start `dg/build/digres`,
run these two files with `psql`, then send `SIGINT` to the
server:

```
dg/test/pgregress/sql/test_setup.sql
dg/test/pgregress/sql/join.sql
```

`make pgregress` does not show it.

**Stack**, under `gdb`, outermost last:

```
free of std::vector<sm3::pin_t *>
sm3::session_t::~session_t()      sm/sm3/src/catalog/internal.h
sm3::session_close()              sm/sm3/src/catalog/session.cc
sm_detach(env, force=1)           sm/src/sm.cc
detach_sm()                       dg/.../utils/init/datadir.c
proc_exit()
ExitPostmaster()
```

So a session was still open at the detach.

**Cause, found 2026-12-28** with AddressSanitizer: a
heap-use-after-free at `sm/src/sm.cc:590`. Two threads close one
`sm` session.

1. A backend ends in `proc_exit()`. `backend_thread_main()`
   queues it for the postmaster as ended.
2. Only then does the thread run `session_thread_end()`.
   `tcb_free()` frees its session on `pg_global`, which calls
   `sm_closedb()` (`pg_global_session_free_t`).
3. The postmaster sees no backend left, and calls
   `sm_detach(env, 1)`, which lists that session and closes it
   too. `sm.cc` says a forced detach must not run beside an
   `sm_closedb()` of the same session.

`valgrind` showed no error in one run: it runs one thread at a
time. Without it the server aborted in 6 runs of 6.

**Fix.** `session_state()` (`pg_global.c`) adds an
`on_proc_exit` callback that closes the session, so it is closed
before the thread is queued. A check in `dg/test/server.sh`
fails without it.

### 1.28 A row file takes writes after a failed one, and loses rows

**Closed 2026-12-28 (was P3), reproduced on `5c0b3ff0`.** Found by
a check of sm0 against the fixes of hop, whose record files had
the same fault in another form (HOP-088).

`flush_buffer()` in `sm/sm0/src/rfile.cc` empties the write buffer
before it writes. When a write failed, the rows of the buffer were
gone, but the file took the next row, and `rfile_close()` and
`spill_close()` returned 0. With 100 rows of 32 bytes, a buffer of
256 bytes and one refused write, 99 puts and the close succeeded,
and 91 rows came back.

No caller is known to go on after a failed write: fx refuses it.

**The fix.** A row file whose write failed stays failed: each
later write, flush and close that keeps the file returns -1, with
the first error. The handle's buffer goes at the failure, so the
usual write needs no test for it.

**Tests.** sm0: "rfile: a file whose write failed stays failed",
for records and raw rows, and "spill: a close after a failed write
fails".

### 1.29 A spilled aggregation keeps a file on disk after it is read

**Closed 2026-12-28 (was P3), reproduced on `5c0b3ff0`.**

A child of a grouped aggregation in `fx/src/fx_exec.cc` closed its
source only in its destructor. Its spill file stayed on disk, and
counted against `temp_file_limit`, while its own children ran.
[`SPILL_PLAN.md`](fx/SPILL_PLAN.md) §5 says that fx deletes a file
when a child has read it, and the join did.

**The fix.** A child closes its source at the end of its input.

**Tests.** `fx/test/test_spill.cc`: "spill: a file goes when it is
read". No test in dg: a statement cannot see the order in which
the files go.

### 1.30 FX and sm0 do not clean up after some failed allocations

**Closed 2026-12-28 (was P3), reproduced on `5c0b3ff0`,** with an
`operator new` that fails once at a given call.

digres does not reach this: the new-handler of `sm1::attach`
aborts the process ([`CODE.md`](sm/CODE.md)). It is for a program
that uses fx alone, where `fx.h` promises `FX_ERR_NOMEM`.

**Cause.**

- `real_fd()` in `sm/sm0/src/vfd.cc` set `fd` before it inserted
  the slot in `lru`. If the insert threw, `sm_vfd_close()` later
  erased an iterator that was freed: a use after free.
- `sm_vfd_open()` lost the open fd if a later step threw, and the
  file stayed on disk.
- `sm_vfd_close()` could throw in `free_slots.push_back()`. A
  destructor calls it, so the process ended.
- `rfilescan_open()` in `sm/sm0/src/rfile.cc` leaked its handle
  if the scan could not be made. The handle holds the registry,
  so no file of it was deleted.
- `new_row()` in `fx/src/fx_join.cc` leaked a block if
  `blocks.emplace_back()` threw. By reading: `open_next_child()`
  could leak a source, and `setup()` in `fx_exec.cc` a program.

**The fix.** No `catch` is added in sm0, as its rules say.

- A slot of the fd cache owns one list node for its life. The
  node moves between the lists of open, evicted and free slots,
  which takes no memory. An open makes its slot before it opens
  the file.
- `flush_buffer()` keeps its bytes until they are written, so a
  throw on the way loses no row.
- The rest have an owner before the next step that can fail.

**Tests.** sm0: "spill: an allocation failure over one fd". fx:
"nomem: a join and an aggregation that spill" fails each
allocation in turn, and checks the error, the blocks and the
files. No test in dg, which aborts by design.

### 1.31 A crash test of the spare logs can fail while it copies

**Fixed 2026-12-30 (was P3), seen 2026-12-28** at `64493dd9`,
debug build, once, with all ten suites running at once.

`sm/sm1/test/test_crash.cc`, "logs made from spares replay after
a crash", copies a RocksDB directory while the instance is open.
The copy threw `filesystem error: cannot copy: No such file or
directory`. Four copies of the test at once reproduced it: 350 of
4,251 runs failed.

**Cause.** The test, not the recovery it checks. The file that
left was `000012.log` in each of 185 failures: a flushed log,
which recovery does not need. RocksDB deletes it in the
background, after `Flush()` has returned. It was not the spare,
as this issue first guessed.

**Fix.** The test turns off RocksDB's file deletions as soon as
the database is open. To turn them off just before the copy is
too late for a deletion that has begun. "a crash with a zeroed
log after a reserved one loses no commit" copies after a flush
too, and has the same change.

**Seen.** 0 of 6,162 runs of the first test then failed, and 0 of
362 of the second.

### 1.32 SERIALIZABLE commits an anomaly after a third commit is freed

**Fixed 2026-12-28 (was P1).** Found by reading
`sm/sm1/src/ssi.cc` at `2976420f`, and reproduced on digres.
Three SERIALIZABLE transactions that have no serial order all
committed. PostgreSQL 18.6 fails one of them with `40001`. So did
digres, unless an unrelated SERIALIZABLE transaction ended in
between.

**Reproduce**, with one row `(1, 0)` in each of `sx (k, v)` and
`sy (k, v)`, and an empty table `su`. No other transaction may be
open in the database: an old snapshot hides the bug.

1. T2 begins and reads `sx`.
2. T3 begins, updates `sx`, and commits.
3. T1 begins and reads `su`, which takes its snapshot.
4. T2 updates `sy`, and commits.
5. T4 begins, reads `su`, and commits.
6. T1 reads `sx`, which has T3's value, then `sy`, which does not
   have T2's.
7. T1 commits. It must fail with `40001`, and it succeeded.

The result was the same in each run, with T1 `READ ONLY`, not
declared, or writing a table of its own. Without step 5, "T4
begins, reads and commits", T1 failed as it must.

**Cause.** The structure is T1 -> T2 -> T3, and T3 committed
first.

1. T4's end calls [`ssi_cleanup()`][ssi-cleanup]. T3's `end_ts`
   is at or below the watermark, as T2 has ended, so T3's node
   goes.
2. [`free_node()`][ssi-free] takes T3 out of T2's `out_edges`.
   T2's node stays, as T1 overlaps it.
3. T1 reads past T2's version. [`add_edge()`][ssi-edge] looks for
   a T3 in T2's `out_edges`, finds none, and does not doom T1.

`sm/XCTMGR.md` §7.7 says that no transaction concurrent with a
freed node is left. That is true, but a node that is still there
needs to know that the freed one existed.

By reading only: the GC worker calls `ssi_cleanup()` too, so step
5 needs no fourth transaction. [`out_to_earlier()`][ssi-out]
reads the same list. So a `READ ONLY` transaction could take an
unsafe snapshot for a safe one, if a cleanup ran between its
snapshot and the start of its safe-snapshot watch.

**The fix.** `ssi_cleanup()` sets a flag, `out_freed`, on each
node that has an edge out to one it frees. `add_edge()` and
`out_to_earlier()` read it beside the list.

- A flag is enough, and no `end_ts` is kept. The freed node
  committed at or below the watermark. So it committed before the
  pivot, or the pivot would go too, and before the snapshot of
  each running reader.
- `ssi_precommit()` does not read it. It checks a pivot that is
  still running, and no node that overlaps a running one is
  freed.
- The cost is one flag a node. Nothing is added to a path that is
  not SERIALIZABLE.

**Tests.** The scenario `c37` in `sm/sm1/mvcc`, two cases in
`sm/sm1/test/test_ssi.cc` that call `gc_run_once()`, with T1
declared `READ ONLY` and not, and `dg/test/freed_pivot_ssi.sh`.

[ssi-cleanup]: sm/sm1/src/ssi.cc#L725
[ssi-free]: sm/sm1/src/ssi.cc#L303
[ssi-edge]: sm/sm1/src/ssi.cc#L155
[ssi-out]: sm/sm1/src/ssi.cc#L210

### 1.33 ON CONFLICT DO NOTHING fails on a concurrent insert

**Fixed 2026-12-30 (was P2).** Found by a two-session
comparison with PostgreSQL 18.6 at `2976420f`. `INSERT ... ON
CONFLICT DO NOTHING`, with no conflict target, failed with
`XX000`:

```
could not insert a row: the row was already changed by this statement
```

It happens when the table has a primary key and a `UNIQUE`
constraint, which is an `lsm` index, and another transaction
commits the same primary key while the statement waits for it.
The statement must insert nothing and succeed. It failed in 16
runs of 16 under READ COMMITTED, in a transaction block and out
of one. A wider test ran the case five times, and one run passed,
for a reason not found. With a `btree` unique index it does not
fail. Nothing wrong is stored: the statement, or its transaction,
aborts.

**Reproduce:**

```sql
CREATE TABLE t (id int PRIMARY KEY, a int, u int UNIQUE);
-- session A
BEGIN; INSERT INTO t VALUES (10, 1, 100);
-- session B: waits for A
INSERT INTO t VALUES (10, 3, 50) ON CONFLICT DO NOTHING;
-- session A
COMMIT;
```

**Cause**, in `tbl_insert_arbiter()`:

1. It puts the entry of each arbiter that is an `lsm` index in
   first, here `u = 50`, and the row last.
2. The row's insert waits, and then finds a duplicate key.
3. It took back the entries with `remove_entry()`, an erase.
4. sm1 refuses the erase with `SM_ERR_SELFMODIFIED`
   ([`access.cc`][arb-self]): the statement wrote that key
   itself.

A tree arbiter is not affected, as its row is taken back by a
rollback to a savepoint.

**The fix.** The entries go in under a savepoint, as a tree
arbiter's row did, and a conflict rolls back to it. So the
`UNIQUE` key is free at once, as `sm3.h` says. An erase that may
undo the statement's own insert was the other way. It costs
nothing, but it holds the key to the end of the transaction, and
another session's insert of it waits.

**Cost.** About 0.25 µs a row, only for an insert with two or
more arbiters. Server CPU for 200,000 rows by one `INSERT ...
SELECT ... ON CONFLICT DO NOTHING`, release builds, median of 8
runs, which vary by about 2%:

| Table | before, ns a row | after |
| --- | --: | --: |
| primary key | 4,669 | 4,633 |
| and 1 `UNIQUE` | 10,776 | 11,039 |
| and 3 `UNIQUE` | 22,411 | 22,521 |

**Tests.** `sm/sm3/test/test_arbiter.cc`, "an insert with
arbiters takes its entries back within a statement";
`sm/rel/test/test_arbiter.rel`; and `dg/test/server.sh`, the
check of `INSERT ... ON CONFLICT`. An `mvcc` scenario cannot
express it: sm1 has no unique index.

[arb-self]: sm/sm1/src/access.cc#L1134

### 1.34 A lock on one column store table stops every seal

**Fixed 2026-12-30 (was P2).** Found by reading
`sm/sm3/src/colstore/sealer.cc` at `2976420f`, and reproduced on
digres. While a transaction held `ACCESS EXCLUSIVE` on a column
store table that had a job, no other column store table of the
database was sealed, folded, compacted or cleaned up. Their rows
stayed in the delta store, and scans of them slowed down, until
that transaction ended.

**Reproduce**, on the debug build, where a row group is 1,000
rows:

1. Make column store tables `x` and `y`. Put 1,100 rows in `x`,
   and wait for the seal.
2. Session R begins at REPEATABLE READ and reads `x`.
3. Delete a third of `x`. Its row group is compacted, and the old
   version's cleanup waits for R's snapshot.
4. Session A begins `LOCK TABLE x IN ACCESS EXCLUSIVE MODE`,
   which waits for R. R commits.
5. Put 1,100 rows in `y`. In 10 s it was not sealed. It was
   sealed 0.05 s after A committed. With no lock it took 0.05 s.

**Cause.** A catalog has one sealer thread. Each job opened its
table with a `tbl_open()` that waits, with no limit: the seal,
the compaction, the fold and the cleanup. A cleanup is tried
again each second, so one that was pending was enough. The
sealer's first pass after a restart waited in the same way.

**The fix.** Each job opens its table with `tbl_tryopen()`, which
does not wait. If the table is locked, the job goes to a set of
waiting jobs, and the sealer goes on with the others. The waiting
jobs are queued again after a second. So a job of a table that
was locked can start up to a second after the lock is gone.

**Beside it.** The sealer took a job off the queue before it
opened a session. If the session failed to open, the job was lost
with no log line. The job now waits with the others, and the
failure is logged once.

**Tests.** `sm/sm3/test/test_colstore.cc`, "a locked table stops
only its own job of the sealer", for each kind of job, and "the
sealer keeps a job whose session does not open";
`sm/rel/test/test_colstore_jobs.rel`, part 14; and
`dg/test/server.sh`. An `mvcc` scenario cannot express it: sm1
has no sealer.

### 1.35 sm0's `make asan` stops at the first sort test

**Fixed 2026-12-30 (was P3), found by running it at `2976420f`.**
`make -C sm/sm0 asan` aborted with `alloc-dealloc-mismatch
(operator new vs free)` in `test_sort.cc`, so no later test ran
under the sanitizer.

**Cause.** The fault was the test's. `test_spill.cc` replaces
`operator new` and `operator delete` for the whole test program,
with `malloc()` and `free()`. It did not replace the
`std::nothrow_t` form. `std::stable_sort` allocates with that form
and frees with the replaced one.

**What closed it.** `test_spill.cc` replaces the `nothrow` form
too: it calls the other, as the C++ library's does. All 118 test
cases pass under the sanitizers. sm0's `make test` now runs
`make asan`, so it cannot break unseen: about 7 s more a run, and
30 s once for its build.

### 1.36 A cancel or a timeout does not stop ANALYZE

**Fixed 2026-12-29 (was P3)**, [`dg/WORKNOTE.md`](dg/WORKNOTE.md)
step 516. Found by reading, and reproduced on digres at
`5a1430f9`. `ANALYZE` of a table went on to its end after a
cancel or a `statement_timeout`. Then it succeeded, with no
error: the request was lost. PostgreSQL 18.6 stops at once.

**Measured** before the fix, on the debug build, on a row store
table of 3,000,000 rows of about 270 bytes, with
`default_statistics_target` 10000:

| `ANALYZE` | digres | PostgreSQL 18.6 |
| --- | --- | --- |
| `statement_timeout` of 50 ms | succeeds after 6.9 s | fails after 52 ms |
| `pg_cancel_backend()` after about 0.3 s | succeeds after 7.1 s | fails after 325 ms |

**Cause.**

1. No loop in `sm/sm3/src/analyze` polled `sm_should_stop()`.
   Only a wait inside the call, as for a lock, ended on an
   interrupt.
2. digres calls it through [`waiting()`][an-dg], which acts on an
   interrupt only if the call fails with `SM_ERR_INTERRUPTED`.
   After a success nothing called `CHECK_FOR_INTERRUPTS()`.

**The fix.**

1. Each loop over rows in the sampler and the estimators calls
   [`analyze_check_stop()`][an-stop], once a row, or once a row
   group.
2. [`analyze_sort()`][an-sort] replaces `std::sort`, which
   nothing can stop: it took 2.1 s of the 6 s. It sorts pieces of
   65,536 items, then merges them, and polls at each item merged.
3. `smstore_analyze()` calls `CHECK_FOR_INTERRUPTS()` after each
   table.

`ANALYZE` writes nothing before its end, so a call that stops
leaves nothing to undo.

**What it gives and costs,** on the release build and the same
rows:

- At target 10000 a timeout ends it at most about 0.6 s late,
  with some of that to free 2 GB. The longest work with no poll
  left is `floyd()`, which draws the slots, about 0.5 s.
- At the default target, 100, it takes 0% to 2% more, near the
  noise. Its sample is one piece, so its sort is as before.
- At target 10000 one run took 6.7 s, not 6.0 s. The most memory
  used was 3.06 GB, not 2.90 GB, for the merges' buffer.

**Tests.**

- `sm/sm3/test/test_analyze_stop.cc` stops an analyze at 42 of
  its polls, on a table with no key, one with a key and an index
  on an expression, and a column store table. With any one of the
  nine polls in the `.cc` files removed, it fails.
- `dg/test/analyze_timeout.sql`: a `statement_timeout` fails
  `ANALYZE`, on tables with a key and without. A column store
  table's takes some milliseconds, too short for a timer.
- `sm/sm1/mvcc` cannot express it: sm1 has no analyze.
- No test covers the `CHECK_FOR_INTERRUPTS()` between tables: a
  table of any rows is stopped by sm's polls first.

[an-dg]: dg/src/backend/access/sm/smstore.c#L481
[an-stop]: sm/sm3/src/analyze/analyze.cc#L214
[an-sort]: sm/sm3/src/analyze/analyze.h#L55

### 1.37 `dg` calls non-reentrant `srandom()` and `strsignal()` from worker threads

**Fixed 2026-12-29 (was P3)**, [`dg/WORKNOTE.md`](dg/WORKNOTE.md)
step 519. Found by reading at `e9fa929e`. `dg` called two libc
routines after threads start that POSIX does not make safe for
threads.

**Cause.**

1. [`InitProcessGlobals()`][dg-srandom] called `srandom()` on
   every new session thread, through
   [`InitPostmasterChild()`][dg-pmchild]. The state of `random()`
   is the process's.
2. [`pg_strsignal()`][dg-strsignal] called `strsignal()`. Its
   callers include [`postmaster.c`][dg-pm-sig] and
   [`wait_error.c`][dg-wait-sig].

**Effect.** None seen. In glibc 2.44, `strsignal()` has a buffer
for each thread, as a test program showed, and `srandom()` takes
a lock. So this was a rule not kept, and one lock at each new
session, not a race.

**The fix.**

1. The call of `srandom()` is gone: nothing in digres, or in the
   libraries it links, calls `random()`.
2. `pg_strsignal()` calls glibc's `sigdescr_np()`. The names are
   the same. A real-time signal has none, and is now an
   "unrecognized signal", with its number beside it.

**Left.** The `setenv()` calls in `auth.c`, `be-gssapi-common.c`
and `be-secure-gssapi.c` are under `ENABLE_GSS`, which digres
does not define. They must be replaced before it is.

**Tests.** `dg/test/server.sh`: eight sessions at once each get
the name of the signal that ended their program. And the binary
calls no such routine, by its symbols: the old one fails this.

[dg-srandom]: dg/src/backend/postmaster/postmaster.c#L1342
[dg-pmchild]: dg/src/backend/utils/init/miscinit.c#L104
[dg-strsignal]: dg/src/port/pgstrsignal.c#L34
[dg-pm-sig]: dg/src/backend/postmaster/postmaster.c#L1773
[dg-wait-sig]: dg/src/common/wait_error.c#L68

### 1.38 `rfile_write()` with `n == 0` calls `memcpy(nullptr, ...)` and hides failure

**Fixed 2026-12-29 (was P3)**. Found by reading at `e9fa929e`,
and reproduced by a unit test at `c5c2f913`.
[`rfile_write()`][rf-write] with `n == 0` returned 0 on a raw
file whose write had failed. On a file with no buffer yet it also
called `memcpy()` with a null pointer, which is undefined.

**Cause.** The fast path tested `n <= cap - wtop`. With no
buffer, both are 0, so 0 bytes passed the test, and
`check_whole()` was not called. `fx` does not write 0 bytes: its
rows have at least 1.

**The fix.** The fast path tests `n - 1 < cap - wtop`, which 0
bytes never pass. `write_slow()` then returns what
`check_whole()` says, and copies nothing. The usual write has one
subtraction more, and no more branches.

**Tests.** sm0: "rfile: a write of no bytes", on a fresh, a used
and a failed file. It failed before the fix, and the UB sanitizer
reported the null pointers. Only sm0 can express it: `fx` and
`dg` write no row of 0 bytes.

[rf-write]: sm/sm0/src/rfile.cc#L475

### 1.39 Full-table keyless `ANALYZE` runs `floyd()` and skips interrupt polls

**Fixed 2026-12-30 (was P3), found by reading at `c5c2f913`.**
There were three gaps in `sm/sm3/src/analyze/` after issue 1.36:

1. **A keyless table read whole drew every slot of it first.** At
   target 10,000 that is up to 30M slots, in gigabytes of hash
   sets. `sample_table()` now reads such a table as one run, with
   no draw.
2. **An interrupt waited for a draw, or for slots with no row.**
   `floyd_or_stop()` and `more_slots()` now look for an interrupt
   at each draw, and `read_slots()` at each slot. `floyd()` stays
   as it was, for small draws: a row group's write uses it, and
   is not to fail for an interrupt.
3. **The merge buffer of `analyze_sort()` held up to `n - 1`
   items.** It now takes the shorter run, and half the items at
   most.

Tests: `test_analyze_stop.cc` and `test_sample.cc` in
`sm/sm3/test`; each fails on the old code. An mvcc scenario has
no analyze. `rel` and dg cannot see the draws, or time a cancel in
one without a table of millions of rows.

### 1.40 `chain_insert()` skips `max_datalen`, missing-CF error, and entry-latch checks

**Fixed 2026-12-30 (was P3), found by reading at `433d83bb`.**
There were three gaps for the entries that `sm1::chain_insert()`
and `sm1::chain_insert_new()` write with a row:

1. **An entry's value had no limit.** `check_entries()` now
   refuses one over `sm1::max_datalen`, with `SM_ERR_INVALID`.
2. **An entry of a store with no column family left the error
   before it.** It now sets `SM_ERR_CORRUPT`.
3. **A lock of an entry's key could be missed**, as the insert
   holds the latch of the row alone. No caller locks such a key.
   `sm1.h` now says that no one may, at `sm1::put_t`. A latch for
   each entry would slow each insert, for no caller.

`sm1.h` also says now that an entry's store may be the row's own.

**Not so.** This issue first said that a wide `INCLUDE` column
passes the limit by `sm3::tbl_insert()`. It does not: an entry's
value is a tuple, and `sm2::tup_encode()` refuses one over 65,535
bytes. So only a direct caller of sm1 met the first gap.

Tests: `sm/sm1/test/test_chain.cc`, one for each of the first
two; both fail on the old code. An mvcc scenario cannot give
entries, and `rel` and dg cannot make such a value.

### 1.41 `tbl_insert_arbiter()` leaks its savepoint and entries on error, corrupting unique indexes

**Fixed 2026-12-30 (was P1), found by reading at `142679d6`.**
The cause was wider than the title. Any write that waits for
another transaction could be done twice, or left half done.

**Cause.** A write puts its row, or a key of it, in before it
waits on a unique index. Any interrupt in the thread's wait mask
ended the wait with `SM_ERR_INTERRUPTED`. dg's `waiting()` then
called sm again if the interrupt called for no error, as a check
of `client_connection_check_interval` does. `sm.h` says that the
caller of a row call that failed must roll back first.

**Effect**, reproduced with a check every 10 ms. Session A holds
`u = 5`, a unique column, not committed, and session B waits on
it for about a second:

| B's statement | A | Before |
| --- | --- | --- |
| `INSERT`, table with no key | aborts | 79 copies of the row |
| `INSERT`, table with a key | aborts | an error, duplicate key |
| `UPDATE ... SET u = 5` | aborts | the row changed, `UPDATE 0` |
| `ON CONFLICT DO NOTHING` | commits | `u = 5` stays in the index, with no row |
| `ON CONFLICT DO NOTHING` | aborts | a loop with no end, which no cancel stops |

With the setting at 0, its default, no such check comes.

**Fix.** The calls are not repeated, so no path needs to take its
writes back:

- **sm**: a wait asks the host whether the interrupt stops the
  work (`sm_wait_work()`, [`INTERRUPT.md`](sm/sm0/INTERRUPT.md)
  §5.1). If not, it waits on. This covers waits for a lock, a
  transaction, a page and an index build.
- **dg**: `InterruptsStopWork()` does the connection check inside
  the wait, and `waiting()` calls sm once.
- **No cost** to a call that is not interrupted.

`tbl_insert_arbiter()` and `find_now()` still leave their
savepoint when they fail, as any failed row call may: the caller
rolls back.

**Tests.** `sm/sm0/test/test_interrupt.cc`,
`sm/sm1/test/test_lock.cc` and `test_bufpool.cc`,
`sm/sm3/test/test_arbiter.cc`, and `dg/test/interrupt_write.sh`,
which also ends a wait by `lock_timeout`, by a cancel, and by a
client that is gone. The scenarios of `sm/sm1/mvcc` and rel
cannot send an interrupt.

### 1.42 `rg_job_t::give_up()` leaks its `sm1` savepoint on give-up and error

**Fixed 2026-12-30 (was P2), found by reading at `f5c738a7`.**
Only a caller that runs a row group job by hand was open to it,
by `sm_tbl_rg_job()`. The sealer ends its transaction after each
job.

**Cause.** RG compaction and elimination set a savepoint of
sm1's, without sm3's knowledge. A job that gave up or failed
rolled back to it, and did not forget it.

**Effect**, each reproduced:

- **The savepoints of sm1 and sm3 went apart.** After 140 jobs
  that gave up, the caller's second savepoint had the number 143.
  sm1 holds 256 at most.
- **A deleted row came back.** The job did not see a delete that
  the running statement had made. The next version kept the row,
  and the delete was lost with the old version.

**Fix.** A job runs in a statement of its own, under a savepoint
of sm3's (`rg_job_t`). A give-up and an error end both. An error
keeps its code and message.

**Tests.** Two in `sm/sm3/test/test_colstore.cc`, and the last
two steps of `sm/rel/test/test_colstore_jobs.rel`. The scenarios
of `sm/sm1/mvcc` and dg cannot run a job by hand.

### 1.43 `col_write()` and `hide_seen()` invert the `rg -> row` lock order and leak partial writes on interrupt

**Fixed 2026-12-30 (was P1), found by reading at `f5c738a7`.**
Two faults, and only the first could give wrong data.

**A write left half done: fixed.** `col_write()` writes the row
in the delta store, and then `hide_seen()` waits for the lock of
the row group that holds the old version. An interrupt that
called for no error ended that wait, and dg repeated the call.
The repeat found the row changed by its own statement, and
skipped it. Later reads in the transaction saw the row twice, or
saw a deleted row. Now such an interrupt does not end the wait
(§1.41).

**The order of locks: kept.** A writer takes the lock of the row
group (RG) before the row's. Three paths take the row's first:

1. `col_write()`, when a seal or an elimination moves the row
   between its look and its lock.
2. `hide_seen()`, for a writer whose snapshot is older than an
   elimination.
3. `SELECT ... FOR UPDATE`, and then a write of the row. This one
   was accepted on 2026-12-29
   ([`COLENTRY_PLAN.md`](sm/COLENTRY_PLAN.md)).

Each can cost a deadlock. The Lock Manager finds it and aborts
one transaction, and the other's write goes. The first two need a
writer by `_id` to race a move of its row. To take the locks in
order would need a savepoint for each row written. So the order
stays, and [`COLSTORE.md`](sm/COLSTORE.md) §9.1 now lists all
three.

**Tests.** `sm/sm3/test/test_colstore.cc`, "a write that hides an
old version goes on past an interrupt" and "a row group locked
after its row is a deadlock that sm1 ends". From SQL the first
needs an elimination at the right moment, which `dg/test` cannot
time.

### 1.44 Sealer starves `z->waiting` and `z->cleanups` while `z->queue` stays busy

**Fixed 2026-12-30 (was P2), found by reading at `f5c738a7`.**

**Cause.** The sealer queued the waiting jobs again, and ran the
cleanups, only when its queue was empty.

**Effect**, reproduced. While other tables kept the queue busy, a
table that was locked once was not sealed or compacted after its
lock went. An old version's deletes entry was not cleaned up.

**Fix.** The sealer keeps the time of the next try, by the
monotonic clock, and looks at it before each job
([`COLSTORE.md`](sm/COLSTORE.md#104-when-the-seal-runs) §10.4).
The next time is a second after the pass over the cleanups, so a
long pass does not hold the queue back.

**Test.** `a busy sealer still tries a locked table and the
cleanups`, in `sm/sm3/test/test_colstore.cc`. rel and dg cannot
keep the queue busy at will.

### 1.45 `walfs_t` races `sm1::rmdb()`, steals spares across databases, and stalls shutdown

**Fixed 2026-12-30 (was P2). Found by reading at `0fa4d1cc`,
reproduced on `7b2fbbbb`.** One thread zeroes the next log ahead,
as a spare, for every database of a home
([`walfs_t`][walfs-env]). It takes 640 ms at least for 64 MB,
and nothing could stop it.

1. **`sm1::rmdb()` did not stop the thread.** The thread wrote
   on into a file that was deleted, up to 64 MB. It could also
   make the file as the directory was removed, and the drop
   would then fail. That second case is by reading alone.
2. **A detach, and so a shutdown, waited for the thread,** only
   to delete the spare.

**Fix.** `zero_fill()` looks at a stop flag before each 1 MB.
`walfs_t::drop_spare()` sets it, joins the thread and removes the
spare. `~walfs_t()` calls it, and so does `rmdb()`, through
`walfs_drop_dir()`, for the directory that it is to remove.

**Not a fault: a database's log takes another's spare.** That is
the design ([`DBMGR.md`](sm/DBMGR.md) §8.4): a home has one
spare, and any database's next log takes it by a rename. If only
its own database could take it, an idle database would keep the
one spare from a busy one. If the rename fails, the log is made
the long way.

**Tests.** Two cases in `sm/sm1/test/test_crash.cc`: "a spare log
being zeroed is stopped, not waited for", and "a database is
dropped while its next log is zeroed". Both fail without the fix.
`rel` and dg cannot express it, as they do not see the thread.

[walfs-env]: sm/sm1/src/walfs.cc

### 1.46 `InterruptsStopWork()` consumes cancel/die bits under holdoff, so later waits miss them

**Fixed 2026-12-30 (was P2). Found by reading at `0fa4d1cc`,
reproduced on `abb4e61e`.** A `statement_timeout` or a cancel
that came while `COPY FROM STDIN` read from its client could be
lost. If the copy then waited for another transaction, it waited
until that transaction ended. PostgreSQL ends it at once.

1. Session A inserts key 1, and does not commit.
2. Session B copies key 1, and its client pauses. The timeout
   comes in the pause, while a cancel is held off.
3. The client sends the end of the data. The flush of the last
   rows waits for A, and nothing ended it.

An advisory lock that a column's default takes waited so too.

**Cause.** An interrupt that comes under a holdoff gives up its
bit, and leaves a flag of PostgreSQL's for the next
`CHECK_FOR_INTERRUPTS()`. A wait in sm sees only the bits. COPY
came from its read to the flush with no check between them.

**Fix.** `waiting()` in `smstore.c`, `smstore_load_end()` and the
wait for an advisory lock call `CHECK_FOR_INTERRUPTS()` before
they wait. It costs two loads for each call into sm that may
wait. A lost client's flag (`pqcomm.c`) is seen there too.

[`InterruptsStopWork()`][dg-stop-work] still takes the bits
under a holdoff. A bit left there would end each wait at once,
again and again.

**Test.** `dg/test/copy_cancel.sh`, which fails on the old code.
sm's own tests cannot express it, as the flags are digres's.

[dg-stop-work]: dg/src/backend/storage/ipc/procsignal.c#L154

### 1.47 `make_ready()` skips TOAST and fails `SM_ERR_ROWTOOLONG` when nulls push a row over 64 KB

**Fixed 2026-12-30 (was P3), found by reading at `048fc69b`,
reproduced at `a7992878`.**
[`make_ready()`][rel-make-ready] subtracted `null_len` from `len`
before deciding whether to move variable-width datums to TOAST,
and then never checked whether the full tuple still exceeded
`sm2::max_tup_len` (65,535 bytes).

**Effect.**

1. Take a table with 1,010 `name` columns (64 bytes each, 64,640
   bytes in place) and one `text` column holding 1,000 bytes.
2. With all 1,010 `name` columns non-null, `len = 65,646` and
   `null_len = 0`. `make_ready()` TOASTs the 1,000-byte `text`
   column to a 24-byte pointer (`len = 64,666`), and `INSERT`
   succeeds.
3. With those 1,010 `name` columns set to `NULL` and the same
   1,000-byte `text`, `tup_size()` gives `len = 65,773` and
   `null_len = 64,640`. `make_ready()` sets
   `len -= null_len` (`1,133 <= toast_threshold`), skips TOAST,
   and `tup_encode()` fails with `SM_ERR_ROWTOOLONG` even though
   TOASTing the `text` column would shrink the tuple to 64,793
   bytes (`<= 65,535`).

**What closed it.** `make_ready()` keeps the whole length, and
moves datums out while the length without the nulls is past
`sm2::toast_threshold`, or the whole length is past
`sm2::max_tup_len`. A bulk load left such a row to `rel_insert()`
already, so `COPY` is fixed too. A row that fits in 65,535 bytes
is stored as before ([`sm/TOAST.md`](sm/TOAST.md) §2.1).

**Not changed.** The entries of the nulls still take their place.
A table of more than about 1,020 `name` columns takes no row,
null or not, where PostgreSQL stores nulls in no space.

**Tests.** `sm/sm2/test/test_toast.cc` and
`dg/test/wide_rows.sql`. sm1 knows no TOAST, and a script of
`rel` would test only what sm2's test does.

[rel-make-ready]: sm/sm2/src/rel/rel.cc#L282

### 1.48 `sm1::rmstore()` still fails with `SM_ERR_NOTFOUND` under a pinned `READ COMMITTED` statement snapshot

**Fixed 2026-12-30 (was P2), found by reading at `e6515b08`,
reproduced at `9803fa9c`.** Session B drops two tables, and the
first has a `serial` column. If B waits for A's `TRUNCATE` of the
second, B failed after A's commit:

```sql
CREATE TABLE a (a serial);
CREATE TABLE t (a int PRIMARY KEY);
-- A: BEGIN; TRUNCATE t;
-- B, which waits: DROP TABLE a, t;
-- A: COMMIT;
-- B: ERROR:  could not drop a table: store 1001030 does not exist
```

`DROP SCHEMA ... CASCADE` of the two failed in the same way.

**Cause.**

1. To drop `a`, B reads the record of the sequence that `a` owns.
   This read takes the statement's snapshot
   (`sm1::stmt_begin()`).
2. A gives `t` a new store, and commits.
3. `sm1::rmstore()` looked for the new store at the statement's
   snapshot, which is older, and did not find it. It failed
   before `delete_catalog_row()` (dg issue 116).

**What closed it.** At READ COMMITTED, `sm1::rmstore()` looks
again at the newest state for a store that the snapshot does not
have ([`sm/DBMGR.md`](sm/DBMGR.md) §7.2). A store that the
snapshot has, and another transaction dropped, is still
`SM_ERR_UPDATED`. Tests: `sm/sm1/test/test_access.cc`,
`sm/rel/test/test_truncate.rel`, `dg/test/truncate_wait.sh`.

### 1.49 `VALIDATE CONSTRAINT` of a foreign key reads two states of its tables

**Closed 2026-12-30 (was P2), found by reading `d16bcbca`,
reproduced on `932c8e97`.** The check of a foreign key's rows
lets other sessions write both tables. Each of its reads took
the newest state at that moment (`sm1::view_latest`), so a write
during the check could make it fail in two ways:

- **A violation that never was.** A child row and then its parent
  are deleted. The check had read the child, and then found no
  parent.
- **A long key that is not there.** A child row's key is out of
  line, as in a row over 2 KB, and an update replaces it. The
  check then reads its chunks at a newer state, where they are
  erased. `sm1::read_unseen()` finds none, as it looks only for
  a version committed after the view's snapshot.

**The fix.** `sm1::view_snapshot()` takes one snapshot, and every
read uses it until it is turned off
([`XCTMGR.md`](sm/XCTMGR.md#55-reading-the-newest-state) §5.5).
`sm_view_latest()`, which dg calls, now gives that.
`sm1::view_latest` stays for sm's own reads under a lock that
keeps writers out.

**Tests.** `sm/sm1/test/test_read_latest.cc`,
`sm/sm1/test/test_gc.cc`, and `dg/test/fkey_validate_writes.sh`.
The mvcc scripts and the `.rel` tests have no command for this
view.

### 1.50 `CREATE INDEX` that loses a race to a `DROP` gives an internal error

**Fixed 2026-12-30 (was P3). Seen and reproduced that day at
`d32de226`.** `CREATE INDEX` could fail with `could not create
index "dd_k_a_idx": index wait: no build of the index is
running`, if another session dropped the index or its table at
that moment. `dg/test/ddl_deadlock.sh` failed for it now and
then. The message of `fd217ff5` calls this issue 1.49, by
mistake.

**Cause.** This issue first gave another cause, which was wrong:
no one can read the catalog's map between a commit in sm1 and its
publish. The build had ended well. Then
[`builder_wait()`][bw-wait] did this:

1. It found no build of the index in `active`.
2. It read the table's definition, which had the index still.
3. The `DROP` published. The index lost its state.
4. It read the index's state. No state reads as pending, so it
   reported a pending index that no one builds.

**Fix.** It reads the state first, and then the definition. A
drop between the two shows in the definition, and the wait gives
`SM_ERR_NOTFOUND`. `CREATE INDEX` then succeeds: the index was
made, and dropped after.

**Seen.** On the old code, 9 of 300 rounds of the new unit test
fail. On two servers for 50 s, where sessions make and drop one
index, 15 of 26,294 `CREATE INDEX` failed so. After the fix, 0 of
3,000 rounds and 0 of 26,351 did.

**Test.** `sm/sm3/test/test_table.cc`, "a wait that races the
drop of its index finds no such index". In dg,
`ddl_deadlock.sh` runs the race already. An mvcc scenario has no
index build, and `rel` calls the same function.

[bw-wait]: sm/sm3/src/builder/builder.cc#L411

### 1.51 A `DROP` of a table made after the statement began fails

**Fixed 2026-12-30 (was P3), seen and reproduced at
`932c8e97`.** A `DROP` that waits, and then comes to an object
that another session made during the wait, failed:

```sql
CREATE TABLE t (a int);
-- A: BEGIN; LOCK TABLE t;
-- B, which waits: DROP TABLE t, n;
-- C: CREATE TABLE n (a int);
-- A: ROLLBACK;
-- B: ERROR:  could not drop a table: key was changed by a
--    transaction that committed after this one began;
--    sm1_read_latest it first
```

PostgreSQL drops both. Each kind failed in the same way, each
time: a view, an index, a sequence, a view that `CASCADE` finds,
and a table with a new index. With no wait it was rare: 1 to 4 of
60,000 or more `DROP`s of a name that another session made and
dropped.

**Cause.** dg finds the new object, as it looks a name up as last
committed. Three erases were then judged at an older snapshot,
with no read of the newest version first:

1. `erase_name()` ([`ddl.cc`](sm/sm3/src/catalog/ddl.cc)), for
   the name of each object.
2. `sm1::rmseq()`, for a sequence, or a table that has one.
3. `drop_index()`, for the entries of an index that is no tree.
   It read them at the statement's snapshot too. By reading
   alone, it left newer entries behind, which no index used.

**Fix.** At READ COMMITTED:

1. `erase_name()` reads the newest version under its lock, as
   each other erase of the catalog does.
2. `sm1::rmseq()` looks at the newest state, and deletes the row
   as `sm1::rmstore()` does (issue 1.48).
3. `drop_index()` reads and erases at the newest state. The
   table's X keeps that as it is.

A name that another session just dropped can be taken again, as
before: `RENAME` and `CREATE INDEX` were compared too.

**Tests.** `sm/sm1/test/test_access.cc`,
`sm/rel/test/test_drop_newer.rel` and step 5 of
`dg/test/drop_race.sh`.

### 1.52 `sm1::view_snapshot()` treats `visible_ts == 0` as off

**Fixed 2026-12-30 (was P3), found by reading `40acb604`, and
reproduced by a test of sm1.** `session_t::view_ts` was 0 to mean
that `sm1::view_snapshot()` is off. A new database has a
`visible_ts` of 0 until its first commit.

**Effect.** On a database before its first commit:

1. A `READ COMMITTED` session called `sm1::view_snapshot(s,
   true)`. `s->view_ts` stayed 0, so the snapshot was off.
2. Another session committed a store.
3. The first session saw the store. A nested
   `sm1::view_snapshot(s, true, &prev)` gave `prev == false`, and
   took a later snapshot.

**Fix.** A flag of its own, `view_taken`, says whether the
snapshot is on, as `stmt_taken` does for a statement's.

**Test.** `sm/sm1/test/test_read_latest.cc`, "view_snapshot: a
database with no commit yet has a snapshot". `rel` and dg never
reach the fault: `sm_mkdb()` commits a catalog in each new
database. The mvcc scripts have no `view_snapshot`.

### 1.53 Committed rows are lost: an OLD id is used again after a restart

**Fixed 2026-12-30 (was P0), found by a review of `sm/` at
`40acb604`, and reproduced in SQL.** An `UPDATE` that rolled back
could delete rows that other transactions committed. It needed a
`VACUUM` and a restart before it, and no crash.

**To reproduce.**

1. Make `t` of 2,000 rows. Update rows 1 to 1,000, and commit.
2. Run `VACUUM t`, and restart the server.
3. In one session, begin, and update rows 1,001 to 2,000.
4. In another session, `select count(*) from t` gives 2,000 at
   first, and then 1,000: committed rows are not visible.
5. Roll back the update. The count stays at 1,000. Rows 1,001 to
   2,000 are gone, from the table and from its index.

Without the restart, each count is 2,000.

**Cause.** A row's CURR version names its older version by an id,
`prev`. The ids come from a counter in memory, `next_old`. An
open sets it to the highest OLD id *left* in the store, plus 1
(`chain_next_old()`).

1. The update of row `a` writes OLD 1, and `a.prev` is 1.
2. A compaction drops OLD 1, as no snapshot needs it. `a.prev`
   is still 1: the compaction filter cannot write CURR.
3. The database opens again. No OLD id is left, so the counter
   starts at 1.
4. An open transaction updates row `b`. The committed version of
   `b` goes to OLD 1 ([`chain_write()`](sm/sm1/src/chain.cc)).
5. A reader sees that `a` is settled and has a `prev`, and
   queues it for the row reaper.
6. `reap_one()` follows `a.prev`, and deletes OLD 1: the
   version of `b`.
7. The abort of `b`'s writer looks for the version before it,
   finds none, and deletes `b`.

A database that closes when it is idle opens again with the same
effect, with no restart of the server. A compaction that RocksDB
starts on its own does what `VACUUM` does.

[`GC.md`](sm/GC.md) §13.5, on the row reaper, did not consider
an id used again. It does now.

**Fix.** The OLD id is now the `wts` of the write that makes the
entry. A `wts` comes from `db_alloc_ts()`, has a durable lease,
and is never used again. Each such write has one already, so it
costs nothing.

- `next_old`, `chain_next_old()`, and its read of each store at
  open are gone.
- A `wts` is above each id that the counter gave. So the format
  does not change, and a database that the old code made is safe
  from its next open. This was tested.
- Rows that are lost already do not come back.

**Tests.** `sm/sm1/test/test_chain.cc`,
`sm/rel/test/test_old_id.rel` and `dg/test/old_version_id.sh`.
Each fails on the old code. An mvcc scenario cannot open a
database again.

### 1.54 A column store table loses rows in a filter on an interval

**Fixed 2026-12-30 (was P1), found by a review of `sm/` at
`40acb604`, and reproduced in SQL.** A comparison of an
`interval` column with a constant returned too few rows from a
column store table.

```sql
create table ci (i interval) with (storage = columnar);
insert into ci values ('1 mon'), ('30 days'), ('720 hours');
select count(*) from ci where i = '30 days';
```

PostgreSQL, and a row table of digres, give 3. The column store
table gave 1. `=`, `IN`, `<=`, `>=` and `BETWEEN` were wrong,
for rows in the delta store and for rows in row groups.

**Cause.** sm's key of an interval orders `1 mon` and `30 days`
as two values ([`TYPE.md`](sm/sm2/TYPE.md) §3.10), and PostgreSQL
says they are equal. [`qual_bounds()`][qual-bounds] gave sm the
constant as a bound, and sm dropped the rows with another key.
The qual could not bring them back.

**Fix.** The key begins with the length of the interval. So an
end that takes in the constant's length is now an exclusive bound
one microsecond past it ([`interval_bound()`][interval-bound]).
It takes in each interval of that length, and the qual rejects
the rest. A comparison still skips row groups, as in DuckDB,
whose minimum and maximum compare intervals by length too. `IN`
of more than one value gives no bound, and skips none.

**Tests.** `dg/test/columnar_filter.sql`, against a row table:
each operator, in the delta store, in a dictionary and in a plain
row group, and the plans, which show the row groups skipped.
`sm/rel/test/test_colstore.rel`: a bound compares keys. The mvcc
scenarios have no column store.

[qual-bounds]: dg/src/backend/access/sm/smstore.c#L4220
[interval-bound]: dg/src/backend/access/sm/smstore.c#L4153

### 1.55 `DROP TABLE` can fail with "no error"

**Fixed 2026-12-30 (was P2), found by a review of `sm/` at
`40acb604`, and reproduced in SQL.** `DROP TABLE` failed with
`could not drop a table: no error` when another session dropped a
sequence of the same schema at the same time. So did `ALTER TABLE
... DROP COLUMN`. With 200 sequences in the schema, and two
sessions that made and dropped one each, about a third of the
drops failed.

**Cause.** `drop_owned_sequences()`
([`ddl.cc`](sm/sm3/src/ddl/ddl.cc)) had two faults:

1. It listed the names of the schema's sequences, and then looked
   up each one. A sequence that was gone by then gave 1 from
   `cat_get_sequence()`, with no error set, and the function
   returned -1. An older error could still be set: then a `DROP
   COLUMN` said that the column does not exist. One with `IF
   EXISTS` then skips a column that exists (by reading alone).
2. It read the record of an owned sequence again under its lock.
   That failed if another session had taken the sequence from the
   table and dropped it.

`reap_orphan_sequences()`, the sweep after a drop, had the first
fault. It then logged a warning, and left its work to the next
drop.

**Fix.** Both functions list the sequences with their oids
(`cat_sequences_of()`), and look up no name. So a sequence that
is renamed meanwhile is not missed either. Both pass over a
sequence that is gone at either read. The cost is less than
before: one lookup less for each sequence.

**Tests.** Two cases in `sm/sm3/test/test_sequence.cc`, one for
each fault, and step 6 of `dg/test/drop_race.sh`. All fail on the
old code. The mvcc scenarios have no catalog, and a `rel` script
runs one call at a time.

### 1.56 An index-only scan gives `0` for a stored `-0`

**Fixed 2026-12-30 (was P3), found by a review of `sm/` at
`40acb604`.** A `float4` or `float8` column holds `-0`. A
sequential scan printed `-0`, and an index-only scan printed `0`.
PostgreSQL prints `-0` from both.

**Cause.** `float_key()` writes one key for `-0` and `0`, as
PostgreSQL says they are equal.

**The fix.** An entry with a `-0` has the cut flag, so a scan
reads its row ([`sm/LSMINDEX.md`](sm/LSMINDEX.md#24-cut-keys)
§2.4). An `UPDATE` between `0` and `-0` rewrites the entry. An
index made before the fix needs a `REINDEX`.

**Test.** `sm/sm2/test/test_index.cc` and
`dg/test/negative_zero.sql`, whose output is that of PostgreSQL
18.6.

### 1.57 No target runs sm1, sm2 and sm3 under the address sanitizer

**Fixed 2026-12-30 (was P3), found by a review of `sm/` at
`40acb604`.** `make test` of sm0 ran its tests under the address
and UB sanitizers too. sm1, sm2 and sm3 had no such target, only
`tsan`. The code of `sm/` had no report, but its tests had
faults:

- `test_tuple.cc` of sm2 encoded from strings that were freed
  already, in two cases. One read the freed memory.
- `test_tree.cc` of sm3 did not close a table handle.
- The fixtures of `test_colstore.cc`, `test_ddl.cc`,
  `test_fkey.cc` and `test_check.cc` of sm3 left their catalogs
  open. That hid any leak in the code.
- sm0's own target printed undefined behavior, and passed.

**Fix.**

1. The tests close what they open.
2. sm1, sm2 and sm3 have a `make asan`, and `make asan` in `sm/`
   runs that of each level. sm1's runs the isolation scenarios
   too.
3. [`asan.sh`](sm/asan.sh) runs a test binary in 24 parts, 4 at a
   time. sm3's tests take 71 s, not 5 minutes.
4. Undefined behavior fails the run, in sm0 too.

All of `sm/` takes 3 minutes, after a first build of 5. `make
test` does not run it. It fits a nightly run.

**Tests.** `make asan` passes, with no leak. `asan.sh` was run on
programs with one fault each: a leak, undefined behavior, a read
of freed memory, a failed check, and an early exit. It fails for
each.

### 1.58 A failed start of a database's threads leaves it open

**Fixed 2027-01-01 (was P3), found by reading `40acb604`, and
reproduced.** The first session on a database starts the threads
of its catalog, in [`start_builder()`][start-builder]: four
reapers and a sealer. `std::thread` throws if the system has no
thread to give, and the code that undid a failed step looked only
at error codes. In each of these calls, the exception went past
that code:

- **`sm_opendb()`** left the sm1 session open, and the catalog and
  the threads that did start. `DROP DATABASE` then said that the
  database was open, until the server restarted.
- **`sm_mkdb()`** left a database with no catalog. A second call
  said that the database existed, and no session could open it.
- **`sm_rmdb()` and `sm_detach()`**, after a refusal by sm1, start
  again the workers they stopped. They reported the thread's error
  in place of the refusal. `sm_detach()` also left the next
  databases with no workers.

**The fix.** In [`sm.cc`](sm/src/sm.cc), guards undo each step on
an error and on an exception alike. `start_builder()` stops the
workers that did start. A failed restart is logged, and the
refusal is reported.

A start that fails inside RocksDB, as it opens a database, still
ends the process, or hangs it. That is RocksDB's code: see its
`std::thread` calls.

**Tests.** `test_thread_start.rel` fails each start of an open in
turn, and the last of a creation. It fails on the old code. `rel`
makes a start fail with a `pthread_create()` of its own, so sm
has no hook. The paths after a refusal were checked by hand, with
a program that fakes the refusal. Only the wrapper has this code,
so sm's levels have no test of it. A dg test cannot pick the
thread that fails.

[start-builder]: sm/src/sm.cc#L533

### 1.59 `to_char()` of a `bigint` with a long `EEEE` format crashes the server

**Fixed 2026-12-30 (was P1), found by a review of `ty/` at
`40acb604`.** Any role that can run a `SELECT` could stop the
server, and with it every session:

```sql
SELECT to_char(1::bigint, '9.' || repeat('9', 500) || 'EEEE');
```

`int64_sci()` wrote one `0` for each place of the format into a
buffer of 96 bytes on the stack, and nothing limits the places.
It now allocates the text by the places of the format, as
`float_sci()` does for the other types.

Tests: `ty/test/test_tochar.cc`, formats of 0 to 500 places for
each type, and `dg/test/select_tonum_ops.sql`, whose output is
PostgreSQL's. The scripts of mvcc and `rel` cannot call
`to_char()`.

### 1.60 Each POSIX time zone text stays in memory until the server ends

**Fixed 2026-12-30 (was P2), found by a review of `ty/` at
`40acb604`.** A role that is not a superuser named 60,000 zones,
and the server grew from 66 MB to 867 MB. The memory stayed after
the session ended:

```sql
SELECT count(timestamp '2024-01-01' AT TIME ZONE
             ('<A' || g || '>' || (g % 12)))
  FROM generate_series(1, 60000) g;
```

`tzset_find()` keeps each zone it finds in a table of the
process, at 23 KB a zone. The table now takes at most 1,000 zones
that are not in the time zone database (`TY_TZ_SPECS_MAX`), about
23 MB: those of a POSIX spec, and those of an offset that is not
of whole quarter hours. A new one past that is not a zone.

The first fix counted each offset, and let an abbreviation crash
the server past the limit: see issue 1.79, which also says what
stays.

Tests: `ty/test/test_timezone.cc`, and `dg/test/tz_limit.sh` in
`server.sh`. The scripts of mvcc and `rel` have no time zone.

### 1.61 `width_bucket()` of `numeric` can return a wrong bucket

**Fixed 2026-12-30 (was P2), found by a review of `ty/` at
`40acb604`, and reproduced in SQL.** This gave 1, with no error,
and PostgreSQL gives 4:

```sql
SELECT width_bucket(999999999999999999.000000000000000000
                      ::numeric(36,18),
                    0::numeric(36,0),
                    330000000000000000000::numeric(36,0), 1000);
```

**Cause.** `ty_dec128_width_bucket()` puts the operand and the
bounds to one scale. The divisor can then be just below 2^128,
and `rem *= 2` and `rem += x` wrapped.

**Fix.** It compares with what is left to the divisor before it
doubles and before it adds, so no step passes 128 bits.

**Tests.** `ty/test/test_decimal.cc` and
`dg/test/select_numeric.sql`. Of 5,000 random calls, each that
gives a bucket gives PostgreSQL's; 112 whose differences pass 36
digits are an error, as before.

### 1.62 A power of `numeric` fails when its exponent has many places

**Fixed 2026-12-30 (was P2), found by a review of `ty/` at
`40acb604`, and reproduced in SQL.** Both failed with `value
overflows numeric format`. PostgreSQL gives 1000000000000 and 1:

```sql
SELECT 1000000 ^ 2.000000000000000000000000000000;
SELECT 7 ^ 0.000000000000000000000000000000000000;
```

**Cause.** The result takes the scale of the exponent.
`ty_dec128_pow_int()` and `power_int()`, for an exponent of 0,
refused a result of more than 36 digits. A small base to a
negative power failed too, as `0.1 ^ -35`.

**Fix.** The result has as many places as fit 36 digits, as
`ty_decimal.h` promises. The digits given up are zeros, or those
of a quotient, which is rounded once.

**Tests.** `ty/test/test_decscale.cc` and
`dg/test/select_numeric.sql`. Four lines of
`ty/test/decscale_known.txt` recorded the error. They now have
the value, which PostgreSQL 18.6 gives too.

### 1.63 A `numeric` in base 16, 8 or 2 refuses `_` after its prefix

**Fixed 2026-12-30 (was P3), found by a review of `ty/` at
`40acb604`, and reproduced in SQL.** `'0x_FF'::numeric` and
`0x_FFFFFFFFFFFFFFFFFFFF` were syntax errors. PostgreSQL reads
both, and digres reads `0x_FF` as an integer.

**Cause.** `parse_nondecimal()` in `ty/src/decin.cc` took a `_`
only after a digit.

**Fix.** It takes a `_` before the first digit too. `0x_`,
`0x__1` and `0x_1_` stay errors, as in PostgreSQL 18.6.

**Tests.** `ty/test/test_decin.cc` and
`dg/test/select_decin_ops.sql`. `ty/test/decin_known.txt` had
recorded the error for `0x_1`: its 11 lines are now PostgreSQL's
answers.

### 1.64 A `numeric` cut to 17 digits or fewer is rounded twice

**Fixed 2026-12-30 (was P2), found by a review of `ty/` at
`40acb604`, and reproduced in SQL.** The last digit could be 1
too high. It was wider than this issue first said: each value of
more than 17 digits that became a `numeric(p, s)` of p at most
17 could be wrong, in a cast, an `INSERT`, an `UPDATE` or an
`ALTER COLUMN TYPE`.

```sql
SELECT 2.1255536701376997450::numeric(36,19)::numeric(17,16);
  -- gave 2.1255536701376998, and the right value ends in 7
SELECT 0.4999999999999999999::numeric(17,0);
  -- gave 1, and the right value is 0
```

**Cause.** Two places rounded twice:

1. `ty_dec64_from_dec128()` rounded to 17 places, and then
   rounded that to 17 digits.
2. A cast to `decimal64` fitted the value to 17 digits, and then
   a second function, the length coercion, rounded that to the
   typmod.

**Fix.**

1. `ty_dec64_from_dec128()` finds how many places go in all, and
   rounds once.
2. The casts of a `decimal128`, `float4`, `float8` and `jsonb` to
   `decimal64` take the typmod, and round once to it. The parser
   then adds no length coercion, so a cast is one call, not two.

**Left.** An expression that an older digres stored, in a view, a
default, a `CHECK` or an index, calls the old functions, which
stay. It rounds twice until it is made again. A new query does
not use an old index on such a cast, as the two expressions
differ. Values that are stored already do not change.

**Tests.** `ty/test/test_decimal.cc` and
`dg/test/select_numeric.sql`. 6,000 random casts give
PostgreSQL's text. The sm layers have no such cast.

### 1.65 A column chunk or a filter made by hand can read past its end

**Fixed 2026-12-30 (was P3), found by a review of `ty/` at
`40acb604`, by a fuzz test under the address sanitizer.** Two
sizes in a chunk's bytes were used too early. A checksum stops
ordinary damage to a chunk, so this needed bytes made for the
purpose.

- `filter_may_hold()`: `(nbits + 7) / 8` wrapped for a bloom
  filter of 2^32 - 7 bits or more, and the read was out of
  bounds. The sum is now in 64 bits.
- `ty_chunk_open()`: it allocated as many bytes as the tail says
  the body has, up to 4 GB, before it checked that. It now
  compares the size with that in the zstd frame first.

**What stays.** A tail and a frame that both say 4 GB still take
4 GB, as only the whole decompression can show that they lie.

Tests: `ty/test/test_chunk.cc`. The other layers cannot make such
bytes.

### 1.66 `ty` uses `std::vector<bool>`

**Fixed 2026-12-30 (was P3), found by a review of `ty/` at
`40acb604`.** `CLAUDE.md` forbids it. `ty_chunk_build()`,
`tyvec_err_merge()`, `test_chunk.cc` and `test_vec.cc` now use
`std::vector<uint8_t>`, a byte a flag. Nothing else changed, so
there is no new test.

### 1.67 `to_char()` of a `bigint` with `EEEE` emits `10e+NN` when rounding carries

**Won't fix, 2026-12-30 (was P2), found by reading `b8f605dc`.**
PostgreSQL 18.6 prints the same, so it is not a bug in digres.

| Type | `to_char(999, '9EEEE')` in PostgreSQL 18.6 and digres |
| --- | --- |
| `int4`, `float8` | `1e+03` |
| `int8`, `numeric` | `10e+02` |

`int8` and `numeric` round the significand after they take the
exponent, and do not move a carry into it. The entry first said
that PostgreSQL does, which is true only for `int4` and `float8`.
`ty/test/test_tochar.cc` and `dg/test/select_tonum_ops.sql` pin
the output.

### 1.68 FX scans and joins check dictionary codes of dead rows

**Fixed 2026-12-30. Reproduced 2026-12-30.** A source can mark a
row of a batch dead, and fx skips it. fx still failed with "a
dictionary code is out of range" if the code of a dead row was
past the dictionary. `gather()`
([`fx_exec.cc`](fx/src/fx_exec.cc)) and `pull()`
([`fx_join.cc`](fx/src/fx_join.cc)) checked the code of every
row, and did not look at `dead`.

**Fix.** On a code that is out of range, both look at `dead`. A
dead row gets zero bytes, and a live row is still an error. The
loops over good codes are as fast as before: from the first bad
code, the rest of the batch goes to `gather_dead()`, which is
apart. The contract of `fx_batch_t` in
[`fx.h`](fx/include/fx.h) says now that the code of a dead row
may be out of range.

**Tests.** "fx: a dictionary code of a dead row" for each width
of a value, and with a filter and a sum. "join: a dictionary code
of a dead row" for each side. Both failed before the fix. sm and
SQL cannot express it: sm gives a dead row a good code.

### 1.69 FX gives conflicting rules for filters on computed columns

**Closed (2026-12-30).** The comment for `fx_calc_t` now says
that the filter cannot name a computed column.

**It was.** The comment named the filter as a user of a computed
column. The code, the design document and the test `fx calc: a
column a program computes` already said the opposite.

### 1.70 A clean reopen can lose the final sequence value

**Fixed 2026-12-30. Reproduced 2026-12-30** with the debug sm1
library, and in `rel`. `sm/sm1/include/sm1.h` promises that a
clean close keeps the sequence position. With M for `UINT64_MAX`,
it did not at the end of the range:

1. A sequence from M − 1 by 1 gave M − 1, and was closed cleanly.
   After the reopen, `nextseq()` reported exhaustion, not M.
2. With both values drawn before the close, `lastseq()` gave
   M − 1 after the reopen, not M.
3. With an increment above 1, the last value can be below M.
   After a reopen `lastseq()` gave the value before it, and after
   a failed draw it gave M, which was never drawn.

SQL loses no value by it. `nextval()` draws from these sequences,
but refuses a value above bigint's maximum, about half of M.
sm3's own ids start at 1. No value was given twice.

**Cause.** The lease M meant both that M is next and that the
sequence is exhausted. A reopen took it as exhausted, and
`lastseq()` as not.

**Fix.** In `sm/sm1/src/db.cc`, a clean close with M still to
hand out writes the lease M with a byte 1 after it. The draw of M
writes it without the byte first, so a crash repeats nothing. For
an exhausted sequence the last value is computed from its start
and increment.

**Older databases.** A lease M with no byte still means
exhausted, as it may be. So a sequence that lost M before does
not get it back. An older build refuses the new lease as
malformed.

**Tests.** `sm/sm1/test/test_seq.cc`, "a clean close keeps a
sequence's place at its last values" and "a last value drawn
after a clean close is not repeated", and
`sm/rel/test/test_seq.rel`.
The mvcc scripts cannot reopen a database.

### 1.71 `DROP ROLE` can leave objects of the role it drops

**Closed (2026-12-30).** `aa_commit()` lets only one of the two
commit ([`aa/AA_DESIGN.md`](aa/AA_DESIGN.md) §5). The `DROP ROLE`
does not wait, as it does in PostgreSQL: the second commit fails
with a serialization error. A lock was not used, as
`LockSharedObject()` takes none in `digres`, and no lock of `sm`
spans two databases.

**It was.** `DROP ROLE` checked only the committed owners and
ACLs, so a role could be dropped while a transaction in progress
made it an owner or a grantee.

**What remains.** A temporary object's owner and ACL are its
session's alone. A `DROP ROLE` in another session does not see
them.

### 1.72 A `REVOKE` takes effect after its transaction's data shows

**Closed (2026-12-30).** `aa_commit()` publishes the reduced
entries that it writes, and `aa_abort()` publishes the old ones
again ([`aa/AA_DESIGN.md`](aa/AA_DESIGN.md) §5). The cost is one
more copy of the objects' snapshot, for a commit that takes a
privilege away.

**It was.** The sessions kept the old entry until
`aa_post_commit()`, so a role that lost `SELECT` could read the
new rows of the same transaction for a moment.

### 1.73 A role change can survive a transaction that fails

**Closed (2026-12-30): not a bug.** The finding was wrong. Role
DDL calls `PreventInTransactionBlock()`, which refuses a
transaction block and a batch of statements. `digres` has no
PL/pgSQL and no SQL functions, so no `DO` block or function can
run role DDL beside other work. `pg_global_commit()`'s comment
is right.

### 1.74 A transaction with many DDL changes is quadratic in aa

**Closed (2026-12-30): won't fix.**
`aa_find_object()` and `base_epoch_of()` in `aa/src/aa.cc` search
the session's whole list of changes. The cost of
`aa_set_object()` for all the changes of one transaction, on an
optimized build:

| Changes | Total |
| --- | --- |
| 1,000 | 0.3 ms |
| 4,000 | 5.3 ms |
| 16,000 | 97 ms |

A transaction that creates 800 tables spends 0.00% of its
samples in `aa_find_object()`. The tables themselves cost far
more (issue 1.81).

**If it ever matters.** Keep a map from each key to its last change,
and drop from it at a subtransaction's abort.

### 1.75 Float regression aggregates lose a perfect fit at large and small scales

**Known limitation. Reproduced 2026-12-30** in ty and digres.
Both points lie on the line y = x.

```sql
SELECT corr(x,x), regr_r2(x,x), regr_intercept(x,x)
FROM (VALUES (0::float8), (1e110::float8)) t(x);
```

Expect 1, 1 and 0. The query gives 0, NaN and −Infinity.
The same test in ty with 1e−110 gives Infinity, NaN and
5e−111. With 1, all three results are correct.

The sums in the regression state are finite. In
[aggfloat.cc](ty/src/aggfloat.cc), `ty_float_corr()` and
`ty_float_regr_r2()` multiply the two sums of squares.
`ty_float_regr_intercept()` multiplies before it divides.
Those products overflow or underflow even when the final
results fit. The [wrappers](dg/src/backend/utils/adt/float.c)
return the results unchanged.

PostgreSQL 18.6 gives the same results for the query above.
Changing these results would affect compatibility.

**What closes it.** Document the limitation and test both
scales in ty and digres. If the project chooses to depart
from PostgreSQL here, scale the intermediate products.

### 1.76 The ACL reader keeps malformed items

**Fixed 2026-12-30 (was open). Reproduced 2026-12-30** with
the aa library source. `aa_acl_items()` is to stop at the
first malformed item and keep only the preceding items. It
kept an item with text after its last number, as
`16385,10,2x`, and one with a number too large for its
field, as `16385,4294967296,2`.

**Cause.** The reader in [aa_acl.cc](aa/src/aa_acl.cc)
appended an item before it checked the separator. It ignored
the overflow of `strtoull()`, and cut role IDs to 32 bits:
the grantee 4294967296 became 0, which is `PUBLIC`. The
normal writer emits valid text, so no SQL failure was seen.

**Fix.** The reader uses `std::from_chars()` on each field's
own type, which refuses a number out of range. It appends an
item only if a space or the end comes after it. The reader is
not slower: three items take about 90 ns, and took 160 ns.

**Tests.** The [ACL tests](aa/test/test_acl.cc) have eight
malformed items, and the largest number of each field. SQL
cannot write such an ACL, and sm has none.

### 1.77 Cancelling timer ID zero waits forever

**Fixed 2026-12-30 (was open). Reproduced 2026-12-30** in
sm0. [sm_sys.h](sm/sm0/include/sm_sys.h) reserves zero and
says that cancellation returns false for an absent ID.
`sm_timer_cancel(0)` did not return.

**Cause.** In [interrupt.cc](sm/sm0/src/interrupt.cc), an
idle timer service sets `firing` to zero. Cancellation
waited until `firing != id` before it checked whether the ID
exists. The [digres callers](dg/src/backend/utils/misc/timeout.c)
guard against zero, so no SQL failure was seen.

**Fix.** `sm_timer_cancel()` returns false for zero before it
waits.

**Tests.** The
[interrupt tests](sm/sm0/test/test_interrupt.cc) cancel zero
and an absent ID, with no timer armed and with one. The other
layers never cancel zero.

### 1.78 FX still uses packed flags for computed values

**Fixed 2026-12-30 (was P3).** The repository rules require a byte
per computed flag. `fx/src/fx_text.cc`, and `test_dec.cc`,
`test_fx.cc` and `test_join.cc` under `fx/test/`, now use
`std::vector<uint8_t>`. No part of the repository uses
`std::vector<bool>`.

### 1.79 Past the limit on time zones, a zone's abbreviation crashes the server

**Fixed 2026-12-30 (was P1), brought in by the fix of issue 1.60
(`643d9dc2`).** Any role could stop the server, and with it every
session:

```sql
SELECT count(timestamp '2024-01-01' AT TIME ZONE
             ('<L' || g || '>5')) FROM generate_series(1, 2000) g;
SELECT date_trunc('day', now(), 'EST');
```

The first statement uses up the 1,000 zones that are not in the
time zone database. `DecodeTimezoneNameToTz()` then got no zone
for the offset of `EST`, and did not check. `SET TIME ZONE -7` was
refused too, as out of range.

- The function now checks, and gives an error.
- An offset of whole quarter hours does not count towards the
  limit: `EST`, `-7` and `5.75` are zones past it too. There are
  some 1,340 of them, 31 MB at most.
- The limit has a code of its own in ty, `TY_ERR_LIMIT`. Each
  error of digres for a zone past the limit says so in its detail.

**What stays.** One session can use up the limit for the others.
Until the server restarts, no session can then use a new POSIX
spec, or an offset that is not of whole quarter hours.

Tests: `ty/test/test_timezone.cc` and `dg/test/tz_limit.sh`. The
scripts of mvcc and `rel` have no time zone.

### 1.81 `CREATE TABLE` gets slower with each table there is

**Closed (2026-12-30): won't fix.** The cost is in RocksDB, and
`sm` gives it one column family for each table.

**Measured** on the optimized build.

| Case | Time |
| --- | --- |
| 250 tables in `digres`, one transaction | 8 s |
| 500 tables in `digres`, one transaction | 51 s |
| 1,000 tables in `digres`, one transaction | 249 s |
| first 250 tables in `digres`, autocommit | 8 s |
| next 250 tables in `digres`, autocommit | 20 s |
| 500 tables in `sm/rel`, 10 a transaction | 26.6 s |

In `sm/rel`, a batch of 10 takes 66 ms in an empty database and
995 ms at 500 tables
([`bench/results/20261230-create-table.md`](bench/results/20261230-create-table.md)).

**The cause.** After it adds a column family, RocksDB writes its
`OPTIONS` file anew with the settings of every column family,
syncs it, and reads it back to check it. The file is about 6 KB
a table: 3.0 MB at 500 tables. A profile shows the
serialization and the parsing of this file.

**Not measured.** No run turned the check or the write off, so
the share of this file in the cost is not known. Why one
transaction costs more than autocommit was not found.

**Known upstream.** See
[RocksDB issue 5117](https://github.com/facebook/rocksdb/issues/5117),
open since 2019.

**If it ever matters.** Patch RocksDB in `ext/` to skip the
check or the write, or let tables share column families.

### 1.82 `aa_commit()` leaks `objects_commit_mutex` on role-only `DROP ROLE`

**Closed (2026-12-30).** `aa_commit()` keeps the mutex only if
entries are left for `aa_post_commit()` or `aa_abort()`. A
failed commit releases it, and so does `aa_session_free()`.

**It was.** A `DROP ROLE` alone, or a failed commit, kept the
mutex until `aa_post_commit()` or `aa_abort()`. A session freed
without them left every later change of an entry waiting for
ever. `digres` always calls one of the two.

### 1.83 `names_dropped_role()` fails unrelated concurrent role DDL

**Closed (2026-12-30).** It checks only the memberships that
the transaction adds or changes.

**It was.** A role change failed with a serialization error if
another session dropped a role that was in a membership the
first one had only read.

### 1.84 The sanitizer builds link an old `ty`, or none

**Fixed 2027-01-01 (was P3), found 2026-12-31 by a first run
of `nightly.sh`.** `make asan`, `make tsan` and any make with
`BUILD=` set, in `sm/`, `aa/` and `fx/`, did not bring
`ty/build/libty.a` up to date. With no library there, the build
stopped. With an old one there, the tests linked the old code.

**Cause.** A variable of the command line passes to every make
below. [`ty.mk`](ty/ty.mk) runs ty's make for `build/libty.a`,
but there `BUILD` was `build/asan`, so no rule named that file.
[`sm0.mk`](sm/sm0/sm0.mk) had the same fault for sm's level 0,
which fx links.

**Fix.** Each of the two rules empties `MAKEOVERRIDES`, so the
make below gets no variable of the command line. `DEBUG` and
`CXX` still reach it through the environment. `nightly.sh` no
longer builds ty first.

**Left as it is.** An `OPTFLAGS` of the command line does not
choose how ty's library is built: `DEBUG` does. So `DEBUG=1`
with `OPTFLAGS="-O3 -DNDEBUG"` still links a debug `ty` into
release objects.

**Tests.** No layer can express a fault of the build. By hand:
`make -C fx asan` with no ty or sm0 library, `make -C aa
asan`, and the release tests of sm3 beside a debug `ty` (477
cases pass; 66 failed before).

### 1.85 `malloc` keeps free pages, and the server grows

**Closed (2027-01-01): won't fix.** It is not a leak: `malloc`
uses the free pages again. They were 50 to 140 MB in our runs,
and the speed of a fix is not measured. Found 2026-12-31 by
`bench/rowstore/memory/` (was P3).

Under `tpcb-like` the server's memory grows, but the memory in
use does not.

| At rest | Transactions | In use | PSS |
|---|--:|--:|--:|
| 8 clients, glibc's default | 3.1 million | 287 MB | 423 MB |
| 8 clients, 2 arenas | 3.1 million | 291 MB | 290 MB |
| 64 clients, glibc's default | 1.9 million | 303 MB | 369 MB |
| 64 clients, 4 arenas | 1.9 million | 301 MB | 360 MB |
| 64 clients, 2 arenas | 1.7 million | 308 MB | 306 MB |

**Cause.**

1. The sweep of `CF:txn` (`sweep_txn_locked()` in
   [`gc.cc`](sm/sm1/src/gc.cc)) starts after each million
   transactions. It makes RocksDB compact the row store's column
   families.
2. The compaction frees large blocks. Each had a mapping of its
   own.
3. At such a free, glibc raises two limits: the size from which a
   block gets its own mapping, and the free memory an arena keeps
   at its top (at most 64 MB).
4. From then on, each arena keeps more free memory at its top.
   `malloc_trim()` does not give that back.

**To keep the memory down**, set both limits in the server's
environment. glibc then does not raise them:

```
MALLOC_TRIM_THRESHOLD_=4194304 MALLOC_MMAP_THRESHOLD_=33554432
```

With 64 clients, the PSS at rest was then 306 MB, and 353 MB
without. Each ran once. The speed, and 8 clients, are not
measured. `MALLOC_ARENA_MAX=2` also helps, but sessions then
wait for an arena's lock.

Figures:
[`20261231-rowstore-memory.md`](bench/results/20261231-rowstore-memory.md).

### 1.86 `DROP TABLE` waits for a session that holds no lock, and can hang all DDL

**Fixed 2026-12-31 (was P1), found by a review of `sm/` at
`aa62cf48`, reproduced in SQL.** `finish_drops()` in
[`catalog.cc`](sm/sm1/src/catalog.cc) waited until the last copy
of the store's handle was gone. A session keeps its copies in
`store_handles` to the end of its transaction. A rollback to a
savepoint released the table lock, and kept the copy.

1. Session B: `BEGIN; SAVEPOINT s; SELECT count(*) FROM t;
   ROLLBACK TO s;`
2. Session A: `DROP TABLE t`. It committed, but did not return
   until B's transaction ended.
3. Session B, in the same transaction: `CREATE TABLE u (a int)`.
   It waited for aa's commit order, which A held (issue 1.87). A
   and B then waited for each other.
4. Any other session: `CREATE TABLE` waited too. Only a restart
   ended it.

**Fix.** Both parts:

- A rollback to a savepoint keeps the session's handles only
  weakly, as the end of a transaction does. The next lookup of a
  store takes its handle back.
- `finish_drops()` ends its wait after 10 s, with a warning in
  the log, or at an interrupt. The drop is committed by then, and
  the files go with the last copy.

**Tests.** `sm/sm1/test/test_gc.cc`,
`sm/rel/test/test_drop_space.rel` and
`dg/test/drop_savepoint.sh`. Each fails without the first part.
mvcc has no drop under the caller's lock.

### 1.87 The wait for aa's commit order has no end

**Fixed 2026-12-31 (was P1), found by a review of `aa/` at
`aa62cf48`, reproduced in SQL by the steps of issue 1.86.**
`commit_changes()` in [`aa.cc`](aa/src/aa.cc) held a `std::mutex`
across the whole commit of the database, and
`aa_object_settled()` waited for it at each GRANT, REVOKE, change
of an owner, and new object. No cancel, no `statement_timeout`
and no end of the client ended the wait. One commit that hung
stopped the DDL of every database.

**Fix.** The commit order is a flag, and a wait for it is an
`sm_wait_work()`. An interrupt ends it with `AA_ERR_INTERRUPTED`,
and digres raises what the interrupt calls for.

**Tests.** `aa/test/test_objects.cc` interrupts both waits. With
the fix of issue 1.86 no SQL makes a commit hang, so `dg/test`
cannot express it. By hand, with that fix taken out, a `CREATE
TABLE` that waits behind the drop ends at its
`statement_timeout`.

### 1.88 SERIALIZABLE commits a write skew when a third write moves the version

**Fixed 2026-12-31.** `ssi_on_skip()` now takes the `commit_ts`
of a stamped version, and finds its writer in `ssi_by_commit_ts`,
or in `ssi_restored`. A SERIALIZABLE writer's commit adds one
entry to that map. Tests: the mvcc scenarios `c38` and `c39`,
"a restored transaction is still caught past a stamped version"
in `test_2pc.cc`, `sm/rel/test/test_stamped_ssi.rel`, and
`dg/test/stamped_ssi.sh`. No test is in `aa/` or `sq/`: they do
not reach SSI.

**Found 2026-12-31 by a review of `sm/` at `aa62cf48`,
reproduced in SQL and in rel.** With `x = 0` and `y = 0` in a row
store table, all SERIALIZABLE:

1. T1 begins, and reads another key, which takes its snapshot.
2. T2 reads `y`, sets `x = 10`, and commits.
3. T3 sets `x = x + 1`, and commits.
4. T1 reads `x`, and sees 0. It sets `y = 100`, and commits.

T1 read `x` before T2 wrote it, and T2 read `y` before T1 wrote
it, so T1 must fail. Without T3 it does.

**Cause.** T3's write moves T2's version, and `stamp_copy()` in
[`chain.cc`](sm/sm1/src/chain.cc) puts T2's `commit_ts` in the
copy. A stamped version has no writer xid, so `skip_version()`
passes 0 to `ssi_on_skip()`, which finds no node and records no
edge. Issue 1.32 had another cause.

**What closes it.** Look the writer's node up by its `commit_ts`
when the version is stamped. Only a SERIALIZABLE reader that
passes a version pays for it. The other way, to keep the xid in a
stamped copy, costs 8 bytes a version. Add an mvcc scenario.

### 1.89 An aggregate of a decimal constant fails on a columnar table

**Fixed 2026-12-31 (was P1)**, [`dg/WORKNOTE.md`](dg/WORKNOTE.md)
steps 565 and 569. Found by a comparison of the row store, the column
store and PostgreSQL at `aa62cf48`, and reproduced in SQL at
`994463a0`.

```sql
CREATE TABLE k (a int, g int) WITH (storage = columnar);
INSERT INTO k SELECT i, i % 3 FROM generate_series(1, 2000) i;
SELECT g, sum(1.5) FROM k GROUP BY g;
-- ERROR:  fx plan: 1:16: a calc reads no column
```

- `sum`, `min`, `max`, `avg` and `count` failed if the query also
  had a key, a filter, or another aggregate that read a column.
- `sum(1.5)` alone, `sum(2)`, and an aggregate with a `FILTER`
  worked. A row store table worked.

**Cause.** `resolve()` in
[`fx_scan.c`](dg/src/backend/access/sm/fx_scan.c) made a calc of
any decimal expression, a constant too. `read_calc()` in
[`fx_text.cc`](fx/src/fx_text.cc) refuses a calc that reads no
column. The plan was chosen by then, so the query failed.

**The fix.** `read_calc()` takes a calc that reads no column, and
`resolve()` writes the constant as one: `(splat.d64 15)`. So fx
runs the query. At first (step 565), `resolve()` declined a
constant, and PostgreSQL's executor ran the query. `sum(1.5)`
alone still stays off fx: the statement names no column to scan.

**Tests.** `dg/test/fx_decimal.sh` runs eight queries over both
kinds of table, and checks that three take fx. It failed before
the fix. `fx/test/test_dec.cc` runs a calc of a constant. ty and
sm cannot express it.

### 1.90 A catalog value over 64 KB is refused

**Fixed 2026-12-31.** A part of a value now keeps each `text` or
`bytea` field over 8,192 bytes in front of its tuple, for every
kind ([`CATALOG.md`](sm/CATALOG.md) §3.5). The catalog format
version is 6, so a database of format 5 is refused: make it
again. Tests: "a field longer than a tuple is kept, in every kind
of value" in `test_layout.cc`, `sm/rel/test/test_long_catalog.rel`
and `dg/test/long_value.sh`. No mvcc, aa or sq test: they do not
reach the catalog's encoding.

**Found 2026-12-31 by a review of `sm/` at `aa62cf48`,
reproduced in SQL.** A part of a definition is one sm2 tuple of
at most 65,535 bytes ([`blob.cc`](sm/sm3/src/catalog/blob.cc)).
Only a view's query is cut into pieces.

- `CHECK (x IN (...))` with 400 numbers is accepted. With 450 it
  fails: `tuple: a row of 67730 bytes is longer than 65535`.
- A column's default, `ADD COLUMN` with a default, an index
  expression, a partial index's predicate and a generated column
  meet the same limit. digres stores the node text, so a text
  default of about 16 KB fails.

PostgreSQL stores such a value out of line.

**What closes it.** Cut every long value into pieces, as
`view_query_piece()` does, with one helper for all kinds.

### 1.91 A committed row can read as aborted

**Fixed 2026-12-31 (was P2), found by reading `sm/` at
`aa62cf48`, then reproduced in a unit test, and by threads with
no hook.** [`MVCC_BUG.md`](MVCC_BUG.md) is the full report. An
update or a delete of a committed row could make that row's old
version read as aborted:

- If the write committed, an older snapshot did not see the row.
- If it aborted, or a savepoint undid it, the committed row was
  lost to every reader. A GC run then deleted it.

**Cause.** `chain_write()` copies the old version to an OLD key,
and must stamp the copy, as the `CF:txn` sweep's pass may be over
([`GC.md`](sm/GC.md#81-the-argument) §8.1). It asked for the
writer's status a second time, after its read epoch had ended. A
sweep could delete the status record in between, and the writer
could leave the commit cache. The answer was then "dead", and the
copy was written unstamped.

**Fix.** The copy is stamped with the `commit_ts` that
`chain_latest()` found inside its epoch. The hot path has one
status lookup less. The conflict check of a sealed version uses a
timestamp of its own. `chain_restore()` holds a read epoch, fails
if it cannot read the status, and stamps the unlinked OLD entry
too. An assertion checks each copy a write makes.

**A row already lost stays lost.** Nothing finds out if a
database lost one.

**Tests.** `sm/sm1/test/test_chain.cc`: a sweep that overlaps an
update or a delete (the debug build's `g_copy_hook`), a rollback
that puts an unstamped version back, and a write over a moved-in
version. Each fails with its part of the fix removed. With no
hook, 200 writers, sweeps without a pause, a commit cache of 2
entries and a lease of 7 timestamps lost 523 rows in 50,434 tries
before the fix, and none in 39,603 after it. mvcc, rel and
`dg/test` cannot place a sweep inside a write, so they cannot
express it.

### 1.92 `finish_drops()` can drop a column family without its lock

**Fixed 2026-12-31 (was P2), found by reading `sm/` at
`aa62cf48`, then reproduced in a unit test.** `finish_drops()` in
[`catalog.cc`](sm/sm1/src/catalog.cc) ignored the results of
`begin()` and of `lock_store(X)`. A cancel that came while a GC
run held IX ended the wait for X, and the column family was
dropped anyway. The run's next write to it then failed the whole
RocksDB write group, with another session's commit record in it.

**Fix.** A store whose X is not had is left on the GC's queue,
where its commit put it. The GC worker drops it in its next run,
once no snapshot is older than the drop. The call returns 0, as
the drop is committed.

**Tests.** `sm/sm1/test/test_gc.cc`: an interrupt during a GC
run's IX. It fails on the old code. mvcc, rel and `dg/test`
cannot hold a GC run open, so they cannot express it.

### 1.93 A seek of a tree index cursor can miss rows

**Fixed 2027-01-01 (was P3), found 2026-12-31 by a review of
`sm/` at `aa62cf48`, reproduced in a unit test.** Nothing in dg,
aa or rel calls `sm_idx_scan_seek()`. `cursor_seek()` in
[`tree.cc`](sm/sm2/src/tree/tree.cc) did not reset `done`:

1. Open a cursor over `k1` to `k9` with the upper bound `k8`.
2. Read `k1`. The batch holds the end of the range, so `done` is
   set.
3. Seek to `k5`, and read. The cursor said "end". It must give
   `k5`.

**Fix.** `cursor_seek()` sets `done` to false. The next read
finds the end of the range again.

**What stays.** Both are now in the documents of the call:

- A tree's cursor accepts a move back, which the LSM index
  refuses.
- A bound cut to fit can give entries before it, in both kinds
  of index, and the call does not say so. A flag for it needs a
  change of the call, which has no caller.

**Tests.** `sm/sm2/test/test_tree.cc` has the steps above.
`test_tree_index.cc` seeks in 100 random ranges of a tree and of
an LSM index, and compares them. Both fail on the old code. mvcc
has no tree index, and rel and digres do not call the function.

### 1.94 A session can abort another session's prepared transaction

**Fixed 2027-01-01 (was P3), found 2026-12-31 by a review of
`sm/` at `aa62cf48`, reproduced in rel.** digres calls no
`sm_prepare()`. A session remembered only the gid of its
prepared transaction:

1. Session A prepares `g`. Session B resolves it.
2. Session C prepares a new `g`.
3. A's `begin` failed with `SM_ERR_INTRANS`, and A's `abort`
   aborted C's transaction. A's `commit` committed it.

**Fix.** Each entry of the prepared registry keeps the `xid`,
also while it holds no object. The session keeps the `xid`
beside the gid, and both must match
([`XCTMGR.md`](sm/XCTMGR.md) §10.3). `sm1::commit_prepared` and
`sm1::abort_prepared` still resolve by gid alone.

**Tests.** `sm/sm1/test/test_2pc.cc`: the reuse of a resolved
gid, and a gid that another session prepares or resolves.
`sm/rel/test/test_2pc.rel`: A's abort leaves C's transaction.
All three fail on the old code. The mvcc driver has no prepare,
and digres calls none, so mvcc and `dg/test` cannot express it.

### 1.95 One ICU upgrade makes a database impossible to open

**Fixed 2027-01-01 (was P3), found 2026-12-31 by reading `sm/` at
`aa62cf48`, reproduced in a unit test.** `cat_open()` opened each
collation at the ICU version it recorded, and one that differed
failed the whole open. The tables with no collation were closed
too, and there was no way in to fix it.

**digres could not meet it.** Its collations are compiled in, and
none is ICU's: it refuses `CREATE COLLATION` and a column's
`COLLATE`. Another host of sm could.

**Fix.** `cat_open()` logs a warning that names the collation and
both versions, and goes on, as PostgreSQL does. This replaces the
decision to refuse ([`LSMINDEX.md`](sm/LSMINDEX.md) §2.3): an
index built under the old version can now miss rows, or take a
duplicate, until it is rebuilt.

**What is left for ICU collations in digres.** The warning comes
at each open, as sm cannot record a new version. digres would
need `ALTER COLLATION ... REFRESH VERSION`, and a `REINDEX` that
rebuilds: today it does nothing. PostgreSQL's own warning is
still in `create_pg_locale()`, for a session.

**Test.** `test_ddl.cc` in sm3 records another version, as an
upgrade would leave it. rel and dg cannot: `sm.h` has no call
that sets a version, and digres makes no such collation.

### 1.96 Smaller faults of the review of `sm/`, `aa/`, `fx/` and `ty/`

**Fixed 2027-01-01 (was P3), found 2026-12-31 at `aa62cf48`, most
by reading alone.** The faults were in the reports of the review:
`SM_REPORT.md` §3.9 and §3.10, `AA_REPORT.md` §3.2 and §3.3 (as
it was at `ac81788c`), `FX_REPORT.md` §3.1 and §3.4, and
`TY_REPORT.md` §4.4.

**Settled by a rule, not a change of behavior:**

- A unique key on an interval keeps `P1M` and `P30D` apart;
  `sm.h` says so. digres refuses such a key.
- The evaluator must not call sm, and a resumed statement view
  must not be freed; `sm.h` says so.
- `aa_auth_method()` still gives peer for a role that does not
  exist. A password request there would hide the login's own
  message.

**Left as it is:**

- The sealer's entries of dropped tables, `dropped_roles`, and the
  session that one `GRANT` keeps. Each is small.
- fx's check "the group table lost an entry". It is on a hot path,
  and does not fire.
- `group_commit_us`, which `sm.h` already calls unused.

**Of their own:** the savepoint fault of aa (1.112), and the limit
of SERIALIZABLE reads (1.113).

**Tests.** ty, fx, sm1 and sm3 have new cases for the chunk build,
a silent source, the seek, `sm_init` and the builder of 0 workers,
and `DROP COLUMN`. The other faults need a failed system call, a
race or a long message, and have none.

### 1.97 `ty_dch_parse()` can read past the end of its text

**Fixed 2027-01-01 (was P3), found 2026-12-31 under the address
sanitizer at `aa62cf48`, reproduced.** No way from digres is
known, as it checks UTF-8 when a text comes in. `from_char()` in
[`fromchar.cc`](ty/src/fromchar.cc) stepped over a character by
the length that its first byte says, and did not look for the
NUL. The format `x-YYYY` and a text of the one byte `E6` stepped
over the NUL. A character or a separator under `FX`, and a `TH`
suffix, did the same.

**Fix.** `mblen_at()` stops at a NUL inside the character. In the
standard mode, a character cut short does not match the whole one
in the format, as before. A whole character is read as before.

**Checked** with a program, not in the tree: 1.8 million random
damaged texts, each in a buffer of its exact size, give no report
of the address sanitizer. The old code fails at once.

**Tests.** `ty/test/test_tochar.cc`, which fails on the old code
with no sanitizer. mvcc and rel have no `to_timestamp()`, and
`dg/test` cannot pass a text that is not UTF-8.

### 1.98 `to_char()` of a very long interval overflows an `int`

**Fixed 2026-12-31 (was P3), found under the undefined behavior
sanitizer at `aa62cf48`, reproduced.** `to_char(interval
'2147483647 days', 'IYYY')` overflowed in `ty_date2j()`. Other
intervals did in the ISO week functions of
[`datetime.cc`](ty/src/datetime.cc), and in `WW` and `W` of
[`tochar.cc`](ty/src/tochar.cc). `to_date()` of a huge ISO week
did in `ty_isoweek2j()`. The answer was PostgreSQL's, which
compiles with `-fwrapv`, but ty does not, so a new compiler could
change it.

**Fix.** These sites compute in `int64_t` and cut the result to
an `int`, which wraps as PostgreSQL's does. ty's flags are as
they were, so no loop changes.

**Checked** with a program, not in the tree: 8,000 intervals by
29 formats print what PostgreSQL 18.6 prints. 200,000 intervals,
and ty's tests, run with no report of the sanitizer.

**Tests.** `ty/test/test_tochar.cc` and
`dg/test/select_tochar_ops.sql`, with PostgreSQL's text. They
pass on the old code too: only the sanitizer sees the fault, and
no make target builds ty with it. mvcc and rel have no
`to_char()`.

### 1.99 ty reads and writes decimals by the locale of the process

**Fixed 2027-01-01 (was P3), found 2026-12-31 by a review of `ty/`
at `aa62cf48`, reproduced with a program.** digres keeps
`LC_NUMERIC` at `C`, so only another host of sm would meet this.
With `de_DE.utf8`, `ty_fp64_parse("1.5")` failed, or gave 1 if the
caller asked where the number ends. `ty_dec128_from_double(2.5,
1)` gave 166, with no error. The cause was `strtod()`, `strtof()`
and `snprintf()`. `to_char()` of a float, the fractions of an
interval, and three error messages used them too.

**Fix.** [`fptext.h`](ty/src/fptext.h) reads and writes a float's
text by `std::from_chars()` and `std::to_chars()`, which read no
locale. It keeps what `strtod()` adds: a `+`, `0x`, and `ERANGE`.

**Speed.** On the optimized library, a read of a float takes 20 to
46 ns, and took 53 to 184. A float to a `decimal128` takes 70 to
93 ns, and took 302 to 433.

**What stays.** `isalpha()` in `eval_compile.cc` follows
`LC_CTYPE`, so that locale can change which names a program may
use (`TY_REPORT.md` 4.4).

**Tests.** `ty/test/test_fptext.cc`: 400,000 texts read as glibc
reads them, 300,000 written as it writes them, and ty's results
under a German locale, which fail on the old code. That last part
is skipped on a machine with no `de_DE.UTF-8`. sm's, aa's and
digres's tests run in the C locale, so they cannot express it.

### 1.100 A scenario with no expected transcript passes

**Fixed 2027-01-01 (was P3), found 2026-12-31 while fixing issue
1.88.** `make scenarios` in `sm/sm1` passed a new script that had
no file in `mvcc/good/`. The log showed only `diff: ... No such
file or directory`, and the run ended with "scripts match". A
forgotten or misnamed transcript thus checked nothing.

**Cause.** [`scenarios.sh`](sm/sm1/mvcc/scenarios.sh) appended the
output of `diff` to `NAME.diff`, and ignored its exit status.
For a missing file, `diff` writes only to stderr, so `NAME.diff`
was empty, and the script removed it.

**Fix.** The errors of `diff` go to `NAME.diff` too, so a missing
`good/` file fails the run, and the log names the file.

**Checked** by hand, as the script has no test of its own: a run
with one transcript missing exits with 1, and did with 0. A run
that matches, and one that differs, end as before. All 154
scenarios have a transcript, so none passed in this way.

### 1.101 `DROP TABLE` can wait for a whole `CF:txn` sweep

**Fixed 2026-12-31 (was P3), found 2026-12-31 while fixing issue
1.92, from reading alone, then reproduced in a unit test.** A GC
run kept IX on each store it repaired or purged until the run
ended (`gc_run_once()` in [`gc.cc`](sm/sm1/src/gc.cc)). The run's
last work can be a sweep of `CF:txn`, which compacts every store
([`GC.md`](sm/GC.md) §8.6). `finish_drops()` waits for X on the
store it drops.

1. A GC run purged a key of table `t`, and then started a sweep.
2. A session dropped `t`. The drop committed, and then waited for
   the sweep to end. The 10 s limit of issue 1.86 is for the
   files, not for this wait.
3. The session held aa's commit order meanwhile (issue 1.87), so
   DDL of other sessions waited too.

**Fix.** The run releases its IX after the last purge, before the
sweep. The sweep needs no lock: it takes each store's handle only
while it compacts it, and passes over a store dropped meanwhile.

**What stays.** A drop of the store that the sweep compacts at
that moment can wait for its files, for 10 s at most.

**Tests.** `sm/sm1/test/test_gc.cc`: a drop while a sweep is
open. It fails on the old code. mvcc, rel and `dg/test` cannot
hold a sweep open, so they cannot express it.

### 1.102 `make -C aa tsan` links a RocksDB the sanitizer cannot see into

**Fixed 2027-01-01 (was P3), measured 2026-12-31.** 2 of 60 runs
on `main` (`20b4cbc9`) failed with one data race: a `rocksdb:low`
thread frees an index block in `~BinarySearchIndexReader()` that
a scan of `aa_load()` had read. All test cases passed, but the
sanitizer's exit status failed the run, and so the `tsan-aa` job
of `nightly.sh`.

**Cause.** [`aa/Makefile`](aa/Makefile) linked RocksDB's release
build under `tsan`. sm1, sm2, sm3 and dg link the build made with
`-fsanitize=thread`. Without it, the sanitizer does not see
RocksDB's atomic operations, which order the last read before the
free. The report was false.

**Fix.** aa's `tsan` target links `$(ROCKSDB_TSAN)`, as sm3's
does.

**Measured** at `26f0ebba`, both binaries four at a time, side by
side, on 4 cores:

| RocksDB linked | Runs | Failed |
|---|--:|--:|
| the release build | 60 | 50 |
| the build for the sanitizer | 60 | 0 |

A run alone takes 25 s, and took 14 s. No test can hold this: the
target is the test.

### 1.103 A year and a day of the year overflow an `int` in the date parser

**Fixed 2026-12-31 (was P3), found 2026-12-31 by a review of the
date and time code, under the undefined behavior sanitizer.** The
parser reads `YYYY.DDD` as a year and a day of the year.
`ValidateDate()` in [`dtparse.cc`](ty/src/dtparse.cc) added the
day to the Julian day of 1 January in an `int`. For the year
5874898 that day is 2147483494, so each day of the year from 154
on overflowed:

```sql
select '5874898.154'::date;
select '5874898.265'::timestamp;
```

The answer was right: both are out of range, as in PostgreSQL.
PostgreSQL compiles the same line with `-fwrapv`, and
[`ty/Makefile`](ty/Makefile) does not, so a new compiler could
change the answer.

**Fix.** The sum is unsigned, as `ty_j2date()` computes. The
caller then refuses the date with the same message as
PostgreSQL.

**Tests.** `ty/test/test_datetime_edge.cc` and
`dg/test/select_datetime_edge.sql` read a day of the year at the
end of both ranges, with the answers of PostgreSQL 18.6. They
also pass on the old code: only the sanitizer sees the fault, and
no make target builds ty with it. By hand, it reports the old
code and not the new. mvcc, sm and `rel` do not parse such a
text.

### 1.104 The store drop test can hang if the sweep starts late

**Fixed 2026-12-31 (was P3), reproduced twice on 2026-12-31 at
`f864203c`.** The test for the drop delay in issue 1.101 could
hang after `REQUIRE` failed in
[`test_gc.cc`](sm/sm1/test/test_gc.cc). The test waits 10 s for
the sweep to start. On timeout, `REQUIRE` ended the test before
it signaled `go_on` or joined the worker. The test destroyed the
variables that the worker's hook still used.

**Fix.** A scope guard signals `go_on`, joins the worker and
removes the hook, however the steps before it end. The variables
that the hook uses outlive the guard.

**Checked by hand.** With a delay of 11 s before the hook in
[`gc.cc`](sm/sm1/src/gc.cc), the old test hangs. The new one
reports the failure and exits. It still fails on the code before
issue 1.101. Only the test changed.

### 1.105 Parsing an interval takes quadratic time in the number of fields

**Fixed 2027-01-01 (was P2), reproduced 2027-01-01 at
`48d0443a`, caused by the fix of 1.99.** `read_fp()` in
[`fptext.cc`](ty/src/fptext.cc) scanned ahead for the end of the
number. It accepted every letter, so each field of `P1D1D1D`
scanned all the fields after it.

**Fix.** The scan stops at the end of the decimal number. The
fix of 1.106 and 1.107 is the same change.

| Fields | Before | After |
|--:|--:|--:|
| 1,000 | 0.898 ms | 0.015 ms |
| 4,000 | 14.2 ms | 0.058 ms |
| 8,000 | 56.8 ms | 0.115 ms |

**Tests.** `test_fptext.cc` in ty reads an interval of 200,000
fields and limits its processor time. `select_interval_in.sql` in
dg reads 4,000 fields and checks the value.

### 1.106 The interval parser changes which tiny numbers it accepts

**Fixed 2027-01-01 (was P3), reproduced 2027-01-01 at
`48d0443a`, caused by the fix of 1.99.** `ty_interval_parse()`
rejects a number if the reader sets `ERANGE`. The reader and
glibc's `strtod()` set it for different numbers. So
`PT0x1p-1023S` failed, which must be 0 seconds, and
`PT2.2250738585072012e-308S` passed, which must fail.

**Cause.** `ERANGE` depends on whether the number was exact and
how it was rounded. `std::from_chars()` does not say.

**Fix.** `std::from_chars()` reads a decimal, and its value is
taken if it is 0 or above the smallest normal number. Every other
text goes to `strtod_l()` or `strtof_l()` with the C locale.

**Speed.** On the optimized library, a read of a decimal takes 10
to 24 ns, and took 11 to 31. `NaN` takes 16 ns, and took 12. A
subnormal number takes 162 ns, and took 22.

**Tests.** `test_fptext.cc` compares more numbers near the limits
with `strtod()` and `strtof()`, and now compares the value of a
number out of range too. dg has both inputs, in
`select_interval_in.sql` and `server.sh`.

### 1.107 The float reader loses numeric NaN payloads

**Fixed 2027-01-01 (was P3), reproduced 2027-01-01 at
`48d0443a`, caused by the fix of 1.99.** A NaN payload is the
data in the low bits of a NaN. `ty_fp64_parse()` of `nan(12)`
returned `0x7ff8000000000000`, and must return
`0x7ff800000000000c`. `std::from_chars()` drops the payload.

**Fix.** A name goes to `strtod_l()`: see 1.106.

**Tests.** `test_fptext.cc` now compares the bits of a NaN, with
and without a payload. `select_float.sql` in dg checks the bytes
that `float8send()` and `float4send()` give.

### 1.108 A sign changes whether ty accepts an oversized NaN payload

**Fixed 2027-01-01 (was P3), reproduced 2027-01-01 at
`5a384c6b`, on a glibc before 2.41.** There, `ty_fp32_parse()`
and `ty_fp64_parse()` refused `nan(99999999999999999999999)`, and
read it as NaN with a `+` or a `-`. With an end pointer, the form
with no sign left the caller at the parenthesis.

**Cause.** glibc before 2.41 sets `ERANGE` for a payload that is
too large. This is glibc's bug 32045. `parse_float()` then looks
for `nan` at the start of the text, and finds only the form with
no sign. On glibc 2.44 all three forms read as NaN, in ty and in
PostgreSQL 18.6. So the result depended on the machine.

**Fix.** `read_fp()` in [`fptext.cc`](ty/src/fptext.cc) leaves
`errno` as it was when the number is a NaN. ty now gives what it
gives on a new glibc, on every glibc.

**What differs from PostgreSQL.** PostgreSQL has the same check
for `nan` and calls `strtod()` itself. So on a glibc before 2.41
it must refuse the form with no sign. This was read in its code,
not run.

**Tests.** `test_fptext.cc` reads the three forms by both public
parsers, with and without an end pointer, and checks the bits and
the length. `select_float.sql` in dg reads them too. Both fail
without the fix on a glibc before 2.41 only. The fix was checked
on glibc 2.39, and by running ty's tests with a `strtod_l()` that
sets `ERANGE` as the old one does.

### 1.109 A valid float is refused when threads read their first one at once

**Fixed 2027-01-01 (P2), found and reproduced 2027-01-01 at
`26f0ebba`, caused by the fix of 1.106.** A session got `invalid
input syntax for type double precision: "1e9"`. It can happen
once after a server starts, and only to threads that read the
first `float8` or `float4` of the process at the same time. In a
program of 16 threads, 55 of 1,500 processes refused a valid
number, and none did before the fix of 1.106.

**Cause.** `read_fp()` in [`fptext.cc`](ty/src/fptext.cc) made
the C locale in a static of the function. C++ makes the other
threads wait for it, and the wait can set `errno`.
`parse_float()` clears `errno` before the read, and refuses the
text if it is set after.

**Fix.** The C locale is made before `main()`.

**Tests.** `test_fptext.cc` in ty runs 300 processes, each of 16
threads that read their first float at once. sm, aa and dg cannot
express it: each server has one first read.

### 1.110 The search for a sample's slots goes on past a block's end

**Fixed 2027-01-01 (P3), reproduced, found 2026-12-31 by
`ROWSTORE_STATS_STUDY.md` (in git at `1f22cfdd`).**
`ANALYZE` and `TABLESAMPLE SYSTEM` of a table with a primary key
spent most of their time in `rel_keys_at()`
([`rel.cc`](sm/sm2/src/rel/rel.cc)), which finds the key at a
fraction of the table's bytes.

**Cause.** The search halves a key range until it holds 4 KB. sm1
counts a data block whole in a range that holds its end, however
short the range. A block is 16 KB before compression. Where it
was over 4 KB in the file, the search took all its 256 halvings,
about 450 size estimates a key.

**Fix.** The search also stops at a range of 20 KB or less that
has all its bytes in one half. A limit of 16 KB, as the study
tried, is not enough: a row of 2,030 bytes takes a block past it.
It also made the keys 5 times less exact in a table that
compresses well.

**Measured** on the optimized build, 600,000 rows, target 100,
the median of 7 runs:

| Statement | Before | After |
| --- | --: | --: |
| `ANALYZE`, integer key, narrow rows | 295 ms | 43 ms |
| `ANALYZE`, integer key, 64 more bytes of text | 747 ms | 80 ms |
| `ANALYZE`, text key with a shared prefix | 53 ms | 47 ms |
| `TABLESAMPLE SYSTEM (1)`, 64 more bytes, 3 runs | 44 ms | 5 ms |

The row count was within 1% of the true one before, and is within
2.1% now. The distinct values of a clustered column are as
before, far too few: see dg issue 96.

**Tests.** `sm/sm2/test/test_cluster.cc` counts the estimates
and checks the keys, for narrow and wide rows. It fails on the old
code and on a limit of 16 KB. mvcc, rel and dg see only the time.

### 1.111 `rel_keys_at()` stops early on compressed or prefixed keys

**Fixed 2027-01-01 (was P3), reproduced, found 2027-01-01 by
review of `04107816` (issue 1.110).** The search for the key at a
fraction of a table's bytes ([`rel.cc`](sm/sm2/src/rel/rel.cc))
stopped at a range of 20 KB or less with all its bytes in one
half. It took such a range for one end of a data block.

**Cause.** The 20 KB are compressed, and can hold many blocks.
All the bytes are also in one half where the keys share their
next bits, as positive integers and ASCII text do.

- In a table of 20 KB or less, every key was the table's start.
  `TABLESAMPLE SYSTEM` then gave no row, or all of them.
- In a larger table that compresses well, a text key or a key of
  two columns was less exact.

**Fix.** The search takes a range of 20 KB or less for a block's
end only after 24 halvings in a row that leave all its bytes in
one half. It keeps that block's bytes. From then on it stops at
once at a range of up to one and a half times as many. The
halvings before the first that splits the table do not count:
they go down the prefix that all its keys share.

Two other signals were tried:

- **The uncompressed bytes**, as the review proposed. Where some
  rows compress and others do not, the search took up to 660
  estimates a key.
- **The average block of the store.** A store also holds the
  table's TOAST data. Its large blocks raise the average, and the
  fault came back.

**Measured** in sm2, rows of 100 bytes that compress, 99 keys.
The error is the worst of a key's share of the rows:

| Table | Error before | Error after | Estimates a key, after |
| --- | --: | --: | --: |
| 600 rows, `int4` key | 99% | 17% | 0.9 |
| 600 rows, text key | 99% | 17% | 1.6 |
| 4,000 rows, text key | 23% | 2.0% | 3.3 |
| 20,000 rows, text key | 4.0% | 0.5% | 9.6 |
| 20,000 rows, key of two `int4` | 3.0% | 0.7% | 21.8 |

600 rows take 6 blocks or so, so 17% is the least error there.

On the optimized build, 600,000 rows, target 100, the median of
15 runs, 9 for `TABLESAMPLE`:

| Statement | Before 1.110 | 1.110 | Now |
| --- | --: | --: | --: |
| `ANALYZE`, integer key, narrow rows | 259 ms | 38 ms | 38 ms |
| `ANALYZE`, integer key, 64 more bytes of text | 702 ms | 62 ms | 62 ms |
| `TABLESAMPLE SYSTEM (1)`, 64 more bytes | 44 ms | 3.3 ms | 4.9 ms |

**What is left.** Where all the keys share their first 32 bytes
or so, the search ends at its limit of 256 halvings, and every
key is the table's start. It was so before 1.110 too.
Issue 1.116 fixed the shared prefix after the first split.

**Tests.** `sm/sm2/test/test_cluster.cc` checks the keys and
counts the estimates: small tables, a text key, a key of two
columns, and rows that compress among rows that do not. It fails
on the old code, on the code before 1.110, and without either
half of the new rule. `dg/test/tablesample_system.sql` samples
small tables. mvcc has no such search, and rel's `sm_tbl_keys_at`
only passes it on.

### 1.112 aa: a savepoint's rollback keeps a dropped membership

**Fixed 2027-01-01 (was P2), found 2027-01-01, reproduced in
SQL.** `DROP OWNED BY` deletes the role memberships that the role
granted, and digres allows it in a transaction block. aa's role
and membership changes carried no nesting level, so
`aa_subabort()` kept them. The session then committed a deletion
that it had rolled back.

```sql
CREATE ROLE a; CREATE ROLE b; CREATE ROLE c;
GRANT c TO a WITH ADMIN TRUE;
GRANT c TO b GRANTED BY a;
BEGIN;
SAVEPOINT s;
DROP OWNED BY a;
ROLLBACK TO s;
COMMIT;                  -- b is no longer a member of c
```

**Fix.** The calls that change a role, a membership or a database
to forget take the nesting level. aa keeps how to take back each
change, and `aa_subabort()` does so for its level.

**Tests.** `test_roles.cc` in aa, and `drop_owned_dead.sh` in dg.
sm cannot express it: it has no roles.

### 1.113 sm1: SERIALIZABLE reads take memory with no limit

**Fixed 2027-01-01 (was P3), found 2026-12-31 at `aa62cf48`, by
reading, and measured 2027-01-01.** The option `ssi_max_entries`
did nothing. sm1 keeps an entry for each row and range that a
SERIALIZABLE transaction reads, and for those that commit while
an older one still runs. Nothing bounded them.

**Fixed: readers piled up where none wrote.** A transaction that
wrote nothing was taken to end at `visible_ts + 1`. Its node went
once the watermark passed that, which waits for the next write.
Each transaction's end also walks every node. Now such a node
goes once the watermark reaches its snapshot: it can only be the
T1 of a structure whose T2 has an older snapshot (`sm/XCTMGR.md`
§7.7). It adds no serialization failure.

On the optimized build, 15,000 selects of one row, each a
SERIALIZABLE transaction, in one session:

| Batch | Before | After |
| --- | --: | --: |
| first | 1.4 s | 0.6 s |
| second | 3.2 s | 0.6 s |
| third | 5.1 s | 0.6 s |

`sm/sm1/test/test_ssi.cc` counts the nodes, and fails on the old
code. The scenarios of `sm/sm1/mvcc` fail if every reader goes at
its end. rel and dg see only the time and the memory.

**Fixed: a cleanup freed the node of a reader still ending.** The
fix above, `7049d9d9`, brought this in. Between a reader's commit
check and its end, the watermark can be the reader's own
snapshot. Another session's cleanup then freed the node, and the
reader's session used it after. A node now goes only once its
session has let go of it.

**Fixed: the limit** (`sm/XCTMGR.md` §7.8). Past
`ssi_max_entries`, 1,048,576 by default, sm1 makes the reads of
the largest transactions one range a table. If that is not
enough, it merges finished transactions into one, and keeps 16
bytes for each that wrote. Heap of the tracker:

| Case | No limit | Default | Limit of 100,000 |
| --- | --: | --: | --: |
| 3,000,000 rows read by key, peak | 808 MB | 254 MB | 14 MB |
| 300,000 writers, held by an older transaction | 207 MB | 98 MB | 9 MB |

- No anomaly is missed, but more transactions fail with
  `SM_ERR_SERIALIZATION`, and only past the limit.
- The limit is soft: a running transaction keeps a node, and a
  range for each table it reads.
- The pass that makes entries coarser holds `ssi_mu`, so other
  SERIALIZABLE transactions wait for it. It runs at most once for
  each half a limit of new entries. Its time was not measured.
- A transaction's end walks every node only if the watermark
  rose. With 15,000 writers held, each end did, and 15,000
  selects took 3.5 s. Their time was not measured again.

**Tests.** `sm/sm1/test/test_ssi.cc`:

- The cleanup runs between the check and the end of a reader. The
  test fails on `7049d9d9`.
- Each part that a merged transaction plays, and a cursor open
  past the limit.
- Random histories, at limits of 1, 60 and 100,000. The graph of
  what committed has no cycle. With each of 11 parts of the code
  broken in turn, a test fails.

The scenarios of `sm/sm1/mvcc` match with the limit at 1 too, in
a build made for that. Their driver, rel and dg do not pass the
option, so they cannot express the limit.
### 1.114 Retrying sm_init with a missing root can destroy databases

**Fixed 2027-01-01 (was P1), reproduced, caused by
`fb1a2f9b`.** An sm home lost its root db (`global/root`), and
the caller ran `sm_init` on it again. The call succeeded, and the
next attach destroyed every database of the home.

**Cause.** `sm1::init()` ([`env.cc`](sm/sm1/src/env.cc)) took a
missing root db for an init that a crash cut short. It made an
empty one. On attach, `sweep_base()` destroys each numbered
directory in `base/` that the root db does not name.

**Fix.** Init fails with `SM_ERR_CORRUPT` if `base/` holds a
numbered directory and the root db has no version. It changes
no file of a database. An init that a crash cut short has none, as
a database is made only after an attach. Init still finishes it.

`digres --init` was not affected: it refuses a directory that is
not empty.

**Tests.** `sm/sm1/test/test_env.cc` and
`sm/rel/test/test_init.rel` move the root db aside, see the
second init fail, move it back, and read the row. The sm1 test
fails on the old code. mvcc has one home that is always whole,
and dg cannot call `sm_init` on a used directory.

### 1.115 Parsing a float in a global initializer can crash before main

**Fixed 2027-01-01 (was P2), reproduced, caused by the fix of
1.109.** A global initializer that read a hexadecimal `float8` or
`float4` with ty ended the process with SIGSEGV, if its file came
before `libty.a` on the link line. Nothing in digres does so.

**Cause.** [`fptext.cc`](ty/src/fptext.cc) made the C locale in a
global initializer of its own. `strtod_l()` got a null locale
from a caller that ran before it.

**Fix.** The C locale is made at its first use, in a static of a
function. That function puts `errno` back, as a wait for the
static can set it (issue 1.109).

**Tests.** `test_fptext.cc` in ty runs a process that reads both
types in an initializer that runs before all of ty's. It fails on
the old code. A program linked by hand in both orders passes.

The test for 1.109 read `1e9`, which needs no C locale since ty
reads decimals with `from_chars()`. It tested nothing. It now
reads `0x1p9`, and 17 of 300 processes fail if `errno` is not
put back. sm, aa and dg cannot express either fault.

### 1.116 Composite keys collapse sample boundaries after the first split

**Fixed 2027-01-01 (was P3), reproduced, caused by the fix of
1.110, and left by that of 1.111.** `TABLESAMPLE SYSTEM` of a
small table with the key `(tenant, id)` gave all the rows of a
tenant, or none. `ANALYZE` read its rows in the same slots.

**Cause.** `rel_keys_at()` ([`rel.cc`](sm/sm2/src/rel/rel.cc))
took a range of 20 KB or less for one block after 24 halvings in
a row that left all its bytes in one half. The `bigint` keys of
one tenant share some 54 bits, so the search stopped before it
told their blocks apart.

**Fix.** The limit of 24 is gone.

- The search takes a range for a block only at its limit of 256
  halvings. It keeps that block's bytes, as before, and stops at
  once at the blocks after it. So it pays for the long descent
  once or a few times a table, and not once a key.
- In files, the bytes of two halves add up to the whole. One
  size estimate now gives both, where there were two.

**Measured** in sm2, 99 keys, rows of 100 bytes that compress,
compacted. The error is the worst of a key's share of the rows:

| Table | Error before | Error after | Estimates a key, before | After |
| --- | --: | --: | --: | --: |
| 2 tenants of 600, `(int4, int8)` | 49% | 8% | 1.3 | 1.9 |
| 30 tenants of 600, `(int4, int8)` | 3.0% | 0.5% | 2.4 | 21.9 |
| 2 tenants of 600, `(int4, text)` | 49% | 14% | 1.3 | 4.5 |
| 30 tenants of 600, `(int4, text)` | 3.0% | 0.8% | 2.4 | 59.9 |
| 20,000 rows, `int8` | 0.8% | 0.8% | 7.9 | 3.9 |
| 20,000 rows, `int8`, do not compress | 0.5% | 0.5% | 8.3 | 5.5 |
| 30 tenants of 600, do not compress | 0.5% | 0.5% | 44.3 | 23.6 |

A table of many small tenants takes more estimates than before:
each tenant's prefix is a descent of its own, which the old
search left out. Rows in memtables take as many as before. No
time was measured.

**What is left.** The limit of 256 halvings is 32 bytes of the
key. Where the keys of the table, or of a tenant, share more, the
search does not tell their blocks apart. It was so before 1.110
too.

**Tests.** `sm/sm2/test/test_cluster.cc` checks the keys and
counts the estimates, for 2 and 30 tenants, with an `int8` and a
text. All four fail on the old code. The bounds on estimates of
1.110 and 1.111 hold unchanged. `dg/test/tablesample_system.sql`
samples two tables of two tenants. mvcc has no such search, and
rel's `sm_tbl_keys_at` makes the same call.

### 1.117 sm_init succeeds when base is a regular file

**Fixed 2027-01-01 (was P3), reproduced, caused by
`fb1a2f9b`.** With a regular file named `base` in a fresh home,
`sm_init` succeeded. The attach then failed with `Not a
directory`, and a second init reported an existing home.

**Cause.** `sm1::init()` ([`env.cc`](sm/sm1/src/env.cc)) accepted
`EEXIST` from `mkdir` for any kind of file.

**Fix.** Init lists `base/`, for issue 1.114, before it makes the
root db. The list fails on a file that is no directory.

**Tests.** `sm/sm1/test/test_env.cc` makes the file, sees init
fail, removes the file, and then inits and attaches. It fails on
the old code. rel makes the same call, so it adds nothing. mvcc
and dg cannot make such a home.

### 1.118 aa: `aa_commit()` leaves `role_undo` populated after a role commit

**Fixed 2027-01-01 (was P2), found at `b9a0767f`, by reading.**
`commit_changes()` in [`aa.cc`](aa/src/aa.cc) reset the
session's copy of the roles when role changes committed, but
kept the steps that undo changes to that copy. Only
`aa_post_commit()` and `aa_abort()` cleared them.

`aa_commit()` treats a role-only commit as done without
`aa_post_commit()`, and `aa/test/` calls it that way. Two faults
were reproduced in a session used again after such a commit:

1. `aa_subabort(s, 1)` with no new change ran an old undo step
   on the copy, which was gone. It crashed with SIGSEGV.
2. `aa_subabort(s, 2)` after a new role change at level 2 found
   the old step, and kept the copy. The session then did not
   see the roles that other sessions committed.

`aa_forget_database()` added to the same list. So a database
dropped at level 1 also kept the copy, after an abort of a role
change at level 2.

digres always calls `aa_post_commit()`, and refuses
`DROP DATABASE` in a transaction block. So SQL reached none of
these.

**The fix.** `commit_changes()` clears the undo steps with the
copy that they change. Each dropped database keeps its own
level, as a change to an object's entry does, and the list of
undo steps has only changes to roles and memberships.

**Tests.** In `aa/test/test_roles.cc`, "a commit leaves no role
change to undo" and "an abort with a database to forget drops
the snapshot". Both fail without the fix. dg cannot express
them, as SQL does not reach the faults.

### 1.119 sm can use an index built with an older ICU collation

**Open.** SM_REPORT.md, `485813cb`.

Issue 1.95 let the catalog open after an ICU upgrade.
`cat_open()` warns about a version change. An affected index can
still miss a row or accept a duplicate. This concerns hosts that
use ICU collations. digres does not yet use them.

**What closes it.** Keep unrelated tables available. Prevent
reads and writes through affected indexes until a rebuild
restores the order. Test a changed version, a rebuild and a
reopen.

### 1.120 sm1: `prepare()` reads a transaction after it is published

**Fixed 2027-01-01 (was P1), found 2027-01-01 by the nightly's `tsan-sm3` at
`ec67be9f`.** `prepare()` in
[`xct.cc`](sm/sm1/src/xct.cc) calls `register_prepared(db, g,
key)` and then sets `s->prepared_xid = g->xid`. From the call
on, another session can run `commit_prepared()` or
`abort_prepared()` on `g`. That call resets `g` and then frees
it. So `prepare()` can read freed memory, and keep a wrong xid
in the session. `706e04c0` (issue 1.94) added the line.

ThreadSanitizer reports the write in `reset()` from
`commit_prepared_txn()` against the read in `prepare()`, in the
`test_colstore.cc` case that resolves from a second thread.

**Fix.** `prepare()` reads `g->xid` before
`register_prepared()`.

**Tests.** `sm/sm1/test/test_2pc.cc` prepares 100 transactions
while a second thread commits them by gid. Under ThreadSanitizer
it reports the race without the fix, and no race with it. A
build with no sanitizer does not see the read, so the test
proves nothing there. mvcc, rel, aa and dg cannot stop a thread
between the two lines.

### 1.121 sm1: `page_drop()` can write to a dropped column family

**Fixed 2027-01-01.** Found by the nightly's `tsan-sm1` at
`ec67be9f`. Outside a transaction,
[`page_drop()`](sm/sm1/src/page.cc) took no lock on the store. It
looked the store up, then wrote a `DeleteRange`. A drop of the
store could remove its column family between the two.
`keys_drop()`, which issue 2.33 added, did the same. So the
`DROP INDEX` of any index could meet a `DROP TABLE` of its table.

**Worse than filed.** RocksDB fails the write with `Invalid
column family specified in write batch`, and then fails each
later write of the database. The next commit's record is one of
them, and sm1 then aborts the process. The new test shows it: the
process dies at the first commit after the race.

**Fix.** Outside a transaction, both calls are now work on the
store (`sm1::store_work_begin()`,
[`LOCKMGR.md`](sm/LOCKMGR.md) §2.3). They hold IX on it from the
look to the write, and a drop of the store waits for them. A
store that is gone is success.

**What is left.** The IX is asked for without a wait. If another
transaction holds the store's X to drop it, the call does
nothing. If that transaction then aborts, the dropped index's
entries or pages stay on disk until the store goes, as after a
crash. No answer changes.

**Test.** Two cases in `sm/sm1/test/test_page.cc`. One forces the
drop between the look and the write. The other has a drop that
aborts. No SQL test can force the race.

### 1.122 sm1: a test hook takes two mutexes in the reverse order

**Fixed 2027-01-01.** Found by the nightly's `tsan-sm1` at
`ec67be9f`. `sweep_in_copy()` in
[`test_chain.cc`](sm/sm1/test/test_chain.cc) called
`gc_sweep_txn()` while its thread held a key's latch. So it took
`gc_run_mu` under the latch. A GC run takes the latch under
`gc_run_mu` in `chain_repair()`. ThreadSanitizer reported two
lock-order inversions, and `tsan-sm1` failed. `sweep_in_reap()`
took the same order, but was not reported.

Only the hooks took this order, and no other build has them. So
no server could deadlock on it. A test could, as its database
has a GC worker.

**Fix.** The tests take `gc_run_mu` before the write, as a GC run
does, and the hooks sweep under it. A sweep on a thread of its
own, as first proposed, would hide the report but not the
deadlock: the test would hold the latch while it joins a thread
that can wait for the GC run.

**Test.** The cases of `test_chain.cc` report no inversion under
ThreadSanitizer. They reported two before.

### 1.123 sm1: `keys_drop()` can write to a dropped column family

**Fixed 2027-01-01 with issue 1.121, by the same change.** Found
at `2a4033c5`, by reading.
[keys_drop()](sm/sm1/src/page.cc#L394-L414) has the same
unlocked write race as issue 1.121 (`page_drop()`), which was
filed before `2a4033c5` added `keys_drop()`.

`DROP INDEX` of an LSM index calls `keys_drop()` from
`sm1::on_commit()`, after the commit has released the table
lock. `keys_drop()` looks up `storeid` with `db_store()` and
calls `drop_range()` (`st.rdb->Write()` with `DeleteRange`)
without holding a lock on the store:

1. Session 1 commits `DROP INDEX` on an LSM index and enters
   `keys_drop()`, which reads `st` from `db_store()`.
2. Session 2 runs `DROP TABLE` on the same table (or GC runs)
   and `finish_drops()` drops the column family under store X.
3. Session 1 writes `DeleteRange` to the dropped column family
   in `drop_range()`. RocksDB fails the write group, which can
   abort the process when commit records share the group.

**Reproduced at `7cac5d65` in a temporary sm1 test.** A hook
paused the callback before the range write. A second session
dropped the store and ran `finish_drops()`. On resuming,
`keys_drop()` returned -1. RocksDB reported an invalid column
family in the write batch. The test did not check the effect
on other commits.

**What closes it.** Guard `keys_drop()` against a concurrent
store drop the same way issue 1.121 guards `page_drop()`
outside a transaction (hold store IX across the lookup and the
`DeleteRange`, or treat a store being dropped as success), and
add a test forcing the drop between lookup and write.

### 1.124 sm1: a long prefix can make `keys_drop()` delete unrelated keys

**Fixed 2027-01-01 (was P1), found by reading `2a4033c5`.**
[`keys_drop()`](sm/sm1/src/page.cc) removes every version of the
keys under a prefix, with one range delete. Its only production
caller, `idx_drop_entries()` in
[`index.cc`](sm/sm2/src/rel/index.cc), uses a two-byte index ID,
and did not hit this case.

**Cause.** The bounds of the range were the class byte and the
prefix. The comparator takes the last 12 bytes of a key of at
least 13 bytes for its version suffix. So it took 12 bytes of a
long prefix for one.

- For a prefix of twelve `k` bytes, both bounds compared as empty
  user keys. The range missed the matching rows.
- For eleven `k` bytes followed by `0xFF`, the range included an
  unrelated key of twelve `j` bytes.

**Fix.** Each bound now ends in a version suffix of 12 zero
bytes, the least there is. The comparator then sees the whole
prefix. The rule that no key of the store is shorter than the
prefix is gone from [`sm1.h`](sm/sm1/include/sm1.h): such a key
stays.

**Test.** `keys_drop takes a prefix of any length` in
`sm/sm1/test/test_page.cc`: 30 prefixes of 1 to 31 bytes, with
and without a last `0xFF`. Before the fix, it failed for each
prefix of 12 bytes or more. No isolation scenario, `.rel` test or
SQL test can express it, as an index ID is always two bytes.

### 1.125 sm1: erasing a pending key can write to a dropped column family

**Fixed 2027-01-01.** Found with issue 1.121, and reproduced at
`2a4033c5`. After a commit, `fileset_committed()` in
[`fileset.cc`](sm/sm1/src/fileset.cc) looked up each store the
transaction wrote a file set to, then erased a pending key in it.
`publish_commit()` in [`xct.cc`](sm/sm1/src/xct.cc) called it
after it released the locks. So a `DROP TABLE` that waited for
the commit could drop the column family between the two.

RocksDB then failed each later write of the database, until the
server started again. A commit record that failed so aborted the
process, as in issue 1.121.

**Reproduced** with a sleep of 300 ms before the `Delete`:

1. Session A runs `INSERT INTO c SELECT generate_series(1,
   20000)` on a column store table `c`.
2. Session B runs `DROP TABLE c`, and waits for A.
3. A commits. B drops the store while A sleeps.
4. An `INSERT` into any other table fails with `Invalid column
   family specified in write batch`.

With no sleep, the race was not seen.

**Fix.** The commit erases its pending keys before it releases
its locks, as an abort did already. The drop waits for the
table's lock, so it comes after the erase. `COMMIT PREPARED` uses
the same code.

**Cost.** A load makes a file set for each 1,000 rows, and erased
each key by a write of its own. It now erases all of them by one
unsynced write, and finds the sets it did not put by a sorted
list, not by a scan of every put for each set. So the locks are
held for that one write more. A transaction with no file set, as
each one on row stores only, does no more work.

**What is left.** The table's lock is sm3's. A caller of sm1 that
takes no such lock, and drops a store that another transaction
writes to, has no such protection. sm3 always takes it.

**Test.** One case in `sm/sm1/test/test_fileset.cc` forces the
drop between the look and the erase, for a commit, a
`COMMIT PREPARED` and an abort. No SQL test can force the race.

### 1.126 A quotient of two short `numeric` values is rounded twice

**Fixed 2027-01-01 (was P2).** Found by the checks of issue 8.11
(independent checks of decimal results), at `fdd0fcf9`, and
reproduced in SQL. The 17th digit could be 1 too high.

```sql
CREATE TABLE t(a numeric(6,0), b numeric(6,0));
INSERT INTO t VALUES (894738, 36203);
SELECT a / b FROM t;
  -- gave 24.714471176421844
  -- the quotient is 24.71447117642184349..., so it is now ...843
```

**Cause.** `ty_dec64_div()` rounded the quotient to PostgreSQL's
scale, and `ty_dec64_from_dec128()` rounded that to 17 digits. If
the first rounding made a half, the second rounded it up. Issue
1.64 (a cut `numeric` is rounded twice) fixed the same fault in
the casts. About 1 in 400 quotients of two random 6-digit numbers
was wrong.

**Fix.** `ty_dec64_div()` cuts the quotient at PostgreSQL's
scale, and only the fit to 17 digits rounds it. A cut never
changes on which side of a half the value is. A quotient that
loses no place in the fit is rounded at PostgreSQL's scale, as
before. The speed is the same.

**Left.** `(a::decimal128 / b)::decimal64` still rounds twice, as
the cast sees a quotient that is rounded already. Values that are
stored already do not change.

**Tests.** `ty/test/test_decimal.cc`,
`dg/test/select_numeric.sql`, and 180 vectors of
`ty/test/gen_vectors.py`, whose rule is now the exact quotient
rounded once. The sm layers do not divide decimals.

### 1.127 sm1: DROP INDEX frees unrelated cursors too early

**Fixed 2027-01-01 (was P2), introduced by `69b42bef`.** At a
commit, [`page_drop()` and `keys_drop()`](sm/sm1/src/page.cc)
call `store_work_begin()` on the caller's session. Its internal
[`begin()`](sm/sm1/src/xct.cc#L766) freed all closed cursors.
[`sm.h`](sm/include/sm.h#L873) lets callers close them after the
commit, before their next begin. Such a close, or a read, then
used freed memory: the new sm3 test crashed.

**Fix.** `store_work_begin()` sets the session's closed cursors
aside over its own begin. The lock on the store is as before.

**Tests.** `sm/sm1/test/test_page.cc` has a commit that runs each
call with a cursor open. `sm/sm3/test/test_table.cc` drops an LSM
index and a tree with a cursor open. An mvcc scenario, rel and
`dg/test` cannot express it: none holds a cursor past a commit.

### 1.128 sm1: the new prepare test can wait forever

**Fixed 2027-01-01.** Reproduced at `476e0a01`. The test for
issue 1.120 in [`test_2pc.cc`](sm/sm1/test/test_2pc.cc) ignored
errors from `list_prepared()` and `commit_prepared()`, and
waited for each commit with no limit. With each timestamp lease
write failing, it never ended.

**Fix.** The resolver stops at its first error, and the test
fails with the message of that error. The test waits 30 s at most
for each commit.

### 1.129 sm1: a test of sequences fails about one run in five

**Fixed 2027-01-01 (was P3), found at `cafe4482` by a run of the
sm1 suite.** The test case `sequences that renew at once repeat
no value after a kill` in
[`test_seq.cc`](sm/sm1/test/test_seq.cc) failed now and then:

```
test_seq.cc:871: ERROR: CHECK( highest[i] > 0 ) is NOT correct!
```

It failed 4 of 20 runs at `936607d0`, on a debug build. Issue
2.35 added the test.

**Cause.** A child process draws from four sequences, with a
thread for each. The test killed it after 2,000 values in total.
The first threads can draw them in a few ms, and a thread can
start up to 20 ms after the first. Then its sequence had no value
yet. The checks for a repeated value passed in each failed run,
so this was a fault of the test, not of sm1.

**Fix.** The test kills the child once each sequence has reported
500 values. So each one has also renewed its lease many times. A
sequence that is stuck fails the test after a million values in
total.

**Checked.** No failure in 600 runs, 400 of them with 16 side by
side.

### 1.130 sm1: a commit without an xid leaks a temporary file

**Fixed 2027-01-01 (was P3), reproduced at `a81f064f`,
`7050e263` and `e8d6d899`.** The commit path for a transaction
without a transaction ID (xid) skipped `fileset_committed()`. It
cleared the list of pending sets without unlinking their files.

1. Create a temporary store and commit.
2. In a new transaction, call `fileset_append()` once.
3. Commit without calling `fileset_put()`. The file remained.

An abort removed the file. The [test for issue 1.9][tmp-put]
puts another set. That put assigns an xid, so the commit
removed the file too.

**Fix.** That path of [`commit()`](sm/sm1/src/xct.cc) calls
`fileset_committed()` if a set is pending. Any other commit
without an xid does no more work than before.

**Test.** `sm/sm1/test/test_fileset.cc`: the files are gone while
the session is open, at each level, and when the transaction
drops the store.

[tmp-put]: sm/sm1/test/test_fileset.cc

### 1.131 sm1: prepare accepts a write to a temporary file set

**Fixed 2027-01-01 (was P3), reproduced at `a81f064f`,
`7050e263` and `e8d6d899`.** `prepare()` checks `temp_touched`.
A write of a temporary file left that flag clear until the
transaction put the set's key.

1. Create a temporary store and commit.
2. In a new transaction, call `fileset_write()` once.
3. Call `prepare()`. It succeeded. After a `fileset_put()`, it
   returned `SM_ERR_INVALID`.

**Fix.** `pending_put()` in [`fileset.cc`](sm/sm1/src/fileset.cc)
sets the flag at the set's first file, as the
[temporary store rule][tmp-prep] says.

**Test.** `sm/sm1/test/test_fileset.cc`: the prepare is refused
after a write and after an append, the caller can abort, and a
transaction that only reads the store is prepared.

[tmp-prep]: sm/TEMPTABLE.md#35-what-else-differs

### 1.132 sm1: a writer can miss the rollback that frees its row

**Fixed 2027-01-01 (P3). Found by reading, in the work on issue
2.37, and reproduced at `f192fdab` with a stop before the
wait.** A writer read an uncommitted version, and then called
`lock_wait_xact()` in
[`lockmgr.cc`](sm/sm1/src/lockmgr.cc), which lists it as a
waiter. A rollback to a savepoint could come between the two:

1. T1 sets a savepoint and updates a row.
2. T2 updates the row, and sees T1's version.
3. T1 rolls back to the savepoint. The version is gone, and
   `lock_wake()` finds no waiter.
4. T2 lists itself, finds T1 active, and sleeps.

T2 then waited until T1 ended, or rolled back again, though
nothing blocked it. By reading, if T1 then waited for T2, the
deadlock search found a cycle that was not there. No result was
wrong. All six calls that wait so had the gap.

The gap is older than issue 2.37. Before, a rollback to a
savepoint by any session could end the wait by chance.

**Fix.** The database counts its rollbacks to a savepoint, and a
session keeps the count as of its last wait
([`LOCKMGR.md`](sm/LOCKMGR.md) §3.6). If the two differ,
`lock_wait_xact()` returns with no wait, and the writer reads
the key again. Its callers do not change, as each reads again
after a wait.

- A write with no conflict does no more work.
- A writer that conflicts reads the key once more if any
  transaction rolled back to a savepoint since its last wait.

Two cases in [`test_lock.cc`](sm/sm1/test/test_lock.cc) roll back
as the wait begins: in each of the six calls, and in a
transaction that the writer does not wait for.

### 1.133 sm2: a seek can succeed on a closed LSM cursor

**Fixed 2027-01-02 (was P3).** Reproduced at `eadf76c6` in sm2
and rel after `ac840a59`. A rollback closes an LSM cursor opened
after the savepoint. A seek should then fail with
`SM_ERR_SCANCLOSED`.

1. Insert 8,999 copies of `b` followed by `1` into a text
   column with a nonunique LSM index.
2. Set a savepoint.
3. Open an index cursor and read the entry.
4. Roll back to the savepoint.
5. Seek to the same text with a final `2` in place of `1`.

The seek succeeded with `widened` set. `idx_scan_seek()` leaves
the cursor in place when the shortened bound matches the start of
the last key, and did not ask sm1 first if the cursor was closed.
For the same reason, a seek back, or one of a cursor that had
given its end, gave `SM_ERR_INVALID` on a closed cursor.

**Fix.** [`idx_scan_seek()`](sm/sm2/src/rel/index.cc) first asks
`sm1::scan_usable()`, a new call. It has the checks that
`sm1::scan_seek()` made, which now calls it. No host calls the
seek yet. A step to the next entry does not change.

A tree's cursor is not closed by a rollback: it holds no view.

**Tests.** `test_tree_index.cc` seeks cursors that a rollback and
a commit closed. `test_cursor.rel` does so after a rollback.

### 1.134 fx: batch boundaries change whether an integer sum overflows

**Fixed 2027-01-01.** The fix of issue 2.54 made this bug. It
added a batch's own total to the running sum, and tested that
addition alone. Rows that passed an int8 and came back within a
batch gave no error:

1. Stream 4,294,967,296 copies of `INT32_MIN` to reach
   `INT64_MIN`.
2. Send `-1` and `1` together in the last batch. The sum
   returned `INT64_MIN`.
3. Send those two rows in separate batches. The first of them
   raised `TY_ERR_RANGE`.

**Fix.** `fx_sum_ints()` of [`fx_exec.cc`](fx/src/fx_exec.cc)
tests each row when the running sum is so near an end of an int8
that the rows of one batch can pass it. Any other batch is added
on vector instructions, with no test, as it cannot pass an end.
The time of a row did not change.

**Tests.** `test_fx.cc` starts a sum at and near both ends, and
adds rows in one batch and in a batch for each row. It calls
`fx_sum_ints()`, as 2^32 rows of int4 are too many for a test.
The steps above were run by hand: both layouts raise the error.
dg, sm and mvcc have no test of it, for the same reason.

### 1.135 fx: named aggregates in brackets are accepted

**Fixed 2027-01-02 (was P3).** Found by code review at
`474b949e`. `read_aggs()` in [`fx_text.cc`](fx/src/fx_text.cc)
read `[as c (count)]` as a named aggregate: it did not look at
the bracket. Every other clause is refused in square brackets.

Now only `(as c (count))` is one. Another bracket fails with
`FX_ERR_INVALID`, at its place in the text.

**Tests.** `test_tree.cc`, "tree: errors of a text".

### 1.136 fx: `fx_tree_open()` checks a node's own limit and spill before `env`

**Fixed 2027-01-02 (was P3).** Found by code review at
`474b949e`. `fx_tree_open()` checked each node with the node's
own `memory_limit` and `spill`, and only then gave it those of
`env`. So a tree that a host built with `memory_limit = 0` in a
node failed, with a good `env`.

`check_node()` now checks a copy of the node that has `env`'s
fields, as [`fx.h`](fx/include/fx.h) says. A bad `env` still
fails before a source is taken. The cost is one more copy of each
plan of a tree at its open.

**Tests.** `test_tree.cc`, "tree: the host's limit and spill
replace those of a node". digres gives each node the defaults, so
no SQL reaches the fault.

### 1.137 aa: an `ALTER ROLE` undoes another session's change of the role

**Fixed 2027-01-02 (was P1).** Found while writing the tests of
issue 8.15, and reproduced at `a42fa1f9` with two sessions:

1. A session runs `ALTER ROLE r PASSWORD 'x'` on a superuser. It
   reads the role's row, and then hashes the password.
2. Another session commits `ALTER ROLE r NOSUPERUSER`.
3. The first session puts its changed row, and commits.

Both succeeded, and `r` was a superuser again. In a loop, 265 of
607 revokes came back. A `DROP ROLE` in step 2 also came back.

aa took the row to compare with at the change, not at the
caller's read. So it compared the other session's commit with
itself, and found no conflict.

- `aa_replace_role()` and `aa_replace_member()` take the row that
  the caller read. They fail with `AA_ERR_CONFLICT` if the
  session no longer sees that row.
- digres gives them the syscache's tuple. The statement fails
  with "could not serialize access due to concurrent update".
  PostgreSQL fails it with "tuple concurrently updated".
- The cost is one comparison of rows for each `ALTER ROLE` or
  `GRANT` of a role.

**Tests.** `test_roles.cc` changes and drops a role and a
membership after another session's read. `test_concurrent.cc`
does so at random. `role_change_race.sh` does it in SQL for a
revoke, a rename and a drop. The same loop now loses 0 of 619.
SQL cannot reach the case of a membership: `GRANT` locks the role
before it reads.

### 1.138 fx: a `GROUP BY` that gives one expression twice ends the server

**Fixed 2027-01-02 (was P1).** Found by `sqldiff.py` (issue
8.10), and reproduced at `12980f21`. On a column store table,
each of these stopped a debug server:

```sql
SELECT k, count(*), count(*) FROM t GROUP BY k;
SELECT k, k, count(*) FROM t GROUP BY k;
```

fx gives each expression once, so the plan node projects its
rows. The groups come back from a tuplestore as tuples. The
projection was made for a virtual slot, whose values are there
already, so it did not deform the tuple. It read values that
nothing had set. A build without assertions reads them too, which
can give a wrong result.

`project_fx()` now deforms the row first. A query with no
projection does no more work than before.

**Tests.** `columnar_same_output.sql` gives an aggregate, a key
and a text key twice, with and without a join. `sqldiff.py` makes
such queries at random.

### 1.139 dg: `upper()`, `lower()` and `initcap()` change ASCII letters alone

**Fixed 2027-01-02 (was P3).** Found by `sqldiff.py` (issue
8.10). `digres --init --help` said that `C` and `C.UTF-8` both
mean "byte-order collation with Unicode case rules". The case
rules are ASCII's:

| | digres | PostgreSQL 18, `C` | PostgreSQL 18, builtin `C.UTF-8` |
| --- | --- | --- | --- |
| `upper('été')` | `éTé` | `éTé` | `ÉTÉ` |
| `initcap('été')` | `éTé` | `éTé` | `Été` |
| `'é' ~ '\w'` | false | false | true |

The behavior stays, as it is that of PostgreSQL's `C`. What is
said of it changed:

- The help says that both names mean `C`, and that
  `COLLATE "pg_c_utf8"` has Unicode's rules.
- `--locale=C.UTF-8` is still accepted, as scripts give it. It
  now prints a warning that it is taken as `C`.
- [`UNSUPPORTED.md`](dg/UNSUPPORTED.md) has the difference.

The other choice was to make the builtin `C.UTF-8` the default.
It would change the results of a data directory made before.

**Tests.** `initdb.sh` checks the warning, and the case rules
with and without `COLLATE "pg_c_utf8"`.

### 1.140 sm: a failed batch read leaves the previous results

**Fixed 2027-01-02.** Reproduced at `1bca960d` after `30c301a0`.
[`sm_tbl_read_keys()`](sm/SM_API.md#sm_tbl_read_keys) promises
to clear every result on error. Its `rc` vector is allocated
before the loop that sets the outputs. When that failed, the call
returned -1, and `found` stayed true from an earlier call, with
its pins, tuples and lengths.

Three calls that read one row into a ref had the same fault with
no lack of memory. `sm_tbl_read()`, `sm_tbl_read_latest()` and
`sm_tbl_read_key()` failed on a bad key and left the ref set,
where sm.h says it is zero. digres was not exposed: it raises the
error before it looks at an output.

**Fix.** `sm_tbl_read_keys()` clears each array after any error.
`guard_ref()` in [`sm.cc`](sm/src/sm.cc) does it for a read into
a ref, `sm_row_scannxt()` too.

**Tests.** `sm/rel/test/test_api.cc` is new, as a script of rel
cannot fail an allocation or give a bad key. It fails each of the
first six allocations of a repeated batch read, and checks every
output. It reads with a bad key by each of the three calls. On
the old code both cases fail.

**Not tested, and not fixed.** RocksDB is not safe when an
allocation throws inside its own read (RocksDB issue 2, §4). So
the test stops before RocksDB is called. A pin that such a read
had taken is out of sm3's lists until the session closes.

## 2. Costs to profile

Found 2026-11-06 by `bench/leak/privcheck.sh`, not by a review.

### 2.1 A statement that reads nothing costs digres 12% more

**Closed 2026-11-06: profiled, not fixed.** The superuser's
prepared `select a from e where false`, on an empty table, costs
digres 2,854 more instructions than PostgreSQL 18. The cause is
sm's work for each transaction. The extra cost is in the session,
not in a background thread: an idle digres runs about 12,000
instructions a second.

**By owner.** Exact instructions a statement, at 4abf45ee, on the
aarch64 WSL2 box. `t` is the statement above, `pt` a warm point
read of `narrow`.

| Owner | `t` digres | `t` PostgreSQL | `t` gap | `pt` gap |
| --- | --- | --- | --- | --- |
| PostgreSQL's code | 16,586 | 20,713 | -4,127 | -15,954 |
| sm | 3,329 | 0 | 3,329 | 5,216 |
| RocksDB | 4 | 0 | 4 | 7,271 |
| libc malloc and free | 1,504 | 0 | 1,504 | 1,522 |
| libstdc++ new and delete | 658 | 0 | 658 | 828 |
| digres's adapter, `access/sm` | 859 | 0 | 859 | 1,930 |
| aa | 161 | 0 | 161 | 177 |
| libc, the rest | 2,652 | 2,103 | 549 | 1,016 |
| the loader and libgcc | -143 | -59 | -84 | 0 |
| **Total** | **25,611** | **22,757** | **2,854** | **2,006** |

**What digres adds.** Five calls make a fixed cost, 7,522
instructions a statement in `t`. They include code of each owner
above. `pt` pays the same within 36 instructions. Each runs once
a transaction:

| Call | Instructions | What it does |
| --- | --- | --- |
| `sm_tbl_open` | 2,748 | opens the table's handle, under `LockRelationOid` |
| `sm_commit` | 1,748 | commits sm's transaction |
| `sm_tbl_close` | 1,193 | closes the handle, in `close_tables()` |
| `pg_global_post_commit` | 1,015 | digres's work after a commit |
| `sm_begin` | 818 | begins sm's transaction |

The open and the close, 3,941 together, are more than the whole
gap. The table's lock is inside the open.
[`SM_API.md`](sm/SM_API.md) makes this the contract: an
`sm_tbl_t` lasts one transaction. So the cost comes from the
design and is not a bug. digres makes 10 calls of `operator new`
a statement, some of them in the open, where PostgreSQL's `t`
calls no `malloc`.

**What digres saves.** PostgreSQL's code runs 4,127 fewer
instructions. Its lock manager and light locks are the most of
it: `LockAcquireExtended`, `LWLockAcquire`, `LWLockRelease`,
`LockReleaseAll`, `FastPathUnGrantRelationLock`, 1,755 together.
Its hash walks and lookups are 948 more (`hash_seq_search`,
`hash_bytes`, `hash_search_with_hash_value`). The catalog cache
is 355, and `pgstat_report_activity` 239.

**Why the point read's gap is smaller.** The fixed cost is the
same. The read itself costs digres less: `pt` less `t` is 19,218
on digres and 20,065 on PostgreSQL, 847 fewer.

**How to repeat it.**

1. Run each server under `valgrind --tool=callgrind`, one server
   a run, on data already loaded.
2. Run prepared pgbench for two lengths, as 2,000 and 12,000 for
   `t`. For `pt`, run 150,000 and 170,000, so that the diff holds
   only warm statements.
3. Take each function's count, the second run less the first,
   over the difference in statements.
4. For PostgreSQL, read the backend's dump, the largest of them.

The totals agree with `perf stat`: 25,611 against 25,600, and
22,757 against 22,763.

**Warnings for a profile on this box.**

- Do not use `perf record` for symbols. A statement repeats the
  same instructions, so a fixed period aliases: `aa_commit` read
  454 in one run and 58 in the next. The totals agree, so it does
  not show. The sample rate is also capped at 2,250 a second.
- Trust callgrind's self costs. Its inclusive costs near the top
  of the stack are wrong, as aarch64 tail calls leave frames that
  never return: `PortalStart` read 179 million. Below that, read
  the raw call edges, and use a function only if its callers'
  charge equals its self cost and its children's. A child's name
  can still be wrong.
- `perf stat -p` counts a forked child. A child, probably
  autovacuum, raised PostgreSQL's `t` to about 44,900 in two
  profile runs. Count the backend alone, or set
  `autovacuum = off`.

**Not done: a fix.** A handle kept across transactions might save
part of the open and the close; the saving is not measured, and
the lock must still be taken. It changes
[`SM_API.md`](sm/SM_API.md)'s contract, and a catalog change
would have to reach a kept handle. It is not designed, and no
case has been checked.

### 2.2 `sm_tbl_open` is too heavy

**Closed 2026-11-08: built, and at parity.** A statement that
reads nothing costs digres 1% less than PostgreSQL, and the same
with 16 secondary indexes as with none. It was 12% more, and 3.5%
more on 2026-11-06. The target is parity on `WHERE false`.

**Measured again 2026-11-08** by `bench/micro/idxopen.sh`, at
`823d0e85`, on the release build, aarch64. Instructions a
statement, prepared, superuser, by index count. The text and
tables below this one are the measure of 2026-11-06, kept as
history.

| Statement | Index kind | System | 0 | 1 | 4 | 16 |
| --- | --- | --- | --- | --- | --- | --- |
| `WHERE false` | lsm | digres | 22,288 | 22,285 | 22,285 | 22,286 |
| | btree | digres | 22,290 | 22,306 | 22,321 | 22,316 |
| | btree | PostgreSQL | 22,405 | 22,405 | 22,410 | 22,513 |
| point read | lsm | digres | 40,724 | 42,653 | 44,758 | 43,694 |
| | btree | digres | 40,706 | 42,053 | 41,876 | 41,874 |
| | btree | PostgreSQL | 39,932 | 39,976 | 40,185 | 40,325 |

- `WHERE false` is 0.990 to 0.996 of PostgreSQL's. The spread of
  PostgreSQL's cell at 16 indexes is 15.7%; digres's are 0.05%.
- A point read is 1.02 to 1.11 of PostgreSQL's: 1.04 to 1.05 with
  btree indexes, 1.07 to 1.11 with lsm indexes at 1 to 16.
  How a point read's cost moves with the data is §2.3.

**What it does now.**

1. `sm_tbl_close()` (`sm/src/sm.cc`) parks the handle on the
   session.
2. `sm_tbl_open()` takes a parked handle back, and calls
   `sm3::tbl_reopen()`. This takes the table-oid lock and reads
   the definition, in each transaction.
3. The same definition keeps the rel and the indexes. A new one
   makes them again. The index states are read again only if
   `cat_epoch()` has moved.
4. An index opens at its first use (`use_index()` in
   `sm/sm3/src/table/table.cc`).
5. A parked handle's age starts at 128. It halves at the end of
   each transaction that opened a table, and at 0 the handle is
   freed. A session keeps at most 1,024.

[`SM_API.md`](sm/SM_API.md)'s contract stays: a handle is good
for one transaction. digres does not change. The reopen must read
the definition under the catalog's mutex: a commit of DDL
releases the table-oid lock before it publishes, so a check
without the mutex could keep the old definition.

**Measured** by `bench/micro/idxopen.sh`, on the data each run loaded.
Instructions a statement, prepared, superuser, on 2026-11-06.

| Statement | Index kind | System | 0 | 1 | 4 | 16 |
| --- | --- | --- | --- | --- | --- | --- |
| `WHERE false` | lsm | digres, before | 25,653 | 26,675 | 29,243 | 39,647 |
| | lsm | digres, now | 23,563 | 23,559 | 23,559 | 23,563 |
| | btree | digres, before | 25,649 | 26,793 | 29,594 | 39,842 |
| | btree | digres, now | 23,558 | 23,604 | 23,595 | 23,599 |
| | btree | PostgreSQL | 22,794 | 22,761 | 22,773 | 22,871 |
| point read | lsm | digres, before | 42,315 | 43,505 | 46,520 | 66,076 |
| | lsm | digres, now | 40,299 | 41,274 | 41,995 | 48,676 |
| | btree | digres, before | 42,848 | 47,887 | 50,548 | 63,248 |
| | btree | digres, now | 40,370 | 44,634 | 44,775 | 44,828 |
| | btree | PostgreSQL | 41,174 | 41,214 | 41,421 | 41,519 |

The saving at no secondary index is about 2,090 a statement. The
gap left on `WHERE false` is about 800.

**Not measured:** what opening on demand saves. It helps only a
session's first open of a table, and a first open after DDL, and
a slope leaves both out. `sm3/test/test_lock.cc` shows which
indexes open.

**Where an open's instructions go now.** Exact counts by
callgrind, by the method in §2.1, on `WHERE false`. Edges are
approximate near tail calls: callgrind charges `sm_tbl_open`
1,388, of which 321 is digres's insert into `open_tables()`.

| Path | Part | Instructions |
| --- | --- | --- |
| Reopen, 0 or 16 indexes | all of it | about 1,070 |
| | the table-oid lock | about 570 |
| | the definition's read | about 400 |
| | the rest | about 100 |
| First open, no index | all of it | about 3,700 |
| First open, 16 indexes | all of it | about 7,900 |

- A reopen reads no storage: RocksDB's code runs 4 instructions a
  statement, and the index states are not read.
- `sm_tbl_close` costs 99, and aging 33 at a commit.
- A first open grows by about 262 an index, all in
  `load_states()`. It takes the catalog's mutex once for each
  index, used or not. Taking it once for the loop would save part
  of this, on first opens only.
- The definition's read must stay under the mutex. A check of the
  epoch under the mutex, in place of the lookup, might save about
  200. This is an estimate.

**A plan's sizes are read once a session.** A session's first
plan of a table calls `approxsize` for the table and for each
index: 17 calls and about 61,700 instructions with 16 indexes, in
RocksDB's `GetApproximateSizes`. `kept_estimate()` in `smstore.c`
keeps the answers by epoch, so later plans make no such call.

Each statement planned, by the simple protocol, on the same
tables, median of 4 runs:

| Table | digres | PostgreSQL |
| --- | --- | --- |
| no secondary index | 55,956 | 57,303 |
| 16 indexes | 93,632 | 110,006 |

**Not explained:** a new connection's statement costs about
630,000 more on the table of 16 indexes than on the table of
none. The size calls are about a tenth of that.

**Tests:** `sm/rel/test/test_reopen.rel`,
`sm/sm3/test/test_lock.cc`, `dg/test/parked_tables.sh`. An
isolation scenario cannot express this: the change is above sm1.

### 2.3 A point read's cost depends on the state of the data

**Closed 2026-12-27: explained, and `bench/micro/idxopen.sh` now
measures a compacted store.** A point read searches each sorted
run of the table's store that a lookup can visit. The index count
adds nothing to a point read once the store is compacted.

**The cause.**

- A memtable has no bloom filter. A read that misses it still
  searches its skiplist, by the store's comparator. An empty
  memtable is skipped.
- A level 0 file costs a little. The files below it are checked
  by a prefix bloom filter and a hash index, at almost no cost.
- A table's indexes share its store. `CREATE INDEX` writes their
  entries, and RocksDB flushes each 64 MB of memtable. The
  entries left in the memtable depend on where those flushes
  fall. So separate loads differed: 45,771 and 48,676 for lsm
  with 16 indexes.
- A restart flushes the memtable, and leaves a level 0 file.

**Measured** on one load, then in each state. Instructions a
point read, as `bench/micro/idxopen.sh` counts them, on the release
build:

| State | lsm, 0 indexes | lsm, 16 indexes | btree, 1 index |
| --- | --- | --- | --- |
| as loaded | 44,595 | 48,263 | 46,279 |
| after a restart | 44,661 | 45,201 | 44,921 |
| after `VACUUM` | 44,626 | 44,571 | 44,657 |

A memtable's cost alone: a compacted table of 100,000 rows,
with rows added that no read matches.

| Memtable entries | Keys after the keys read | Keys among the keys read |
| --- | --- | --- |
| 1,000 | +1,202 | +1,163 |
| 14,000 | +1,336 | +3,382 |
| 50,000 | +1,348 | +3,540 |
| after a flush, one level 0 file | +78 | +612 |

**What is done.**

1. `bench/micro/idxopen.sh` runs `VACUUM` on each table after the
   load. On digres, `VACUUM` compacts the store
   (`sm_tbl_compact()`).
2. `tbl_compact()` ([`table.cc`][tbl-compact]) reaps the btree
   leaves first, then compacts the store
   ([`BTREEINDEX.md`](sm/BTREEINDEX.md#92-vacuum) §9.2). The reap
   writes the pages it sets all visible. When it came after the
   compaction, those pages stayed in the memtable, and a point
   read on a table with one btree index cost about 900 more.

**Measured again** with both, at `7a94e15f` and the change:

| Statement | Index kind | System | 0 | 1 | 4 | 16 |
| --- | --- | --- | --- | --- | --- | --- |
| point read | lsm | digres | 44,369 | 44,334 | 44,616 | 44,589 |
| | btree | digres | 44,366 | 44,287 | 44,591 | 44,593 |
| | btree | PostgreSQL | 41,195 | 41,232 | 41,442 | 41,542 |

A point read on digres costs 1.07 to 1.08 of PostgreSQL's. The
rounds of each cell agree to 2%.

**Not done:** a prefix bloom filter for each memtable. It would
cut the memtable's cost for a read that misses. But RocksDB
allocates it with each memtable, about 1.3 MB for each table.

**Tests:** `sm/sm3/test/test_tree.cc`, "a vacuum leaves the store
one sorted run". An isolation scenario cannot express it: it has
no concurrency. rel and dg cannot see a store's sorted runs.

[tbl-compact]: sm/sm3/src/table/table.cc#L4034

### 2.4 A `COPY` into a table with a unique B-tree Index is slow

**Closed 2026-11-07** by
[`sm/BTREELOAD_PLAN.md`](sm/BTREELOAD_PLAN.md): a load builds
its trees from the bottom up
([`sm/BTREEINDEX.md`](sm/BTREEINDEX.md#67-a-bulk-load-builds-the-tree-whole)
§6.7).

`bench/micro/sortload.sh` with `KIND=btree`: a `COPY` of 5 million
rows, in no key order, into an empty table:

```sql
CREATE TABLE t (id int8 PRIMARY KEY, email text, n int8);
CREATE UNIQUE INDEX t_email ON t USING btree (email);
CREATE INDEX t_n ON t USING btree (n);
```

| System | Instructions a row | Time, median of 3 |
| --- | --- | --- |
| digres, rows inserted | 494,733 | 825 s |
| digres, trees built | 20,819 | 12.0 s |
| PostgreSQL 18 | 43,534 | 59.4 s |

Inserted, digres was 11 times PostgreSQL's instructions. The
rounds agree to 1% in instructions. The inserted times spread
from 749 to 871 s, as builds ran on the box at the same time.
With LSM Indexes, the same load costs digres 27,195
instructions a row and 14 s.

**The cause.** A load into an empty table writes its rows to
sorted files ([`sm/BULKLOAD.md`](sm/BULKLOAD.md#5-file-mode) §5).
A unique tree stops this:

1. `tbl_load_open()` (`sm/sm3/src/table/table.cc`) sends a table
   with a unique tree to row-by-row inserts, as the tree's check
   reads rows, and a file's rows are in no store yet.
2. So each row goes through RocksDB's WAL and memtable, and the
   primary key is checked.
3. Each tree's entry latches its leaf and writes the whole 4 KB
   page: about 40 GB of page writes for the load, then flushed
   and compacted.

A non-unique tree alone keeps the files for the rows, but still
writes a page for each entry (`idx_load()` in
`sm/sm2/src/rel/index.cc`).

**What closed it.** The load sorts each tree's entries and
builds the tree from the bottom up, one write a page, into the
load's files. A unique tree's duplicate is found by the sort,
with no row read.

### 2.5 A commit that wrote only a temporary store syncs the WAL

**Closed 2026-12-20.** Found 2026-12-20 by counting the
server's `fdatasync` calls with an `LD_PRELOAD` shim. 200
inserts into a temporary table, each its own transaction, made
200 WAL syncs; now they make none.

**What the code did.** A write to a temporary store
allocates an xid, so the commit goes through the commit queue
as any writer's. The batch's leader calls `FlushWAL(true)`
(`lead_batch()` in `sm/sm1/src/xct.cc`). The temporary store's
rows are in the temporary instance, which writes no WAL and is
destroyed at the next attach. So the sync keeps nothing that a
crash would not lose anyway. PostgreSQL does not flush the WAL
for a transaction that wrote none.

**What closed it.** The session notes each write to a store
that is not temporary (`xct_write_options()` in
`sm/sm1/src/session.h`). A batch syncs only if one of its
transactions made such a write
([`XCTMGR.md`](sm/XCTMGR.md#81-what-makes-a-commit) §8.1). The
commit record is still written: a later sync covers it, the WAL
being one sequence. Tests in sm1's `test_temp.cc` and
`test_load.cc` count the syncs through `test_before_sync`.

### 2.6 A column store's file sets sync directories that need no sync

**Closed 2026-12-20.** Found 2026-12-20 with the same shim: 5
inserts of 200,000 rows into a column store table made 963
syncs, 556 of them directory fsyncs. Now they make 637, 230 of
them directory fsyncs: one for each new directory, and one for
each set.

**What the code did.**

1. When `make_file()` made a set's directory, it fsynced all four
   parents, up to the database's directory. Usually only the
   last level was new: 64 new directories cost 256 fsyncs.
2. `fileset_write()` fsynced the set's directory after each file.
   A row group of three files fsynced it three times. Only the
   set's put needs the names durable, as the key names them.
3. A temporary store's files and directories were synced too,
   though a crash discards them.

**What closed it.** The database keeps the directories known
durable in their parents (`db_t::fs_dirs`). A set's directory
syncs only the parents of those not known, from the top down
(`sync_new_dirs()` in `sm/sm1/src/fileset.cc`). The set's put
syncs its directory once. A temporary store syncs nothing. A
test in sm1's `test_fileset.cc` checks each directory synced,
through `test_on_dir_sync`.

### 2.7 The file set directory cache retains dropped stores

**Closed 2026-12-25 (was P3), reproduced on `9ce3f53d`.** A
database kept the directory cache entries of a dropped column
store until it closed. Each new store added 3 entries to
`db_t::fs_dirs`, which never shrank.
`fileset_drop_store()` now erases the store's entries with its
directory. It scans the whole cache once for each dropped
store. The test is in `sm1/test/test_fileset.cc`, "a dropped
store leaves nothing in the directory cache".

### 2.8 Row group updates and deletes scan every RG key per row

**Closed 2026-12-24 (was P2), found by inspection of
`12acd6db`; reproduced on `5bd8fad4`.** Every `UPDATE` or
`DELETE` of a row in a row group scanned all RG keys in the
table. Modifying `M` rows in a table of `R` row groups cost
`O(M * R)` RocksDB scans and allocations.

**Cause.** `mark_deleted()` calls `newest_place()`, which calls
[`col_newest_version()`][col-newest-ver]. After one point read
of the `_id` filter key confirms `ver` is still live,
`col_newest_version()` calls `col_meta_seen()`, which calls
`sm1::fileset_list()` and scans every RG key in the store.
[`newest_place()`][newest-place-discard] then discards the
decoded metadata whenever `ver == place.ver`.

**Fix.** [`col_newest_version()`][col-newest-ver] returns after
its one read of the filter key when `ver` is unchanged, and lists
no RG key: [`newest_place()`][newest-place-discard], its only
caller, reads the metadata only for a version that changed. A
write of a row by its place now costs one read to find its
version.

A version that changed, after a compaction since the snapshot,
still lists every RG key twice for the row. That is rare, and
left as it is: a point read (`sm1::fileset_get()`) would be a new
sm1 call for it alone.

**Tests.** `sm/sm3/test/test_colstore.cc`, "a write by place
lists no row group": 150 updates and 150 deletes by place in
three RGs, with a test hook (`col_meta_hook`) that counts the
lists. On the old code, 300 lists; now none. The cost shows
only as a count or a time: mvcc, rel and dg cannot count the
lists, so only sm3 tests it.

[col-newest-ver]: sm/sm3/src/colstore/colstore.cc#L1303
[newest-place-discard]: sm/sm3/src/table/table.cc#L2091

### 2.9 Sealer misses wide-row RGs on commit and retains retired entries

**Fixed 2027-01-01 (was P3), found by inspection of `12acd6db`.**
A commit that deleted rows from a wide-row RG never queued its
compaction, and the sealer's maps in memory grew until the
database closed.

**Cause.** `sealer_count_deletes()` compared the rows deleted
with a fifth of a full RG's rows (2,000), not of the RG's own. An
RG that its bytes closed can have tens of rows. And the sealer
kept its counts of a table after the table's drop, and its counts
of an RG's version after the version was gone.

**Fix.**

- A commit compares the version's dead rows with the version's
  rows, and queues the compaction at a fifth
  ([`COLSTORE.md`](sm/COLSTORE.md#115-when-the-jobs-run) §11.5).
  The dead rows are exact: the deletes entry has those of others,
  and X on the RG keeps them as they are. So the sealer keeps no
  count of deletes, and a restart loses none.
- The sealer keeps one entry for a table, in place of three maps.
  The commit of a drop takes it out (`sealer_forget()`). A count
  that comes later finds no table in the catalog, and makes none.

**Cost.** A transaction's first delete from a version reads the
version's rows: about 12,000 instructions, 11% of a transaction
that deletes one row. It is not read again for more rows.

**Tests.** Three cases in `sm/sm3/test/test_colstore.cc`: an RG of
50 wide rows, over commits, a savepoint and a new sealer; an RG of
one row; and dropped tables. `sm/rel/test/test_colstore_bytes.rel`
compacts an RG of 100 rows at its 20th delete. No isolation
scenario can express it, as sm1 knows no RG. digres has no setting
for an RG's bytes, and a test there would need 128 MB of rows.

### 2.10 Pruning reads filter keys before zonemaps, and plain fixed chunks prefix each value

**Closed 2026-12-25 (was P3), found by inspection of
`12acd6db`.** Two avoidable overheads for each RG were on the
scan and encode paths.

**Cause.**

1. [`may_hold()`][may-hold-order] read the filter key of an
   equality or `IN` from RocksDB before it tested the zonemap,
   which is in memory. An RG that the zonemap skips paid a read.
2. A plain chunk [wrote a 4-byte length][chunk-plain-fixed]
   before each value of a fixed type, and a dictionary before
   each of its values, and the reader checked each one. [The size
   estimate][dict-est] that chooses between them left those bytes
   out of plain, so it could choose plain where a dictionary was
   smaller.

**The fix.**

- `may_hold()` tests every bound against its zonemap first, then
  reads the filter of each equality or `IN`. It reads a filter
  only for a test the filter answers, as `cg_may_match` tests it:
  an equality is a bound whose two ends are equal and included.
- A fixed type's values take their bytes alone, in a plain body
  and in a dictionary. A null row's value is zeros, and the
  reader refuses one that is not. The reader copies the values to
  its array with one `memcpy`. The writer refuses a fixed value
  of another length, as the reader can no longer find one. The
  chunk format is 2; a reader refuses a chunk of format 1.
- The size estimate is the exact size of each body.

**Tests.** `test_chunk.cc`: for int4 and a 16-byte type, with and
without nulls, 100 rows of 2 to 100 distinct values take the
smaller body, of the size of its values' bytes alone. With the
old estimate put back, the encoding check fails. The badly made
chunks are of the new layout, and a null row that is not zeros
fails to open. The test of a debug chunk above
`TY_CHUNK_ITEM_MAX` builds its chunk, as the fixture of format 1
no longer opens. `test_colstore.cc`: an equality prunes an RG by
its zonemap and by its filter, alone and beside a range on
another column. No test can show that a filter is not read: no
counter of sm1's reads exists.

[may-hold-order]: sm/sm3/src/colstore/colstore.cc#L943
[chunk-plain-fixed]: ty/src/chunk.cc#L178
[dict-est]: ty/src/chunk.cc#L891

### 2.11 FX scans ignore `work_mem`

**Closed 2026-12-24 (was P2), found by inspection of `12acd6db`.**
FX grouping and joins did not honor `work_mem`.

**Cause.** [`open_run()`][fx-open-run] and
[`open_join_run()`][fx-open-join-run] left
`fx_plan.memory_limit` and `join_plan.memory_limit` at the
hardcoded 256 MiB default instead of reading `tcb->guc.work_mem`
(only the output `tuplestore` used `work_mem`). At the default
`work_mem` of 4 MB, fx could use 64 times that, and a join
aggregate 128 times: the join and the aggregate over it each had
256 MiB. In addition, [`interned_t`][fx-interned] kept every
distinct text key for the whole scan with no limit.

**The fix.**

- **The budget is `work_mem` times `hash_mem_multiplier`,** as
  for PostgreSQL's hash aggregate: 8 MB at the defaults, and 128
  kB at the least `work_mem` (issue 1.19). A join aggregate has
  one budget, and the join and the aggregate each take half. This
  costs speed at the defaults: a join or a group by of more than
  8 MB (4 MB for each of a join aggregate) now spills, and ran in
  memory before. The user chose it on 2026-12-24.
- **A hot key stays in memory.** With the smaller budget, a build
  side of about 100,000 rows of one key failed with `the build
  rows of one key outgrow the memory limit`, and PostgreSQL's hash
  join runs it. A round that is all the build rows of its level,
  one level or more down, holds a key that no split makes
  smaller. Its join now keeps the rows in memory, past the limit,
  and does not spill again. A join with no spill still fails with
  `FX_ERR_LIMIT`. The memory of a hot key is not bounded.
- **The text keys of a source have a limit.** The planner admits
  a text key of at most 100,000 distinct values by the statistics,
  so the keys take about 16 MB (35 MB for the longest keys of 64
  characters), unless the statistics are wrong. A source counts
  the bytes of its keys, and a value past 64 MiB (`INTERN_MEMORY`)
  fails the scan with `the text keys of a column store scan
  outgrow the memory limit`. The count is the value's bytes and 96
  bytes for its string and its place in the table. The keys are
  not spilled: with the planner's limit, it is not worth the
  work.

**Tests.** `test_join.cc`: a hot key of 3,000 rows under a limit
of 20,000, with a spill, gives its rows (the test expected
`FX_ERR_LIMIT` before). `fx_scan.sh`: a group by of 2.4 million
keys with `work_mem` of 2 GB makes no temporary file, though
`temp_file_limit` is 1 MB; before the change it spilled and the
limit stopped it. `fx_decimal.sh`: 100 keys, ANALYZE, then
700,000 distinct keys fail with the limit's error on fx; after
ANALYZE the statement leaves fx and runs.

[fx-open-run]: dg/src/backend/access/sm/fx_scan.c#L406
[fx-open-join-run]: dg/src/backend/access/sm/fx_scan.c#L600
[fx-interned]: dg/src/backend/access/sm/fx_scan.c#L95

### 2.12 FX pushes at most one bound per table and none for decimal quals

**Closed 2026-12-25 (was P3), found by inspection of
`12acd6db`.** An FX scan pruned row groups by the first integer
or date qual only, and by no decimal qual. A range such as
`d >= '2026-01-01' AND d < '2026-02-01'` pruned by one end.
`fx_scan.c` now gives every bound to `smstore_begin_vec_scan()`,
and `decimal_qual()` gives one. A join's table still has one
filter qual, so it has one bound. The test is step 7b of
`dg/test/fx_scan.sh`.

### 2.13 The temporary instance syncs its own files

**Closed 2026-12-26.** Found by counting the server's syncs
with an `LD_PRELOAD` shim: a session that used a temporary
table made 6 syncs under `base/pgsql_tmp/sm`.

**What the code did.** §2.5 and §2.6 stopped the syncs of
commits and of file sets. RocksDB still synced the instance's
`MANIFEST`, `OPTIONS` and directory at each create and drop of
a column family, and each table it flushed or compacted.

**What closed it.** `sm1::attach` opens the temporary instance
on a file system whose syncs do nothing
([`TEMPTABLE.md`](sm/TEMPTABLE.md#2-x) §2). A test in sm1's
`test_temp.cc` checks which instance is on it. No unit test
counts the syncs, as a test binary's `fsync` does nothing.

### 2.14 `nosync_fs_t` misses `SyncFile()`, so bulk-loading a temp table still syncs SST files

**Closed 2026-12-28 (was P3), found by inspection of
`6d330226`.** Bulk-loading into a temporary table (`COPY` into an
empty temp table) synced each ingested SST file on disk under
`base/pgsql_tmp/sm`.

**Cause.** [`nosync_fs_t`][nosync-fs] overrides only
`NewWritableFile()` and `NewDirectory()`. It inherits
`FileSystemWrapper::SyncFile()`, `ReopenWritableFile()`, and
`ReuseWritableFile()`, which forward directly to the default
POSIX file system without wrapping in `nosync_file_t`. On a bulk
load, [`ingest()`][sm1-ingest] calls `IngestExternalFile()` with
`move_files = true`, and RocksDB's
`ExternalSstFileIngestionJob` calls `fs_->SyncFile()` on every
linked SST file, triggering real `fsync`/`fdatasync` calls.

**The fix.** `nosync_fs_t` overrides `SyncFile()` to do
nothing, and wraps the files of `ReopenWritableFile()` and
`ReuseWritableFile()` in `nosync_file_t`
([`TEMPTABLE.md`](sm/TEMPTABLE.md) §2).

**Measured** on the release build: a `COPY` of 2,000,000 rows
into an empty temporary table took a median of 1,679 ms before
and 1,652 ms after, within noise on this machine. A disk that
syncs slowly gains more.

**Tests:** `sm/sm1/test/test_temp.cc`, "the temporary instance's
file system syncs no file by its name". An isolation scenario,
rel and dg cannot see a sync.

[nosync-fs]: sm/sm1/src/env.cc#L107
[sm1-ingest]: sm/sm1/src/load.cc#L338

### 2.15 A statement that reads nothing costs digres 7% more again

**Closed 2026-12-28 (was P2): explained, not fixed.** Found by
`bench/micro/idxopen.sh` on 2026-12-27. The `WHERE false` statement of
§2.2 costs digres 1.07 of PostgreSQL's. §2.2 was closed at 0.99
of it, on 2026-11-08. Of the 2,000 instructions added, about
1,400 are the machine's and about 600 the code's.

Instructions a statement, prepared, superuser, on the release
build, aarch64, a table of no secondary index:

| Build | 2026-11-08 | 2026-12-28 |
| --- | --- | --- |
| digres at `823d0e85` | 22,288 | 23,712 |
| digres at `6ce601d7` | | 24,286 |
| PostgreSQL | 22,405 | 22,785 |

**The machine's part.** The same commit, built again, costs
1,424 more today. glibc went from 2.39-0ubuntu8.12 to 8.14 on
2026-12-16, and gcc 13.3.0 had a patch update. Which of them
adds the cost is not known: the old glibc is gone. PostgreSQL's
own count rose 380, but its build also changed.

**The code's part.** `main` costs 574 more than `823d0e85` on
today's machine. By callgrind (§2.1's method), it is spread over
many small per-transaction hooks that features since 2026-11-08
added, each 20 to 30 instructions: the Column Store's counts and
file sets, the dropped stores, dg's lists of scans, cursors and
read batches, and libc mutexes. The transaction's clock is sm's
now, in place of PostgreSQL's, not in addition to it.

**Not done.** An early return in each of five hooks, when it has
nothing to do, saved 35 a statement (0.14%). It was not kept.
Callgrind charged 82 to `sm1::finish_drops()` with the early
return in place, so its names in these hooks are not reliable.

**How to repeat it.** Build the old commit in a worktree, as
`make -C dg release -j4`: its sm links the system RocksDB 8.9.
Count both builds on the same day, with the same client.

### 2.16 A commit's sync takes 1.3 ms, because the log file grows

**Fixed 2026-12-30 (was P1)**, partly on 2026-12-27. A digres
commit that waited on the disk was far slower than PostgreSQL's.
The cause was in how RocksDB's log uses the file, not in sm.

**Cause.** Each `fdatasync` of a growing file also commits the
ext4 journal. PostgreSQL overwrites log space that it already
has.

**The bar.** At 1 client, a PostgreSQL one-row insert takes
569 us. digres adds about 120 us to what RocksDB alone takes.
So parity needs RocksDB alone to take about 450 us or less.
Today it takes about 1,250 us.

[`bench/micro/rocksdb-insert.cc`](bench/micro/rocksdb-insert.cc) puts a
row, puts a commit record and syncs, with no sm. Median tps of
3 runs, syncs on, `WriteOptions.sync`:

| log file | 1 thread | 16 | 64 |
|--|--|--|--|
| growing, as now | 798 | 5,349 | 16,477 |
| `fallocate` to 64 MB | 2,467 | 13,369 | 32,295 |
| old log reused, not truncated | 2,757 | 14,863 | 39,686 |
| PostgreSQL, the whole insert | 1,758 | 14,225 | 48,515 |

- At 1 thread, both changes get RocksDB under the bar: 405 us
  and 363 us a transaction.
- At 16 and 64 threads, the program is not a bound for digres.
  It uses RocksDB's group commit, and digres has its own: digres
  as it is did 20,628 at 64 clients, above the 16,477 here.
- The PostgreSQL row is from another run on the same machine.

**In the server.** `fallocate` doubled tpcb-like tps at 1
client, gave 0% to 18% at 16, and nothing at 64
([`bench/results/20261226-sync.md`](bench/results/20261226-sync.md)).
Three `kill -9` runs lost no commit, with `fallocate` and with
reuse. Power loss was not tested.

**Done:** off WSL, sm reserves each new log with `fallocate()`
([`DBMGR.md`](sm/DBMGR.md#84-zero-filled-logs) §8.4). Release
builds, scale 100, median tps of 3 runs:

| load | clients | before | after |
|--|--|--|--|
| tpcb-like | 1 | 626 | 1,195 |
| tpcb-like | 16 | 4,237 | 5,000 |
| tpcb-like | 64 | 7,123 | 7,195 |
| one-row insert | 1 | 740 | 2,071 |
| one-row insert | 16 | 5,745 | 13,363 |
| one-row insert | 64 | 19,790 | 26,619 |

**Done 2026-12-30:** a large commit batch kept reaching new
blocks, so tpcb-like gained little at 64 clients. While commits
sync a log often, sm now zeroes the next one ahead, on a thread
([`DBMGR.md`](sm/DBMGR.md#84-zero-filled-logs) §8.4). A load syncs
seldom, and keeps reserved logs: its time and its writes are the
same. Release builds, scale 100, tps after the first log
([results](bench/results/20261230-log-zeros.md)):

| load | clients | before | after |
|--|--|--|--|
| tpcb-like | 1 | 609 | 797 |
| tpcb-like | 16 | 2,314 | 4,437 |
| tpcb-like | 64 | 4,202 | 6,681 |

**Left:** the first log after a database opens is reserved, so
its commits are as slow as before.

**Not taken:** RocksDB's reuse of old logs. It reuses only logs
that this process retired, so a restart loses the gain.

**Tests.** `sm/sm1/test/test_crash.cc`, "a reserved log that
commits sync often has the next one zeroed" and "a crash with a
zeroed log after a reserved one loses no commit". By hand: 3
`kill -9` under 64 clients lost no acknowledged row. Power loss
was not tested. The other layers cannot see a log.

**Not covered here.** With syncs off, a digres insert is still
at about half of PostgreSQL's tps, from CPU cost.

### 2.17 After `VACUUM`, a small hot table gets a sequential scan

**Fixed 2026-12-30 (was P2)**, the writes on 2026-12-28. digres
scanned `pgbench_branches` sequentially after `VACUUM`, and
tpcb-like lost 20% to 30% of its throughput.

**Reproduce.** Load `pgbench` at scale 100. Run `explain` of
the `UPDATE` of one branch, before and after
`vacuum pgbench_branches`:

```
update pgbench_branches set bbalance = bbalance + 1
  where bid = 7;
```

| when | plan | cost |
|--|--|--|
| before `VACUUM` | index scan on the primary key | 78.04 |
| after `VACUUM` | sequential scan | 1.93 |

`pg_class` says 0 pages and -1 rows both times, so the change
is in digres's own size estimate.

**Cost.** `pgbench` does this `VACUUM` at the start of a run,
unless it gets `-n`. Median tps of 3 runs of 20 s, each with
the `VACUUM`:

| clients | default | `enable_seqscan=off` |
|--|--|--|
| 1 | 989 | 1,212 |
| 16 | 4,001 | 4,941 |
| 64 | 4,949 | 7,067 |

**Why the scan is costly.** digres stores rows in an LSM tree.
A scan merges the memtables and SST files, and steps over old
versions and tombstones. `pgbench_branches` has 100 rows and an
update in every transaction, so dead entries grow fast. A
primary key lookup seeks to one row. The entries that the scan
reads were not counted.

**Cause, measured 2026-12-28.**

1. The estimate is the analyzed row count, scaled by the
   table's bytes now (`smstore_estimate_size()`).
2. `VACUUM` compacts the table and drops the dead versions. The
   estimate of all rows falls from cost 1,412 to 1.74. That
   estimate is right at that moment.
3. The planner then picks the sequential scan. It did the same
   just after the load.
4. A prepared statement keeps that plan. After 20 s of updates,
   the same session still scans sequentially, but a new plan
   uses the index. Nothing invalidates the plan, because the
   statistics do not change.
5. Dead versions make the scan slow again within seconds.

Time of `select * from pgbench_branches where bid = 7`:

| when | index scan | sequential scan |
|--|--|--|
| just after `VACUUM` | 0.017 ms | 0.032 ms |
| after 20 s of updates | 0.006 ms | 0.18 to 0.29 ms |

**Done:** an `UPDATE` or `DELETE` that pins every column of a
unique index of its table no longer scans it
([`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 512). Release builds,
`pgbench` with its `VACUUM`, median tps of 3 runs of 30 s:

| clients | before | after |
|--|--|--|
| 1 | 1,004 | 1,233 |
| 16 | 4,072 | 5,043 |
| 64 | 5,114 | 7,423 |

**Done 2026-12-30:** the same for every statement, a `SELECT` and
`SELECT ... FOR UPDATE` too
([`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 522). Release builds, a
table of 100 rows, 4 clients that read one row by its key, and 8
that update. The readers' plans were made just after `VACUUM`:

| read tps, after the updates start | before | after |
|--|--|--|
| `SELECT`, prepared | 16,700 | 152,000 |
| `SELECT`, simple protocol | 15,300 | 97,500 |
| `SELECT ... FOR UPDATE`, prepared | 10,300 | 24,000 |
| `SELECT ... FOR UPDATE`, simple protocol | 9,600 | 21,300 |

The index is also faster in a table with no dead version: 21 µs
against 24 µs with 1 row, and 21 µs against 38 µs with 100.

**Left:** a range, or a join to the table by its key, can still
scan it. The key is then not pinned by the statement alone. The
cost was not measured.

### 2.18 An fx aggregate is planned at cost 0 and 200 rows

**Fixed 2026-12-30 (was P2).** Found by the column store's design
review at `2976420f`, and confirmed on digres. The planner gave
each fx aggregate a cost of 0, and 200 rows if it had a
`GROUP BY`. A `GROUP BY` of 60,000 distinct values, just
analyzed, showed:

```
Limit  (cost=2.58..2.59 rows=3 width=12)
  ->  Sort  (cost=2.58..3.08 rows=200 width=12)
        ->  Custom Scan (FX colstore aggregate) on pf
            (cost=0.00..0.00 rows=200 width=12)
```

- A `Sort` or a `Limit` above it was planned for 200 rows. No
  join is above it: fx takes only a whole statement.
- With an `ORDER BY`, a table of 1 to 100 rows left fx, as a sort
  of 200 rows looked dearer than PostgreSQL's plan.
- fx's path won where a sort of the rows is faster.

**Cause.** `add_fx_path()` set the numbers itself, so that a
probe could compare the two paths.

**The fix.** The rows are the planner's own count of the groups.
The cost is made of the columns read, the CPU, the join and the
spill ([`fx/FX_DESIGN.md`](fx/FX_DESIGN.md#rows-and-cost) §9).

**Measured**, on a release build:

- 1,000,000 rows with 10, 10,000, 100,000 and 1,000,000 groups
  are planned at 10, 10,340, 96,633 and 1,000,000 rows.
- Of 1,008 plans (14 statements, 6 sizes, with and without
  `ANALYZE`, 6 settings), 55 went to fx and 3 left it.
- The 3 have `work_mem` at 64 kB, about as many groups as rows,
  and an `ORDER BY`. At 300,000 rows, PostgreSQL's plan took
  238 ms and 179 ms, and fx's 417 ms and 215 ms. At 10,000 rows
  the two were within 6%.

**Left.** The cost does not see the row groups that a bound
skips. The cost of a sequential scan does not see them either.

**Tests.** `dg/test/fx_scan.sh`, part 11. The planner is dg's, so
sm, rel and mvcc cannot express it.

### 2.19 A column store scan reads `_id` when nothing uses it

**Fixed 2026-12-30 (was P3).** Found by the design review at
`2976420f`. `rg_read_cgs()` read, checked and opened the `_id`
file of each row group, whatever columns the scan asked for.

**The fix.** `tbl_vec_batch_next()`, the batch scan that fx
reads, gives no `_id`. It needed the file for the row count
alone, which the RG key has too, so it does not read the file
now. Row scans, filters, deletes and compaction still read it.

**Measured** on a release build, 3,000,000 rows, median of 25
runs in ms, old and new builds in turn:

| Statement | before | after |
| --- | --: | --: |
| `count(b)` | 15.0 | 8.1 |
| `sum(a)` | 23.0 | 16.1 |
| `sum(a), min(b), max(id)` | 48.9 | 41.7 |
| `g, sum(a) ... GROUP BY g` | 52.3 | 45.3 |

**Left.** A row scan of PostgreSQL's executor still reads the
file, for a plain `SELECT` too. The file is about 7 ms of 243 ms
for 3,000,000 rows, so it was left as it is. An aggregate on fx no
longer reports an `_id` file that is damaged.

**Tests.** `sm/sm3/test/test_colstore.cc`, "a batch scan does not
read the _id files", and `dg/test/fx_scan.sh`, part 12. rel has
no batch scan, and sm1 has no column store.

### 2.20 A few deleted rows make a column store scan much slower

**Open (P3), measured by the design review on a release build a
few commits older than `2976420f`**, with other jobs running. `sum`
of one column of 1,000,000 rows:

| Rows deleted | ms |
| --- | --: |
| none | 7.2 |
| 1% | 12.0 |
| 6% | 24.5 |

**Cause, not verified.** The bitmap of dead rows is copied one bit
at a time, in `col_dead()` and in `fx_scan.c`. The share of the
time that this takes was not measured.

**What closes it.** Profile it first. Then pass the bitmap in
words, and skip a chunk with no dead row.

### 2.21 RocksDB keeps gigabytes of WAL after a bulk load

**Fixed 2026-12-30 (was P2).** After a bulk load, digres kept the
load's RocksDB log files. They stayed until a restart, and
`CHECKPOINT` did not remove them.

**Measured** on 2026-12-28, release build of `2976420f`:

| Load | State | Log files | SST files |
| --- | --- | --: | --: |
| 2 million rows | after the load | 354 MB | 135 MB |
| | after `CHECKPOINT` and 20 s | 354 MB | 135 MB |
| | after a restart | 67 MB | 143 MB |
| 10 million rows, 3 more indexes | after the load | 3.4 GB | 2.95 GB |

The 2 million rows were `(id int8 primary key, k1 int8,
filler text)`, inserted in 4 statements of 500,000. The larger
load is the `idx3` base of
[`bench/rowstore/`](bench/rowstore/README.md).

**Effects.**

- The data directory can be more than twice its settled size.
- The next start must replay the logs. The time was not
  measured.

**Cause, partly verified.**

- `CHECKPOINT` does nothing in digres
  (`dg/src/backend/tcop/utility.c`, `T_CheckPointStmt`). Read
  in the code.
- RocksDB keeps a log file while any column family has writes
  in it that are not flushed. A database has one family for
  each store, and a few more. The likely holder is a family
  with few writes, which never fills its 64 MB memtable. Not
  verified.
- sm does not set `max_total_wal_size`. RocksDB's limit is then
  4 times the sum of the write buffers of all families: 2.5 GB
  with 5 families, and more with more tables and indexes. Read
  in the database's `OPTIONS` file and RocksDB's documented
  default.

**The fix.**

- `db_options()` sets `max_total_wal_size` to 1 GB, PostgreSQL's
  `max_wal_size` ([`DBMGR.md`](sm/DBMGR.md#103-database-options)
  §10.3).
- `CHECKPOINT` flushes every column family of the session's
  database (`sm_checkpoint()`,
  [`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 523).

Release builds, 4 million rows with 3 more indexes, in 8
statements:

| | before | after |
| --- | --: | --: |
| load | 56.6 s, 57.1 s | 57.1 s, 54.4 s |
| logs kept after it | 889 MB | 206 MB |
| the same, after `CHECKPOINT` | 889 MB | 70 MB |
| restart after a kill | 11.7 s | 2.6 s |

One-row inserts at 64 clients are the same: 14,378 and 14,572 tps
before, 14,398 and 14,700 after.

**Tests.** `sm/sm1/test/test_stats.cc`, "sm1_checkpoint frees the
logs that an idle store holds"; `sm/sm1/test/test_db.cc`, "a
database's log has a limit, which its options can change";
`sm/rel/test/test_checkpoint.rel`; the `CHECKPOINT` check of
`dg/test/server.sh`. mvcc cannot express it.

### 2.22 Inserts at 64 clients are slower than PostgreSQL

**Fixed 2026-12-30 (was P2).** At 1 client digres inserted faster
than PostgreSQL 18. At 64 clients it was slower.

**Measured** on 2026-12-28, release build of `2976420f`, with
[`bench/rowstore/`](bench/rowstore/README.md).
One row a transaction, in a table of 10 million rows. Median tps
of 3 runs of 60 s
([results](bench/results/20261228-rowstore.md)).

| Indexes | Clients | digres | PostgreSQL | digres / PG |
| --- | --: | --: | --: | --: |
| primary key | 1 | 1853 | 1607 | 1.15 |
| primary key | 16 | 10085 | 8747 | 1.15 |
| primary key | 64 | 16105 | 18489 | 0.87 |
| and 3 more | 1 | 1527 | 858 | 1.78 |
| and 3 more | 16 | 6239 | 6738 | 0.93 |
| and 3 more | 64 | 12236 | 17486 | 0.70 |

digres's 3 more indexes are LSM indexes, and PostgreSQL's are
B-tree indexes. The machine has 4 processors, which `pgbench`
shares.

**Cause, partly known**
([profile](bench/results/20261229-insert64.md)). With 3 more
indexes, digres writes to RocksDB 4 times for one row, before
its commit. Each write goes through the write queue and takes
0.56 ms on the mean. The commit takes 2.7 ms, less than
PostgreSQL's 3.1 ms. The case with the primary key alone was not
profiled.

**Fixed for the 3 more indexes, 2026-12-29.** A row and its non-unique LSM
entries go in one RocksDB write
([`sm/INSERT_BATCH_PLAN.md`](sm/INSERT_BATCH_PLAN.md)). At 64
clients the insert went from 12,283 to 16,839 tps
([results](bench/results/20261229-insert-batch.md)). The case
with the primary key alone is unchanged, and still open.

**The primary key alone** ([profile](bench/results/20261229-insert64-pk.md)):
17,604 tps against 18,847 on 2026-12-29. The commit is not
slower than PostgreSQL's. The row's RocksDB write before it takes
0.46 ms. It is nearly all waiting for other threads of RocksDB's
write group ([split](bench/results/20261230-rowwrite.md)).
`allow_concurrent_memtable_write=false` cut the write to less
than half, but throughput rose by only 1%
([measured](bench/results/20261230-memtable-write.md)), so it was
not adopted then. It was adopted 2026-12-30, after `tpcb-like` at
64 clients rose by 24%
([measured](bench/results/20261230-tpcb-memtable.md),
[`sm/DBMGR.md`](sm/DBMGR.md#103-database-options) §10.3).

**The log's unwritten blocks are the cost, found 2026-12-30.** Off
WSL a new log is reserved, not written (§2.16), so a large commit
batch keeps reaching new blocks, and its sync commits the ext4
journal. With the log zero-filled ahead, as on WSL, the same build
gave, for the primary key alone, on an empty table, in 2 runs of
each:

| Clients | reserved | zero-filled |
| --: | --: | --: |
| 1 | 917, 1,019 | 996, 1,012 |
| 16 | 5,542, 5,904 | 7,394, 7,577 |
| 64 | 14,378, 14,572 | 23,740, 23,104 |

The price is 64 MB more to write for each log. A load of 2
million rows with 3 more indexes wrote 1,700 MB, not 1,059, and
took 27.2 s, not 25.0 s, in one run of each.

**Fixed for the primary key alone, 2026-12-30.** The next log is
zeroed only while commits sync the present one often (§2.16), so
a load writes no more than before. In a table that starts empty,
after the first log, digres does 24,177 tps at 64 clients, 14,166
before. PostgreSQL 18.6 does 18,294
([results](bench/results/20261230-log-zeros.md)). The table of 10
million rows above was not measured again.

### 2.23 A range of 100 rows by a secondary index is slow

**Won't fix (was P2), decided 2026-12-30.** One setting made the
query 3 to 6% faster. The rest of the gap is the cost of a row in
RocksDB, and a patch of RocksDB is not worth its upkeep for about
10%. The same goal was dropped on 2026-12-20
([`sm/NEXT.md`](sm/NEXT.md)).

digres reads 100 rows by a range of a secondary index at 0.44 to
0.66 times PostgreSQL's rate.

```
select count(*), sum(n), sum(length(filler)) from t
where k1 between $1 and $1 + 99;
```

**Measured** with the same suite and build as the inserts above.
The values of `k1` are spread over the table, so each row is in
a place of its own.

| Clients | digres tps | PostgreSQL tps | digres / PG |
| --: | --: | --: | --: |
| 1 | 3407 | 7826 | 0.44 |
| 16 | 12817 | 21704 | 0.59 |
| 64 | 12833 | 19454 | 0.66 |

A read of one row by `k1` is slow too: 25,727 tps at 1 client,
against 43,666 for PostgreSQL, and 36,600 for digres by the
primary key.

**Cause** ([profile](bench/results/20261230-range.md)). Each
row costs digres 2.4 µs and PostgreSQL 0.9 µs. 54% of a query's
CPU is RocksDB's `MultiGet` of the rows: the block index, the
block cache and the data block, once for each row. All of it is
in the cache. The rows are already read in batches of 8.

**Not the cause.** digres has no bitmap scan for a row store
table, but PostgreSQL without its bitmap scan is faster still.

**Measured 2026-12-30**
([figures](bench/results/20261230-multiget.md)). `MultiGet` alone
was timed with other settings, and the query with the best ones.

- **Done:** an index block has a restart point every 4 entries
  (`store_index_restart_interval`). The query is 3 to 6% faster.
  Only files written since have it. Test:
  `sm/sm1/test/test_stats.cc`. No result changes, so no other
  layer can show it.
- **No setting closes the gap.** The best of them all make the
  query 11% faster at 1 client. Most of a row's 2.2 µs is the
  wait for memory.
- **A batch shares little:** RocksDB splits it by file, and 8
  scattered rows are in about 8 files. Batches of 32 are slower.
- **digres's own code is not the cause:** sm and the scan take
  0.23 µs a row.

**Not done, each with a cost:**

- a patch of RocksDB that prefetches a batch's rows. It needs
  larger files, which cost each compaction more;
- a block cache with a table of a fixed size. It holds less if
  the blocks are smaller than its estimate;
- no bloom filter on the last level. A look-up of a missing key,
  as an insert's check for a duplicate, then reads a block.

### 2.24 An insert allocates a `std::vector<bool>` for each row

**Fixed 2026-12-30 (was P3), found by a review of `sm/` at
`40acb604`.** `insert_row()`
([`table.cc`](sm/sm3/src/table/table.cc)) made a
`std::vector<bool>` for every row it inserted, with a flag for
each index. The flag says whether the entry goes in the row's own
write. `CLAUDE.md` does not allow the type.

**Fix.** `entry_with_row()` works out the flag from the index
each time, so there is no vector. The callback that makes the
entries now holds two references, not three, and a
`std::function` holds two with no allocation of its own.

`tbl_insert()` in one session, 1,000 rows of three `int4` a
transaction, release build. The time is the mean of the best of
three runs:

| Secondary indexes | Allocations before | After | Time before | After |
| --- | --- | --- | --- | --- |
| 0 | 8 | 7 | 2.93 µs | 2.92 µs |
| 1 | 20 | 18 | 7.46 µs | 7.31 µs |
| 2 | 30 | 28 | 8.61 µs | 8.45 µs |
| 4 | 48 | 46 | 10.35 µs | 9.90 µs |

`test_key.cc`, `test_cg.cc` and `test_index.cc` of sm2 do not use
the type now either. `ty` and `fx` followed (issues 1.66 and
1.78).

**Tests.** The rows and entries do not change. The tests of sm3
and dg insert with each kind of index.

### 2.25 Compaction lists every row group twice for one target

**Closed (2026-12-31).** `sm1::fileset_get()` reads one file set
by its key. `rg_plan()` and `col_meta_seen()` use it, so a
compaction job no longer lists the row groups to find its own.
A write by place after a version change also reads by key: it
tries the four versions in ascending order.

**Tests.** `a file set is read by its name` in `sm1` checks the
views and counts the keys a read steps over, with 400 unrelated
sets. `RG compaction of a retired version finds none` in `sm3`
covers a version retired behind a snapshot.

### 2.26 A selective scan copies all row group metadata before pruning

**Closed (2026-12-31). Found by inspection at `815e29cc`.**
`col_scan_open()` copied the RG key of every visible row group
before the first row, and the scan held them to its end.

**Measured** on the release build, on copies of one RG key, so
with little else in the store. An RG has 10,000 rows. The
query has one bound; the first row is in the first RG, or in
none. The new "held" is after the first row, and counts the
column it reads, about 120 kB:

| Columns | RGs | Held, kB | First row, ms | No row, ms |
| ---: | ---: | ---: | ---: | ---: |
| 5 | 1,000 | 422 → 143 | 0.19 → 0.06 | 0.35 → 0.37 |
| 5 | 10,000 | 4,517 → 143 | 1.9 → 0.10 | 4.0 → 3.8 |
| 30 | 10,000 | 17,492 → 237 | 3.4 → 0.14 | 10.2 → 9.0 |
| 100 | 10,000 | 53,742 → 401 | 5.4 → 0.15 | 24.4 → 21.7 |

**Fix.** A scan reads the RG keys in batches of at most 64
keys, or about 256 kB, as it needs them (`sm1::fileset_open()`
and `fileset_next()`). Each batch reads at the view of the
scan's open: its snapshot, and the transaction's own writes
before it. A batch goes on after the last key of the one
before it. No RocksDB iterator is held between batches. Batches
are about as fast as the whole list, so an iterator held open
has nothing to gain.

**Not changed.** A lookup by `_id`, `ANALYZE`, and the counts
of a table's size still read the whole list, and hold it for
their call. Most of the time of a scan that prunes a wide table goes to
`rg_meta_decode()`, which steps over the columns that the scan
does not read.

**Tests.** `sm/sm1/test/test_fileset.cc`: every size of batch,
one that ends between two versions, the bound on bytes, and
writes after the open. `sm/sm3/test/test_colstore.cc`: a scan
of 150 row groups holds 64, and reads each row once while its
own transaction and another load and compact.
`dg/test/columnar_list.sql`: a cursor with writes after it.
The old code fails the sm3 test. rel's `scan` reads a table in
one call, and mvcc has no column store.

### 2.27 A join with an empty build side reads the whole probe side

**Fixed 2026-12-31.** An inner, a right and a semi join with no
build row kept now end after the build. In digres, on the debug
build, a join of 2,000,000 rows and an empty table takes 0.15 ms.
Test: "join: a build side that keeps no row" in `test_join.cc`.
No digres test can see that the probe side is not read.
`fx_scan.sh` covers the result of an empty join.

**Found 2026-12-31 by a review of `fx/` at `aa62cf48`,
reproduced in SQL.** On the debug build, a `count(*)` of a join
of 2,000,000 rows and an empty table takes 56 ms by fx, which
reads every batch. PostgreSQL's hash join over the row store
takes 0.13 ms, and never starts the probe side. The time grows
with the probe table. The same happens if no build row passes its
qual.

**What closes it.** In `join_next()`
([`fx_join.cc`](fx/src/fx_join.cc)), end an inner, a right and a
semi join after the build if no build row was kept, in memory or
in a file.

### 2.28 A filter in fx copies every row, also where none passes

**Fixed 2027-01-01 (was P3).** `gather_rows()` in
[`fx_exec.cc`](fx/src/fx_exec.cc) copied each column of a batch,
and then squeezed it. It now counts the rows that pass, and does
the first of these that fits:

1. No row passes: it copies nothing.
2. Every row passes: it gives the source's vectors, with no copy.
3. At most one row in 16 passes: it lists those rows once, and
   copies only them.
4. Else it copies and squeezes, as before.

The squeeze looks at each block of 16 rows, so the list is used
up to one row in 16. Issue 2.46 measured that limit, and
removed it.

**Measured before the fix**, 2026-12-31 at `aa62cf48`. For 50
million rows of ten `int8` columns, a filter with all columns out
took 0.19 to 0.22 s, whether 0 or 10,000 rows of a batch passed.
The filter alone took 0.05 s. digres runs such a plan on each
side of a join that has a qual. The speed after the fix is not
measured.

**What stays.** A dictionary column is made flat before the
filter runs, for every row of the batch.

Tests: "fx: any share of the rows passes" in `test_fx.cc`, and
two joins in `fx_scan.sh`. mvcc and `rel` do not reach fx.

### 2.29 A semi or an anti join keeps every copy of a hot key

**Fixed 2027-01-01 (was P3), found 2026-12-31 by a review of
`fx/` at `aa62cf48`, reproduced with a program.** digres gives fx
no semi join yet. A partition of one key does not split, so its
rows stayed in memory past the limit. An inner join needs all the
rows. A semi or an anti join needs one for each key.

**Fix.** In the join of a hot key, a semi and an anti join keep
the first row of each key only (`build_all()` in
[`fx_join.cc`](fx/src/fx_join.cc)). They compare the keys, as two
keys can share a partition.

20 million build rows of one key, a limit of 4 MB, optimized
build:

| Join | Memory before | Memory after | Time before | Time after |
|---|--:|--:|--:|--:|
| semi | 1,174 MB | 5 MB | 1.80 s | 1.49 s |
| anti | 1,175 MB | 6 MB | 1.77 s | 1.49 s |
| inner | 1,174 MB | 1,174 MB | 2.03 s | 2.03 s |

A join of 20 million probe rows with 2 million build rows of
different keys takes the same time as before, in memory and with
files.

**What stays.** The rows of a hot key of an inner join go to
files twice before the join knows that the key is hot. Issue 2.44
ended that for a semi and an anti join.

**Tests.** `test_nomem.cc` in fx checks the bytes that a semi and
an anti join take, with an inner join as the control.
`test_join.cc` puts 60 keys in the partition of a hot key. dg
cannot test it until it gives semi joins to fx.

### 2.30 A column chunk is slow to build

**Open (P3), measured 2026-12-31 at `aa62cf48`,** on the
optimized library, 10,000 values a chunk.
[`COLSTORE_REVIEW.md`](sm/COLSTORE_REVIEW.md) has the first
figure for a distinct `int4`.

| Values | Build, ns a value |
|---|--:|
| `int4`, 100 distinct | 178 |
| `int4`, all distinct | 562 |
| `int8`, ascending | 329 |
| `int8`, all distinct | 554 |
| Text of 10 bytes | 628 |
| Text of 40 bytes | 1,047 |

`ty_chunk_build()` in [`chunk.cc`](ty/src/chunk.cc) makes three
`std::string`s for each value, and sorts the keys and the datums.
`pack()` writes one bit at a time.

**What closes it.** Give a type of 2, 4 or 8 bytes a path that
sorts an array of `uint64_t`. Write `pack()` a word at a time.
The bytes of the file stay the same.

**Follow-up from TY_REPORT.md.** Measure when
to stop building a dictionary that cannot save space. Compare
the output bytes with the current writer on random inputs.

### 2.31 A commit that changes a privilege copies every entry

**Fixed 2027-01-01 (was P3).** A commit that changed an entry of
aa copied the entries of every object of every database. It did
so for each `CREATE TABLE` too, as a new table has an owner. It
copied them twice if it took a privilege away. The copy ran under
the commit order, so other commits of entries waited for it.

**Fix.** The snapshot of the entries is now in pages of 256
neighboring oids of a database
([`aa_objects.cc`](aa/src/aa_objects.cc)). A commit copies the
pages it changes and the list of pages, and shares the others
with the snapshot before. The review proposed one map for each
database. That does not help a database that has most of the
objects.

**Memory**, for 200,000 entries of one database, by heap use:

| | Before | After |
|---|--:|--:|
| The entries | 24.8 MB | 13.9 MB |
| One commit adds | 24.8 MB | 0.1 MB |

The oids are 4 apart in the table. If they are 50 apart, a commit
adds 1.3 MB, as the list of pages is longer.

**Speed before the fix**, 2026-12-31 at `aa62cf48`. With 200,000
objects in `pg_global`, one commit with a new entry took 20 ms,
against 0.4 ms with none. The speed after the fix is not
measured.

Tests: four in `test_objects.cc`: the pages against a plain map,
what a commit shares, a dropped database of many pages, and
readers while pages are replaced. SQL gives the same answers as
before, so dg has no new test. sm and mvcc do not reach aa.

### 2.32 Clear obsolete `prev` links during compaction

**Fixed 2027-01-02, for a `prev` in CURR.** Whether `prev` moves
to a separate record is still open
([the plan](MIN_OLD_WTS_PLAN.md)). A move would replace this.

`filter_chained()` in [`gc.cc`](sm/sm1/src/gc.cc) stamped a
settled CURR, but left its `prev`. Even after OLD was gone, a
read queued the key. The reaper then missed in OLD, and wrote the
entire current row again.

**Fix.** When the filter keeps a committed row at or below the
watermark, it sets `prev` to 0 ([`GC.md`](sm/GC.md) §4.2). A row
that has its stamp already loses its `prev` too. Every snapshot
sees such a row, so none follows the link. The link stays for an
older snapshot, a running writer and a repair.

**Counts.** 100,000 rows of 200 bytes, 1,000,000 operations, 80%
reads and 20% updates, one session, a row pass each 50,000
operations. Means of three runs, in a debug build of sm1 alone,
with small RocksDB buffers. "Hot" sends 90% of the operations to
10% of the rows. Written bytes are flushes and compactions.

| access | | before | after |
| --- | --- | --: | --: |
| uniform | rows the reaper wrote | 139,206 | 60,392 |
| uniform | MB written | 329.1 | 290.3 |
| uniform | MB in OLD, mean | 2.33 | 2.52 |
| hot | rows the reaper wrote | 110,507 | 95,387 |
| hot | MB written | 201.7 | 192.1 |
| hot | MB in OLD, mean | 0.58 | 0.63 |

- **The cost is more OLD data.** A compaction can cut a link
  before OLD's own compaction. The reaper does not find such an
  entry, so it waits for the filter.
- **Without the reaper**, the written bytes do not change.
- **Not measured:** the CPU time of a read, and the device bytes
  of digres itself.

Three cases in [`test_chain.cc`](sm/sm1/test/test_chain.cc) check
that the link goes, that it stays while something needs it, and
that compactions run safely beside writers, aborts, a snapshot
and the reaper. The `mvcc` driver has no verb that compacts, and
`rel` and dg cannot see a link.

### 2.33 sm3 collects all keys before dropping an LSM index

**Fixed 2027-01-01.** Found by SM_REPORT.md at
`485813cb`. `drop_index()` in `sm/sm3/src/ddl/ddl.cc` copied each
key of an LSM index into a vector, then erased each key.

**Worse than filed.** Each erase went on the undo list of a
savepoint. A `DROP INDEX` of 400,000 entries of about 200 bytes
passed `savepoint_undo_bytes`. So a `ROLLBACK TO` a savepoint
before it failed, and the transaction could only be aborted.

**Fix.** The drop takes the index out of the table's definition.
Once it has committed, the new call `sm1::keys_drop()` removes
the entries with one range delete, as the pages of a B-tree
index go. The drop's X on the table keeps every user of the index
out until then, and a relid is never given again.

**Measured** on the debug build, for one `DROP INDEX`:

| Keys | Way | RocksDB writes | Peak memory |
| --- | --- | --: | --: |
| 400,000 of 15 bytes | before | 400,004 | 43 MB |
| | batches of 1,000 | 400,001 | 26 MB |
| | fixed | 5 | under 0.1 MB |
| 200,000 of 200 bytes | before | 200,004 | 77 MB |
| | batches of 1,000 | 200,001 | 24 MB |
| | fixed | 5 | under 0.1 MB |

Most of what the batches use is RocksDB's memtable, which has a
limit. They still write once for each key, and still fill the
undo list, so they were not built.

**Disk**, for a table of 300,000 rows with an index on 96 bytes
of text, as the size of the sorted files:

| | before | fixed |
| --- | --: | --: |
| with the index | 54.7 MB | 54.7 MB |
| after `DROP INDEX` | 89.5 MB | 54.7 MB |
| 3 s after a `VACUUM` | 86.5 MB | 16.3 MB |

**What is left.** The range delete is not synced. A crash after
the commit, before the sync of a later commit, can leave the
entries on disk until the table's store goes, by a `DROP`, a
`TRUNCATE` or a rewrite. No answer changes. A B-tree index's
pages have the same limit. No time was measured.

### 2.34 sm3 holds the catalog mutex across a DDL commit

**Fixed 2027-01-01 (was open for profiling)**, filed from
SM_REPORT.md at `485813cb`. `commit_txn()` in
[`session.cc`](sm/sm3/src/catalog/session.cc) held the exclusive
catalog lock while sm1 committed. So each lookup in the catalog
waited for the disk.

**Fix.** The commit gives sm1 the mutex and a function that
publishes the DDL. The leader of the commit's batch takes the
mutex after the sync, makes the batch visible, and publishes
([`sm/CATALOG.md`](sm/CATALOG.md#52-commit) §5.2). The table-oid
locks go after that, as before. DDL commits can now share a sync.

Two threads open a table while a third session commits DDL on
other objects, optimized build:

| The third session | Opens a second, before | After | p99 before | After |
|---|--:|--:|--:|--:|
| Creates namespaces | 30 K | 781 K | 556 µs | 0.5 µs |
| Analyzes a table | 308 K | 497 K | 0.6 µs | 0.6 µs |

With `ANALYZE`, the p99.9 was 501 µs, and is 7 µs. Commits with no
DDL take the same time as before.

**Rejected.** A publish on the session's own thread, just before
its locks go: the commit is visible before that
([`sm/XCTMGR.md`](sm/XCTMGR.md#134-commit) §13.4).

**Tests.** `test_groupsync.cc` in sm1 checks that the mutex is
free at the sync, that a commit is not visible before it has the
mutex, that a batch publishes in order, and that a failed commit
publishes nothing. `test_publish.cc` in sm3 holds a DDL commit at
the disk while another session opens a table. It also checks that
DDL found in the store is in memory. The mvcc scenarios, `rel`
and dg cannot hold a commit at the disk.

### 2.35 sm1 serializes lease writes across sequences

**Fixed 2027-01-01 (was open for profiling)**, filed from
SM_REPORT.md at `485813cb`. `db_next_seq()` held
`seq_mu` while it persisted a new lease, a synced write. Draws on
every other sequence waited for the same mutex.

**Fix.** A renewal marks its sequence and lets `seq_mu` go for
the write. Only the other draws on that sequence and its drop
wait, on `seq_cv`
([`sm/SEQUENCE.md`](sm/SEQUENCE.md#22-the-position) §2.2). A draw
with no renewal takes one mutex, as before. An interrupt can end
a draw's wait; it could not before.

Draws a second, each thread on its own sequence, optimized build,
the range of two runs on 4 cores:

| `ts_lease` | Threads | Before | After |
|--:|--:|--:|--:|
| 1,000,000 (the default) | 1 | 1.24-1.26 M | 1.23-1.26 M |
| 1,000,000 | 4 | 2.20-2.27 M | 2.15-2.21 M |
| 1,000 | 4 | 1.00-1.06 M | 1.66-1.74 M |
| 10 | 4 | 23-25 K | 42-43 K |

With a lease of 10, the longest draw of 4 threads was 35 to 38 ms
before, and 3 to 4 ms after. At the default lease, a renewal is
rare, and the gain is within the noise.

**Tests.** `test_seq.cc` in sm1 holds a lease write back. It
checks that other sequences go on, that a second draw on the same
sequence waits, that an interrupt ends that wait, and that a drop
waits and leaves no lease. It also kills a process in which four
sequences renew at once: a restart repeats no value. The mvcc
scenarios, `rel` and dg cannot hold a lease write back.

### 2.36 sm1 holds the store map lock during a column family drop

**Fixed 2027-01-01.** SM_REPORT.md, `485813cb`.

`db_drop_store_cf()` in [`db.cc`](sm/sm1/src/db.cc) held
`store_mu` while RocksDB dropped the column family, which writes
and syncs the manifest. A test that stalls a drop shows the cost:
a session that reads another store and makes a new one waited
until the drop ended. So did each session's first lookup of a
store, and its next lookup after any store was made or dropped.
No time was measured.

**Fix.** The store leaves the map first, under `store_mu`. Then
RocksDB drops the column family with no lock held
([`DBMGR.md`](sm/DBMGR.md) §7.6). Making a store already worked
so.

- **The order matters.** A store in the map always has its
  column family. In the other order, a sweep could find a store
  that RocksDB had dropped.
- **Cached handles are safe.** Each copy of a handle keeps it
  good, and the last copy destroys it, as before.
- **Two threads can drop one store.** The second finds no store.
  `finish_drops` still returns only after the files are gone.

Three cases in [`test_gc.cc`](sm/sm1/test/test_gc.cc) stall a
drop while others work, stall the GC's drop under
`finish_drops`, and fail a drop.

### 2.37 sm1 wakes all waiting writers on one transaction's end

**Fixed 2027-01-01.** SM_REPORT.md, `485813cb`.

One condition variable served every writer that waits for a
transaction. Three writers waited for two transactions. A third
transaction, whose keys no one waited for, then ended 20 times
in each way. The sleeps that ended, and that granted nothing:

| 20 of | Before | Now |
| --- | --: | --: |
| commits | 60 | 0 |
| aborts | 60 | 0 |
| rollbacks to a savepoint | 60 | 0 |

These are counts. No time was measured.

**Fix.** Each session sleeps on its own condition variable, and
`xact_waiters` lists the sessions by the transaction they wait
for ([`LOCKMGR.md`](sm/LOCKMGR.md) §3.6). `lock_wake()` wakes
those of its transaction. A batch of commits wakes those of each
of its transactions, and a doom wakes its victim. With no waiter,
the end of a transaction takes the same mutex as before, and
looks in an empty map.

**What stays.** All the writers that wait for one transaction
wake when it ends, as they can wait for different rows of it. A
release of an explicit lock still wakes every waiter in its
partition, one of 16.

Three cases in [`test_lock.cc`](sm/sm1/test/test_lock.cc) count
the sleeps, commit two transactions in one batch, and doom a
victim that waits for a transaction.

### 2.38 sm3 starts a transaction for each old row group version

**Fixed 2027-01-01.** SM_REPORT.md, `485813cb`.

The sealer tried each old version in a transaction of its own,
once a second. Measured on a release build, 1,000 versions:

| State | One each, before | Up to 64 together, now |
| --- | --: | --: |
| a snapshot still sees them, each pass | 1.9 ms | not measured |
| the snapshot ended, to clean them up | 445 ms | 32 ms |

- **While the snapshot is open, the cost was small**: 1.9 us a
  version each second. A pass writes nothing.
- **After it ends, each commit waited for a sync of the log.**
  The sealer did no other job meanwhile.

**Fix.** `cleanup_rgs()` in
[`sealer.cc`](sm/sm3/src/colstore/sealer.cc) cleans up to 64
versions of one table in a transaction
([`COLSTORE.md`](sm/COLSTORE.md) §11.4). If it fails, each
version is tried alone, so one that fails does not keep the
others.

**Test.** `sm/sm3/test/test_colstore.cc`: 200 versions of two
tables stay while a snapshot sees them, and then go in few
commits.

### 2.39 sm3 scans unused columns and repeats metadata searches

**Fixed 2027-01-01 for the rows; the searches stay.**
SM_REPORT.md, `485813cb`.

**Rows.** `rg_read_next()` visited every column of the table for
each row, 1 ns for each column not read. Now it visits only the
columns that the row group gives (`present` in `rg_read_t`).
Measured on a release build, `int4` columns, ns a row:

| Columns read, of the table's | Before | Now |
| --- | --: | --: |
| 1 of 4 | 27 | 22 |
| 4 of 4 | 38 | 34 |
| 1 of 20 | 43 | 22 |
| 1 of 100 | 123 | 22 |
| 20 of 100 | 198 | 111 |
| 100 of 100 | 563 | 517 |

In digres, a scan of one column of 100 that fx does not take went
from 96 ms to 45 ms for 500,000 rows. A scan by batches did not
have this cost.

**Searches.** They stay as they are. A scan that prunes 1,000 row
groups takes, for each:

| Columns | 1 bound | 4 bounds | 20 bounds |
| --- | --: | --: | --: |
| 4 | 0.37 us | 0.46 us | |
| 20 | 0.83 us | 0.95 us | 1.5 us |
| 100 | 4.8 us | 4.8 us | 7.0 us |

The searches are at most the 2.2 us between 1 and 20 bounds. A
row group read costs hundreds of microseconds.

**Test.** `sm/sm3/test/test_colstore.cc`: each choice of four
columns, two of them added after the first row group, with nulls
and a deleted row.

### 2.40 sm3 looks through whole catalog maps for single entries

**Fixed 2027-01-01 (was open for profiling)**, filed from
SM_REPORT.md at `485813cb`. A lookup of one
namespace copied the map of all of them. `cat_get_fkey()` and
`cat_get_table_by_store()` read every table's definition. digres
looks a schema up for each qualified name, and once for each row
of `pg_namespace`, which cost the square of the schemas.

**Fix.** The catalog keeps three more maps in memory: a
namespace's oid by its name, and a table by a foreign key and by
its store. The load fills them, and each publish keeps them
([`sm/CATALOG.md`](sm/CATALOG.md#42-the-shared-catalog) §4.2). A
transaction's own changes still come first.

The time of one lookup, optimized build:

| Lookup | Entries | Before | After |
|---|--:|--:|--:|
| A namespace by name | 2 | 107 ns | 24 ns |
| A namespace by name | 1,000 | 79 µs | 51 ns |
| A namespace by oid | 1,000 | 76 µs | 21 ns |
| A foreign key by oid | 1,000 tables | 22 µs | 73 ns |
| A table by its store | 1,000 tables | 2.0 µs | 33 ns |
| All namespaces, each with its oid | 1,000 | 79 ms | 0.3 ms |
| All namespaces, each with its oid | 10,000 | 9.1 s | 3.5 ms |

The cost of the maps is one entry for each namespace, foreign key
and table. A publish changes only the entries of what it
publishes.

**Tests.** `test_lookup.cc` in sm3 compares the lookups with a
model. It makes and drops namespaces at random, with savepoints,
rollbacks, aborts and reloads. It also changes a table that has a
foreign key. The results of the calls are as before, so the
suites of `rel` and dg need no new case. mvcc has no catalog.

### 2.41 sm1 tracks repeated reads of the same key range

**Fixed 2027-01-01.** Found by SM_REPORT.md at
`485813cb`. A SERIALIZABLE transaction kept an entry for each
range it read, though it read the same one before. A concurrent
SERIALIZABLE write looks at every range of its store, with the
tracker's lock held.

**Fix.** A range that begins where one read before does is merged
into it (`sm/XCTMGR.md` §7.2). The merged range covers what the
two did and no key more, so it adds no serialization failure. The
table that finds the range takes at most 384 kB a transaction.

**Measured** on the optimized build, Neoverse-V2. At sm1's API, a
transaction reads ranges 50,000 times, and another then writes:

| Distinct ranges | Entries | ns a read | ns a write |
| --- | --: | --: | --: |
| 1 | 50,000 to 1 | 180 to 147 | 202,000 to 109 |
| 100 | 50,000 to 100 | 180 to 154 | 203,000 to 480 |
| 5,000 | 50,000 to 5,000 | 180 to 168 | 203,000 to 19,000 |
| 50,000 | 50,000 | 180 to 209 | no change |

In SQL, a nested loop probes a btree index 50,000 times, with 50
distinct ranges. An insert of 2,000 rows by another transaction
then takes 21 ms, and took 1,040 ms.

**Cost.** Where each of the 50,000 ranges is distinct, the nested
loop is 5% slower: 108 ms to 114 ms. Only SERIALIZABLE pays it.

**Not changed.** A write still looks at each distinct range of
its store. Ranges that overlap but begin at different places stay
apart.

**Tests.** `sm/sm1/test/test_ssi.cc`: a range read again is kept
once; random ranges are compared with a list of every read; more
ranges than the table holds. The scenario `c40` checks that a
merged range still fails a write skew. dg has no new test, as SQL
cannot show the number of entries.

### 2.42 sm1 scans the buffer pool to drop pages

**Fixed 2027-01-01 where there is no page; the scan stays for
`DROP INDEX` and a bulk load.** Found by
SM_REPORT.md at `485813cb`. `page_drop()`
([`page.cc`](sm/sm1/src/page.cc)) deletes the pages under a
prefix, and then `bufpool_t::purge()` looks at every frame of the
pool, 64 bytes each.

**Measured** in digres, with a count of the pages that each call
found. Only btree indexes call it:

| Statement | Calls | Pages found |
| --- | --: | --: |
| `CREATE INDEX` | 1 | 0 |
| `TRUNCATE`, or a column's type changed | 1 | 0 |
| Each commit, a `SELECT`'s too, in a session with an `ON COMMIT DELETE ROWS` temporary table | 1 | 0 |
| `INSERT` of 20,000 rows into an empty table, a bulk load | 1 | 1 |
| `DROP INDEX`, 20,000 rows | 1 | 715 |
| `REINDEX`, `DROP TABLE` | 0 | |

Making a tree first drops what an older tree left under its id.
Here none had left any. Each such call also wrote a range
tombstone.

**Fix.** `page_drop()` seeks the first page under the prefix. If
there is none, it returns. A frame holds only a page that RocksDB
has, so no frame is missed.

**What is left.** `DROP INDEX` of a btree, and a bulk load into
an empty table that has one, look at each frame once. That is
512 KB for the default `shared_buffers` of 128 MB, whose pool has
8,192 frames, and 32 MB for 8 GB. Both do far more work than
that, and are rare. An index of the frames by tree would cost
each page miss. No time was measured.

**Tests.** `sm/sm1/test/test_page.cc` checks that a drop with no
page writes nothing, and that one with a page in memory, or in a
file alone, removes it. It fails on the old code. The pool's own
tests cover shared prefixes and a page made again. mvcc has no
pages, and rel and dg see only the time.

### 2.43 fx copies spill data one field at a time

**Fixed 2027-01-01.** Found by FX_REPORT.md at
`485813cb`. `fx_spill_layout_t::pack()` and `reader_next()` in
[`fx_spill.cc`](fx/src/fx_spill.cc) copied each field of each row
with a call of `memcpy()`.

**Fix.** The reader copies all the whole rows in its buffer, a
column at a time. The aggregation packs up to 256 rows the same
way (`put_rows()`). Each copy has the width of its type as a
constant, so it is a load and a store. The join still packs its
rows one by one, with the same copies. The bytes of a file are as
before.

**Measured** as instructions, with callgrind on aarch64, on the
optimized library. 200,000 rows went to 16 files and back:

| Columns, no nulls | Write, by rows | Write, one by one | Read |
| --- | --: | --: | --: |
| int4, int8 | 249 to 105 | 249 to 208 | 134 to 18 |
| four int4 | 334 to 116 | 334 to 247 | 232 to 35 |
| twelve, int4 and int8 | 669 to 173 | 669 to 438 | 614 to 106 |

Two whole plans ran with a limit of 1 MB, on 200,000 rows a side,
with an int8 key and four int4 columns. All counts are in
millions of instructions:

| Plan | Before | After | With no spill |
| --- | --: | --: | --: |
| `GROUP BY`, four sums | 225 | 140 | 81 |
| Inner join | 665 | 513 | 366 |

**What is left.** No time was measured: the machine at hand is
not one for speed runs. The rows of a join could go by column
too, if its loops kept a list of the rows to spill.

**Tests.** `fx/test/test_spill.cc` checks the bytes of packed
rows and of the file against the layout, for every width, with
nulls and dead rows, and then the rows read back. The old code
passes it too, so the file layout did not change. Plans that
spill are in `test_spill.cc`, `test_join.cc` and
`dg/test/fx_scan.sh`. sm and mvcc have no part in it.

### 2.44 fx spills repeated join keys twice before detecting skew

**Fixed 2027-01-01 for semi and anti joins.** Found by
FX_REPORT.md at `485813cb`, reproduced with a
program. digres gives fx no semi join yet. Issue 2.29 reduced the
memory of these joins. The rows of a frequent key still went to
disk at each level, until the key was alone in its partition.

**Fix.** A semi and an anti join need one row of each key. Before
a partition goes to a file, `drop_repeats()` in
[`fx_join.cc`](fx/src/fx_join.cc) keeps the first row of each of
its keys. If half of the rows go, the partition stays in memory.

20 million build rows of two int8, 1 million probe rows, a limit
of 4 MB, a semi join, optimized build. An anti join gives the
same bytes:

| Build side | Spill before | Spill after | Levels | Time |
|---|--:|--:|--:|--:|
| one key | 649 MB | 0 | 2 to 0 | 1.98 s to 0.37 s |
| 1,000 keys | 786 MB | 0 | 4 to 0 | 2.30 s to 0.31 s |
| half one key, the rest 2M keys | 1,319 MB | 614 MB | 6 to 2 | 3.64 s to 1.93 s |
| 2M keys, 10 rows each | 771 MB | 586 MB | 3 to 2 | 2.37 s to 1.76 s |
| 10% one key, the rest distinct | 922 MB | 770 MB | 7 to 3 | 2.65 s to 2.36 s |
| all distinct | 767 MB | 767 MB | 3 to 3 | the same |

**Cost.** One pass over each partition that goes to a file. With
all keys distinct it is 2.6% more instructions, and no time that
we could measure. A join that fits the limit does no such work.

**What stays.** An inner, a left, a right and a full join need
every row. They still write the rows of a hot key at two levels
or more, and then keep them in memory past the limit.

**Tests.** `test_join.cc` in fx compares a semi and an anti join
with the loop, for one key with no spill, and for one key among
1,500 keys of its partition. An inner join is the control.
`test_nomem.cc` checks the bytes they take, also under a limit
that not one row fits. dg cannot test it until it gives semi
joins to fx. sm and mvcc have no part in it.

### 2.45 fx rebuilds argument lists and repeats flag merges

**Fixed 2027-01-01.** Found by FX_REPORT.md at
`485813cb`. `run_filter()` and `run_calcs()` in
[`fx_exec.cc`](fx/src/fx_exec.cc) made a list of arguments for
each batch. `aggregate_batch()` merged the flags of a column again
for each aggregate that read it.

**Fix.** The execution keeps one list of arguments. A column
keeps its merged flags until the live rows change: at a new batch,
and after the filter.

Measured on 200 million rows in batches of 2,048, one row in 50
null, optimized build. The filter keeps half of the rows:

| Plan | Instructions a row before | After | Allocations a batch |
|---|--:|--:|--:|
| `sum`, `count` of a decimal64 | 6.60 | 5.90 | 0 to 0 |
| the same, with a filter | 23.01 | 22.23 | 1 to 0 |
| `count`, `sum`, `min`, `max` of an int4 | 69.87 | 67.77 | 0 to 0 |
| the same, with a filter | 59.65 | 57.47 | 1 to 0 |
| the same, with a filter and a calc | 64.36 | 62.10 | 2 to 0 |

With no null, these plans run 0.5 to 3.5% fewer instructions. The
gain is small: most of the time is in the loops of the aggregates.

**Tests.** `test_fx.cc` compares seven aggregates of one column
and of a calc of it with a loop. It has dead rows, nulls, and a
batch that the filter drops. `test_nomem.cc` checks that a batch
makes no allocation. sm and mvcc have no part in it. dg's
`fx_scan.sh` and `fx_decimal.sh` run such plans from SQL.

### 2.46 fx lacks measurements for batch size and row selection

**Fixed 2027-01-02.** FX_REPORT.md, `485813cb`.
Issue 2.28 left the limit at which `gather_rows()` lists the
passing rows, one in 16, unmeasured.

**Measured** on the optimized build, Neoverse-N3, on rows in
memory. In ns a row read, for the share of rows that passes, in
random places. "List" and "squeeze" are the two ways before the
fix, each used at every share:

| Columns out | Way | 1% | 6% | 12% | 50% | 95% |
| --- | --- | --: | --: | --: | --: | --: |
| 1 `int2` | list | 1.6 | 2.1 | 2.7 | 6.2 | 2.4 |
| | squeeze | 1.4 | 1.8 | 2.1 | 3.6 | 1.5 |
| | list, no branch | 1.6 | 1.9 | 2.2 | 4.0 | 2.0 |
| 1 `int8` | list | 1.6 | 2.2 | 2.9 | 6.3 | 2.5 |
| | squeeze | 1.7 | 2.4 | 2.7 | 4.3 | 2.2 |
| | list, no branch | 1.6 | 1.9 | 2.3 | 4.1 | 2.2 |
| 10 `int8` | list | 1.7 | 3.7 | 5.9 | 10.2 | 7.9 |
| | squeeze | 7.5 | 11.7 | 12.7 | 14.9 | 12.0 |
| | list, no branch | 1.8 | 3.4 | 5.0 | 7.5 | 7.6 |

**Fix.** `list_live()` lists the rows with no branch on a row,
and `gather_rows()` lists them at every share. The squeeze is
gone from fx. One `int2` column is up to 0.5 ns a row slower.

In SQL, a join of 1,000,000 rows with eight sums takes 54.1 ms
where 12% of the rows pass, and took 57.3 ms. Other queries of
fx changed by 2% or less.

**Batch size: it stays at 10,000.** In ns a row, and the memory
of one execution with its buffers made for that batch:

| Plan | 2,048 | 10,000 | KiB, 2,048 | KiB, 10,000 |
| --- | --: | --: | --: | --: |
| 1 column out, 50% pass | 3.9 | 4.0 | 88 | 422 |
| 10 columns out, 50% pass | 8.2 | 7.5 | 268 | 1,301 |
| 40 columns out, 50% pass | 22.0 | 22.3 | 878 | 4,241 |
| Sum of 10 columns, 50% pass | 9.6 | 8.8 | 80 | 383 |
| 100 groups, 10 sums | 21.3 | 21.6 | 768 | 2,720 |

A scan of a column store gives a row group at once, which is
10,000 rows. Smaller batches would also need the scan to cut it.

**Not measured:** x86-64, and the cost of a smaller batch in the
scan.

Test: "fx: any share of the rows passes" in `test_fx.cc`.

### 2.47 ty copies exact filter keys for each lookup

**Fixed 2027-01-01.** Found by TY_REPORT.md at
`485813cb`. `filter_may_hold()` in [`chunk.cc`](ty/src/chunk.cc)
copied each key that it visited into a string. Each value of an
`IN` list began again at the first key.

**Fix.** The keys are read where they lie. For a list of two
values or more, `ty_chunk_may_match()` reads the set once into an
array of views, and looks up each value with a binary search. The
format of the filter is as before, and a caller need not sort its
list.

**Measured** as instructions for one test of a chunk, with
callgrind on aarch64, on the optimized code. The set has 4 KB of
keys. No value of the list is in it, so the test reads the whole
list:

| Key bytes, keys | `IN` values | Before | Views alone | Fixed |
| --- | --: | --: | --: | --: |
| 5 bytes, 819 keys | 1 | 35,188 | 22,625 | 22,657 |
| | 2 | 76,015 | 48,846 | 17,370 |
| | 10 | 368,866 | 236,956 | 22,309 |
| | 100 | 3,801,420 | 2,441,684 | 77,975 |
| 30 bytes, 136 keys | 1 | 17,192 | 5,107 | 5,139 |
| | 10 | 156,580 | 46,265 | 8,232 |
| | 1,000 | 14,698,263 | 4,345,046 | 523,214 |

A single pass over two sorted lists was not built. It needs the
caller to sort the `IN` list, and could save only the binary
searches. A list whose first value is in the set now costs more,
up to one read of the set; the scan then reads the chunk.

**What is left.** No time was measured: the machine at hand is
not one for speed runs.

**Tests.** `ty/test/test_chunk.cc` checks that an exact set
answers random lists exactly, and that a filter cut short, or
with a bad count, skips no match. The old code passes both, so no
answer changed. sm2's `test_cg.cc` and dg's column store tests
prune through the same call. mvcc has no part in it.

### 2.48 ty searches byte strings one position at a time

**Fixed 2027-01-01.** TY_REPORT.md, `485813cb`.

**The fix.** `tyr_bytea_position()` calls glibc's `memmem()`. In
ns, the old search, `memmem()`, and the skip table of the text
search:

| Input | Old | `memmem()` | Skip table |
| --- | ---: | ---: | ---: |
| 20 B, 4 B absent | 9 | 11 | 16 |
| 1 kB, 8 B at the end | 402 | 138 | 467 |
| 100 kB, 16 B at the end | 39,073 | 6,750 | 21,219 |
| 100 kB of zeros, 31 zeros and a 1 | 211,516 | 415,772 | 325,311 |
| 100 kB of zeros, 1,000 zeros and a 1 | 2,848,440 | 295,103 | 322,624 |
| 100 kB of zeros, a 1 and 1,000 zeros | 36,653 | 38,969 | 33,633,480 |

The skip table is the slowest on the last input, so the text
search has that worst case too, as PostgreSQL's does.

**As filed.** `tyr_bytea_position()` tries `memcmp()` at each matching first
byte. The text search already has a skip table.

**What closes it.** Compare both searches on short and long
inputs with repeated prefixes. Check empty patterns, embedded
zeros and the first match.

### 2.49 aa: a `CREATE TABLE` empties every session's caches

**Fixed 2027-01-01 (was P3), found by the review of `aa/` at
`aa62cf48`, by reading.**

**The fix.** The roles snapshot and the superuser answer have a
stamp of the roles alone. A membership list stays if the roles
and the database's owner are the same. A role is searched by oid.
The first check after another session's commit of an entry, in
ns:

| Roles | Superuser, before | After | Object's mask, before | After |
| ---: | ---: | ---: | ---: | ---: |
| 20 | 54 | 10 | 420 | 118 |
| 1,000 | 612 | 10 | 3,947 | 118 |
| 20,000 | 18,975 | 10 | 73,893 | 118 |

The role is in a chain of five groups. An object's masks still go
at each such commit, as the commit may change any of them. The
memberships have no index: a list is now made again only if the
role asked about, the roles or the owner changed.

**As filed.** In
[`aa_authz.cc`](aa/src/aa_authz.cc):

- `stamp_of()` gives one stamp to all of a session's caches. It
  has the epoch of the objects' entries, which each `CREATE
  TABLE` and `GRANT` in any database moves. So each such commit
  empties every session's masks, membership lists and superuser
  answer.
- `closure()` walks every membership for each role it reaches.
- `aa_is_superuser()` walks every role, if its cache misses.

**What closes it.** Measure first, with many roles and many
`CREATE TABLE`. If it matters:

1. Stamp the superuser answer with the epoch of the roles and the
   session's counter alone. The membership lists need the owner
   of the database too.
2. Sort the memberships by member once in each snapshot, and
   search them.
3. Search the roles by oid, as they are in that order.

### 2.50 A bloom filter lets many row groups through for a long `IN` list

**Fixed 2027-01-01 (was P3).** A chunk whose distinct keys total
more than 4 KB has a bloom filter. It had 10 bits for each
distinct key and 7 probes. Each value of an `IN` list is another
chance of a false positive, and a row group read for nothing
costs about 0.5 ms.

**Fix.**

- A filter has 20 bits a key and 6 probes (`bloom_bits_per_key`
  and `bloom_probes` in [`chunk.cc`](ty/src/chunk.cc)).
- A chunk's file no longer has a copy of its filter. No scan used
  the copy. One filter of 20 bits takes the disk of two of 10, so
  a table keeps its size.
- Old files and old filters are read as they are: a filter holds
  its count of bits and of probes. A table gets the new filters
  as its row groups are written again.

**Measured** on the filter alone, 10,000 random `int8` keys. The
rate is of chunks that pass and hold no value of the list:

| Bits a key (probes) | 1 value | 10 values | 100 values | Test of 100 | Set the bits |
| --- | --: | --: | --: | --: | --: |
| 10 (7), before | 0.8% | 7.7% | 56% | 2.4 us | 349 us |
| 16 (11) | 0.05% | 0.5% | 4.7% | 3.3 us | 546 us |
| 20 (6), now | 0.03% | 0.3% | 3.3% | 2.3 us | 298 us |
| 24 (5) | 0.02% | 0.2% | 2.5% | 2.1 us | 248 us |

**Measured** on the release build: `sum(y)` where `x IN (...)`,
2,000,000 rows in 200 row groups, `x` distinct and random:

| Values in the list | Before | Now |
| --- | --: | --: |
| 10, none in the table | 4.3 ms | 0.9 ms |
| 100, none in the table | 61 ms | 4.7 ms |
| 10, all in the table | 6.7 ms | 3.1 ms |
| 100, all in the table | 79 ms | 45 ms |

The load takes the same time. The table's files are 39.4 MB, and
were 49.5 MB. Its filter keys are 20 MB, and were 10 MB, by
calculation.

**Tests.** `ty/test/test_chunk.cc`: the rate for one value and
for lists of 100, a file with no filter, and a file of the older
layout. The release build read tables that the older build wrote.

### 2.51 A constant of another type skips no row group

**Fixed 2027-01-01.** A sequential scan of a column store table
took a bound only if the operator had the column's type on both
sides, and a list only if its elements had that type. PostgreSQL
types the constant `10` as `int4`, and compares it with a
`bigint` or a `smallint` by an operator of two types. So the scan
read every row group. The answers were right; only the pruning
was lost.

**Fix.** `qual_bounds()` in
[`smstore.c`](dg/src/backend/access/sm/smstore.c) moves the
constant to the nearest value of the column's type
(`move_constant()`), once for each scan. The btree family's own
comparison then says on which side of the constant the new value
is:

- Equal: the bound is as before.
- Not equal: no value of the column equals the constant. An
  equality matches nothing, and a list drops the value. A range
  includes or excludes its end by the side.

This covers a constant past the range of the column, and a
`float8` that is not a `float4`. It holds for the integers, the
floats, `date`, `timestamp` and `timestamptz`.

**Measured** as the row groups opened, by `gdb`, on the debug
build. The table has 8 row groups, and each qual matches rows of
one group only. An aggregate runs on fx, if fx takes the qual:

| Qual | `count(*)`, before | now | `select *`, before | now |
| --- | --: | --: | --: | --: |
| `bigint = 10`, `bigint < 10` | 1 | 1 | 8 | 1 |
| `smallint = 10`, `smallint < 10` | 1 | 1 | 8 | 1 |
| `smallint in (10, 20)` | 8 | 1 | 8 | 1 |
| `int = 10::bigint` | 1 | 1 | 8 | 1 |
| `int in (10::bigint, 20)` | 8 | 1 | 8 | 1 |
| `real = 10`, `real < 10` | 8 | 1 | 8 | 1 |
| `date < timestamp '2000-01-11'` | 1 | 1 | 8 | 1 |

**Test.** `dg/test/columnar_const.sql` compares 2,146 quals with
a row store copy, with constants at and past the ends of each
type, and 960 of them on fx too.

**What is left.** A `date` or a `timestamp` column against a
`timestamptz` gives no bound. There the column's value moves by
the time zone, and the local time goes back once a year. No time
was measured.

### 2.52 ty's text search is slow on a repeated pattern

**Fixed 2027-01-02 (was P3), found 2027-01-01 in the work on
issue 2.48.** PostgreSQL's search has the same worst case.

`tyr_text_find_next()` in [`text.cc`](ty/src/text.cc) compared a
pattern from its last byte back, and then skipped by a table. If
the pattern's end repeated one byte, and the text did too, each
place cost the length of the pattern, and the skip was 1. SQL's
`position`, `replace` and `split_part` use it.

**Fix.** It calls glibc's `memmem()`, as `tyr_bytea_position()`
does. There is no skip table.

**Measured** in SQL on the release build, in ms. The pattern of
the first three is `b` and 1,000 `a`, in a text of 100,000 `a`:

| Statement | Before | After |
| --- | --: | --: |
| `position` | 33.9 | 0.1 |
| `replace` | 34.0 | 0.1 |
| `split_part` | 34.0 | 0.1 |
| `replace` of `, ` in a list of 8,000 fields, 20 times | 7.1 | 3.2 |
| `split_part`, the last of 8,000 fields, 20 times | 3.5 | 1.4 |
| `position` in 200,000 short rows | 45.6 | 39.1 to 41.4 |
| `replace` in 200,000 short rows | 57.9 | 53.9 to 57.2 |
| `replace` of `ab` in 50,000 `ab`, 20 times | 8.4 | 11.2 |

**Cost.** The last line: where copies of a short pattern follow
each other with no other text, the search starts again at each
copy, and is a third slower. A search that starts with the table
and changes to `memmem()` keeps that case. It gives up the gain
on all ordinary texts, so it was not taken.

A nondeterministic collation still uses PostgreSQL's code.

**Tests.** `ty/test/test_text.cc` compares 3,000 random searches
with `std::string::find()`. `dg/test/select_text_ops.sql` runs
the three functions on repeated patterns, with PostgreSQL 18's
results.

### 2.53 sm1 keeps empty range tables after commit

**Fixed 2027-01-02 (was P3).** Reproduced at `fed43497` after
`93824770`. A SERIALIZABLE transaction finds the ranges it read
before by a hash table, which is of no use once it commits.
[`ssi_precommit()`](sm/sm1/src/ssi.cc) emptied the table, but the
table kept its memory. An older snapshot keeps the committed
transaction's node, and so kept that memory too.

1. Keep a SERIALIZABLE writer open.
2. Commit another writer on a different key.
3. Run 20 SERIALIZABLE transactions in turn. In each, read
   10,000 distinct ranges of one store and commit.
4. Check the empty tables on the committed nodes.

Each reader kept 384 KiB, or 7.5 MiB in all. The same space
stayed allocated with `ssi_max_entries` set to 12,000.
Cleanup freed it after the first writer committed.

**Cause.** `ssi_starts_t::clear()` in [`db.h`](sm/sm1/src/db.h)
assigned `{}` to a vector. That assigns an empty list, and keeps
the capacity.

**Fix.** `clear()` swaps the vector with an empty one, which
frees the slots.

**Test.** `sm/sm1/test/test_ssi.cc`, "a commit frees the table of
a transaction's ranges". The committed reader holds no slot, and
held 2,048 before the fix. Its ranges still fail the older
transaction, which writes in one of them. rel and dg have no new
test: SQL cannot show this memory.

### 2.54 fx's `sum`, `min` and `max` test their kind for each row

**Fixed 2027-01-01.** Found in the work on issue 2.45, measured
with a program. `accumulate()` in
[`fx_exec.cc`](fx/src/fx_exec.cc) called `add_value()` for each
row. That function looked at the kind of the aggregate, and wrote
the cell in memory, each time.

**Fix.** Two loops, for a plan with no groups:

- Integers: `accumulate_ints()` has no branch for a row, so the
  compiler uses vector instructions. A row that is not counted
  gives a value that changes nothing.
- `min` and `max` of floats and decimals: `add_rows()` is
  compiled for each kind, with the cell in a local variable.

100 million rows in batches of 2,048, no null, optimized build,
ARM, the best of 5 runs:

| Aggregate | Before, ns a row | After | Gain |
|---|--:|--:|--:|
| `sum` of int2 | 2.23 | 0.37 | 6.0 times |
| `sum` of int4 | 2.20 | 0.38 | 5.7 times |
| `min` of int2 | 2.27 | 0.16 | 14 times |
| `min` of int4 | 2.28 | 0.25 | 9.1 times |
| `min` of int8 | 2.19 | 0.48 | 4.6 times |
| `min` of float4 | 2.31 | 1.92 | 1.2 times |
| `min` of float8 | 2.48 | 1.25 | 2.0 times |
| `min` of decimal64 | 2.16 | 1.24 | 1.7 times |
| `sum` of int4, a filter keeps half | 2.48 | 1.54 | 1.6 times |

**What stays.** With groups, a loop for each kind gained nothing
that we could measure: the time is in the lookup of the group. So
`accumulate_rows()` is as it was. Issue 2.55 has the loop of the
filter.

**Tests.** `test_fx.cc` compares `count`, `min`, `max` and `sum`
of int2, int4 and int8 with a loop, in batches of 1 to 40 rows.
The rows that do not count hold the ends of the type.
`test_random.cc` compares random plans. dg's `fx_scan.sh` runs
such plans from SQL. sm and mvcc have no part in it.

### 2.55 fx's filter tests each row with a branch

**Fixed 2027-01-01.** Found in the work on issue 2.54, measured
with a program. After ty has run a filter, a loop in
`run_filter()` of [`fx_exec.cc`](fx/src/fx_exec.cc) marked the
rows that do not pass. It branched on each row, so the compiler
used no vector instructions.

**Fix.** `drop_rows()` marks the rows with no branch. It has one
loop for a filter whose result has flags, and one for a result
with none.

100 million rows in batches of 2,048, no null, optimized build,
ARM, the best of 5 runs, with the fix of issue 2.54 in both:

| Plan | Before, ns a row | After | Gain |
|---|--:|--:|--:|
| half kept, `count(*)` | 1.18 | 0.21 | 5.5 times |
| half kept, `min` of int4 | 1.50 | 0.41 | 3.6 times |
| half kept, `sum` of int4 | 1.54 | 0.55 | 2.8 times |
| 1 in 50 kept, `sum` of int4 | 1.14 | 0.53 | 2.1 times |
| all kept, `sum` of int4 | 1.15 | 0.54 | 2.1 times |

**Tests.** `test_fx.cc` compares the rows that pass with a loop,
in batches of 1 to 40 rows with dead rows and nulls. It has a
filter that can be null, one that cannot, and a constant, whose
result has no mark of a dead row. `test_random.cc` compares
random plans. dg's `fx_scan.sh` runs filters from SQL. sm and
mvcc have no part in it.

### 2.56 fx: a semi or anti join can exceed its memory limit

**Fixed 2027-01-01.** The fix of issue 2.44 made this bug. In
[`fx_join.cc`](fx/src/fx_join.cc), `drop_repeats()` cleared the
hash table but kept its memory, which `fits()` does not count.
With a limit of 1,280 KiB, both joins used 960 KiB of blocks and
512 KiB of slots, where the rows left needed 256 KiB.

**Fix.** `drop_repeats()` frees the table.

**Tests.** `test_nomem.cc` takes the most memory that each of the
two joins has, and compares it with the limit. digres gives fx
inner joins alone, so dg cannot express it.

### 2.57 fx: a join's table can double with no test of the limit

**Fixed 2027-01-02 (was P3).** Found in the work on issue
2.56, in code that came with the join (`d3ccac9e`). Each kind of
join had it.

`new_row()` of [`fx_join.cc`](fx/src/fx_join.cc) tested the limit
only when a partition needed a new block. Each of the 16
partitions can have room in its last block. Rows that filled that
room were not tested, and they could make the hash table double.

With a limit of 1,280 KiB, 20,480 rows of one `i32` key and then
1,500 other keys took 181,304 bytes more than the limit.

**Fix.** `new_row()` also tests the limit at the row that makes
the table double. It counts a table for the rows that are there,
not for those that a new block could hold, so no join spills
sooner. The cost is one compare for each build row: 4
instructions, and no time that could be measured.

**Tests.** `test_nomem.cc` takes the most memory of each of the
six kinds. `test_join.cc` tests the limit to the byte, at the row
that doubles the table. No SQL shows the bytes of a join, so dg
cannot express it.

## 3. digres: known issues

Moved here from `dg/ISSUE.md`. The numbers are digres's own, and
the code and [`dg/WORKNOTE.md`](dg/WORKNOTE.md) cite them as "dg
issue N". They are not the numbers of the sections above.

Problems found and left unfixed, each with what it would take to
fix. The code it concerns points here by number. A fixed issue is
removed, and its number is not used again: issue 2, ON CONFLICT
DO UPDATE affecting a row twice, was fixed in
[`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 237; issue 3, a numeric
range in an array or a multirange losing its bound, in step 300;
issue 6, a duplicate key in a table made in a savepoint saying
the wrong error, in step 302; issue 7, ON COMMIT DELETE ROWS
ignoring a foreign key into the table, in step 303; issue 4, a
cursor seeing its own transaction's later DELETE, in step 304;
issue 5, a FOR UPDATE cursor returning a row updated after it was
declared, in step 305; issue 9, ON CONFLICT above READ COMMITTED
saying sm1's error, in step 306; issue 8, a table made in
pg_catalog, in step 307b; issue 11, a foreign key keeping a SET
DEFAULT column twice, in step 308; issue 10, CREATE TABLE (LIKE
a, LIKE a) saying sm's error, in step 309; issue 13, a FOR UPDATE
cursor now and then reading no rows, in step 315; issue 14, a
dropped column staying in its own transaction, in step 384; issue
16, lock_timeout ending CREATE INDEX's wait for its build, in
step 385; issue 20, ALTER COLUMN TYPE's lock timeout saying
57014, in step 386; issue 18, nextval() in a read-only
transaction, in step 387; issue 23, a table renamed to its own
name, in step 388; issue 25, OWNED BY saying 22023, in step 389;
issue 26, a column's NULL constraint refused, in step 390; issue
24, a missing schema reported as a missing relation, in step 391;
issue 19, ALTER SCHEMA RENAME failing with an internal error, in
step 392, where it is now refused; issue 22, the purge of a mass
delete stalling every writer, in step 419; issue 27, sm's log
messages dropped, by `datadir_set_sm_log()`, which the postmaster
and initdb install; issue 28, an index scan with a null key
reading the whole index, in step 429; issue 29, seven settings left
as plain thread_locals, in step 436; issue 30, two more, in step
437; and issues 15 and 17, ALTER
COLUMN TYPE losing a committed update and ADD COLUMN NOT NULL
counting deleted rows, in step 394. Issue 12, the hash access
method saying it cannot exclude, was closed as digres's answer,
not a bug, in step 310: digres has no hash index. Issue 21, a
bare numeric rounding its places past 17 digits, was closed so in
step 393: the code does it on purpose, and
[`dg/DECIMAL.md`](dg/DECIMAL.md) now says so.

### dg issue 1: a library a session loads shares its statics

A PostgreSQL extension keeps its state in static variables and
sets it in `_PG_init()`, once per backend: each backend is a
process, with its own copy. digres's sessions are threads of
one process, and `dlopen` loads a library once for all of them,
so its statics are one for the process. A library a session
loads after it starts, by `LOAD` or a C function's first call,
breaks:

- **Each session's load runs `_PG_init()` again** on the same
  statics. The usual hook chain, `prev_planner_hook =
  planner_hook; planner_hook = my_planner;`, keeps one
  `prev_planner_hook`: the last session to load the library
  sets it, from its own hooks (`tcb->hooks`), and every other
  session's `my_planner` then calls that session's previous
  hook, a library it may never have loaded.
- **The write is a data race** with any other session calling
  the hook meanwhile.

`shared_preload_libraries` is safe: `_PG_init()` runs once, in
the postmaster, and each session starts with a copy of what it
set (`session_thread_start()`: `tcb->hooks`, `tcb->dfmgr`,
`tcb->explain`).

**Loading is disabled until it is redesigned.** dfmgr.c's
`internal_load_library()` refuses every library with an error,
`loading library "..." is not supported yet`: `LOAD`, a C
function, `shared_preload_libraries` and the session's preload
settings alike. It asserted that no session thread loaded one,
which took the server down on PostgreSQL's
`create_function_c`. No library is built in the tree, so
nothing digres runs loaded one.

**The fix is to redesign dynamic loading and redo it**, from
one of:

- **Load libraries only through `shared_preload_libraries`**,
  and refuse a session's `LOAD` and later loads with an error,
  not an assert. Simple and safe; a session loses `LOAD`.
- **Require a digres extension to keep its state
  `thread_local`.** `LOAD` stays; every extension must change.
- **Run `_PG_init()` once per process**, with process-wide
  hooks under a lock. Undoes the per-session hooks
  ([`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 222).

### dg issue 31: large GROUP BY queries fail on fx

**Closed 2026-12-19 (P1).** The group table now spills: rows of
groups that do not fit go to temporary files, and fx runs them
again a level deeper ([`fx/SPILL_PLAN.md`](fx/SPILL_PLAN.md)).
The reproduction below returns a row, and `dg/test/fx_scan.sh`
runs it, with 2.4 million groups against a row store twin.

The text below is the issue as it was found.

The planner picks fx for eligible column store
queries. The fx group hash table has a 256 MiB limit. The
tuplestore can spill finished result rows after fx builds the
hash table. If the hash table would exceed its limit, the query
fails with `fx: the groups outgrew the memory limit`.

**Reproduction on `60a38310`.**

```sql
CREATE TABLE limit_col (x int) WITH (storage = columnar);
INSERT INTO limit_col SELECT generate_series(1, 1900000);
SET work_mem = '64MB';
SELECT x, count(*), count(x), sum(x), min(x), max(x)
FROM limit_col GROUP BY x LIMIT 1;
```

Add `HAVING count(*) > 0` before `LIMIT 1` to use the standard
executor. The query then returns a row.

**Mixed-column reproduction on `9a493ce7`.** This commit
added fx plans for queries that group by one column and
aggregate another. Use the table from the first reproduction.

```sql
ALTER TABLE limit_col ADD COLUMN v int DEFAULT 1;
SELECT x, count(*), count(v), sum(v), min(v), max(v)
FROM limit_col GROUP BY x LIMIT 1;
```

Before the spill fix, this query failed with the same error.
Adding `HAVING count(*) > 0` gave one row on the standard
executor.

**What closed it.** Spill the rows of groups that do not fit
the hash table to disk, and aggregate them again a level
deeper. The original query returns a row on fx when the groups
exceed the memory limit. See [the spill][fx-spill].

[fx-spill]: fx/SPILL_PLAN.md

### dg issue 32: fx MIN and MAX of real quiet a signaling NaN

**Closed 2026-12-20 (was P3), reviewed at `83e33a34`.** Since
`9a493ce7`, fx ran MIN and MAX of `real` columns. The
accumulator widened each value to `double` and narrowed the
result to `real`. This changed the signaling NaN bits from
`7f800001` to `7fc00001`. Binary `COPY` exposed the change.

**Reproduction on `9a493ce7`.**

1. Write a binary COPY file with one `real` signaling NaN.

   ```python
   import struct

   with open("snan.bin", "wb") as f:
       f.write(b"PGCOPY\n\xff\r\n\0")
       f.write(struct.pack("!ii", 0, 0))
       f.write(struct.pack("!hiI", 1, 4, 0x7f800001))
       f.write(struct.pack("!h", -1))
   ```

2. Load the file into a column store table in psql.

   ```sql
   CREATE TABLE fx_float (x real) WITH (storage = columnar);
   \copy fx_float FROM 'snan.bin' WITH (FORMAT binary)
   ```

3. Export the two aggregate results in binary.

   ```sql
   COPY (SELECT min(x), max(x) FROM fx_float)
   TO STDOUT (FORMAT binary);
   ```

4. Check the two four-byte values. FX returns `7fc00001` for
   both. Add `HAVING count(*) > 0` inside the query to use the
   standard executor. It returns `7f800001` for both.

**Fix.** A MIN or MAX of a `real` keeps the winner as a `float`,
with ty's `ty_fp32_smaller` and `ty_fp32_larger`, and writes its
own bits. The cell keeps them in its integer field.

**Tests.** fx: "min and max of a float keep a signaling NaN's
bits", ungrouped and grouped, fails on the old code with
`7fc00001`. dg (`test/fx_scan.sh`, section 9): the binary `COPY`
file of the reproduction, and the same bytes from fx and from
PostgreSQL's executor.

### dg issue 33: FX spill can panic while closing files

**Closed 2026-12-20 (was P1), partially fixed by `83e33a34`.**
The original code called `BufFileClose()` during abort cleanup. This could
flush dirty files and stack errors. The row file cleanup now
discards dirty buffers on abort.

At the end of input, `spill_close()` still flushes later
files after a write refusal. The digres growth hook catches
the PostgreSQL error and leaves its frame on the error
stack. Repeated refusals can exhaust the stack and raise
`PANIC`. A mock hook confirmed that finalization continues
to call the hook after its first refusal. The risk of
`PANIC` is from code inspection.
See [the spill callbacks](dg/src/backend/access/sm/fx_scan.c).

**Fix.** `spill_close()` stops writing at the first failure:
it discards the later files with their buffers and deletes
them, so a host that refuses a growth is asked once, and one
held error stays on the error stack
([`RFILE.md`](sm/RFILE.md#2-spill) §2).

**Tests.** sm0: "spill: close stops at the first refusal". fx:
"spill: a host that refuses" refuses at 7 different calls, and
checks the host is never asked after the refusal (on the old
code it was asked 16 times).

### dg issue 34: FX spill replay can reject groups that fit

**Closed 2026-12-20 (was P2), reproduced on `b71190a7` and
`83e33a34`.** The FX group table reserved entries as if each
row had a new key. This reservation could leave too little room
for one group. Spill replay reads up to 10,000 rows per batch
and could report `the memory limit holds no group`.
See [the group table](fx/src/fx_group.cc).

**Reproduction.** Set the FX group memory limit to 320 KiB
and enable spill. Aggregate 20,000 rows of one integer key
with `count(*)`. The plan returns one group in batches of
1,000 and fails in batches of 10,000. To exercise spill
replay, send 6,000 distinct keys first, followed by 20,000
copies of a new key. Use batches of 1,000 for the source.
The plan fails during replay.

**Fix.** When the limit has no room for a table of the whole
batch and one block of rows, the table takes the largest one
that fits, and makes a group only while it is under its load
threshold ([`FX_DESIGN.md`](fx/FX_DESIGN.md)). `entries_fit()`
reserves one block of rows, as the old check did not, so the
table never leaves no room for a group.

**Tests.** fx: "spill: a limit with no room for a batch of new
groups" runs 1 and 6,000 keys under limits of 300 to 600 KB and
compares each with the run with no limit; "a full table stays
full" now expects the table to fill to its threshold of 2,730
groups, and not to stop at 2,000.

### dg issue 35: an LSM scan leaks its read batch on error

**Closed 2026-12-20 (was P2), introduced by `a5d9d9df` and
reproduced on `c0256206`.** The read ahead path allocates a batch handle.
`smstore_endscan()` frees it during executor shutdown. A
failed portal skips that shutdown. Transaction abort
releases the RocksDB iterator, and the batch handle stays
allocated. See [the read ahead path][lsm-batch].

**Reproduction.** Run these statements in psql with
`ON_ERROR_STOP` off so the final scan runs after the error.

```sql
CREATE TABLE review_batch (id int PRIMARY KEY, k int, payload int);
INSERT INTO review_batch
SELECT i, 1, i FROM generate_series(1, 100) AS i;
CREATE INDEX review_batch_k ON review_batch (k);
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT sum(payload) FROM review_batch WHERE k = 1;
SELECT sum(100 / (payload - 10)) FROM review_batch WHERE k = 1;
SELECT sum(payload) FROM review_batch WHERE k = 1;
```

The debugger trace shows three allocations and two frees.
The failed scan leaks its handle.

**Fix.** `smstore.c` keeps each read batch, with the nesting
level its scan began at, in a list of the session
(`read_batches`). `smstore_endscan()` frees the batch and takes
it off the list. The end of a transaction frees what is left. The
abort of a subtransaction frees the batches of its level and
above, and the commit of a subtransaction gives them to its
parent. PostgreSQL ends the portals of an abort before
`smstore_abort()`, so no scan is ended after its batch is freed.

**Tests.** dg: `make leaks` (`test/leaks.sh`) runs the server under
valgrind with the reproduction above, and with the same failure
in a savepoint that rolls back, one that commits, and a cursor
fetched in a subtransaction that fails. It fails on the old code
with the 40 bytes allocated by `sm1::batch_iter_new()` in
valgrind's report, and passes on the fix. No other layer can
test this: the leak does not show in a result. sm's handle is
right: the caller frees it
([`sm.h`](sm/include/sm.h)).

[lsm-batch]: dg/src/backend/access/sm/smstore.c

### dg issue 36: a column store's row estimate drifts after writes

**Closed 2026-12-20.** Measured that day on a release build of
2026-12-19. `ANALYZE` counts the rows exactly. After later
writes, the planner's row estimate was far too high, until the
next `ANALYZE`. Query results stayed correct, but the planner
could choose a bad plan.

**Reproduction.** Use a new psql session for each `EXPLAIN`: a
session keeps an estimate for 10 seconds.

```sql
CREATE TABLE g WITH (storage = columnar) AS
SELECT i AS id, i/1000 AS clust, (random()*1000000)::int AS uni,
       CASE WHEN random() < 0.1 THEN 1
            ELSE (random()*1000)::int + 2 END AS skew,
       CASE WHEN random() < 0.25 THEN NULL ELSE i%7 END AS nul,
       'v'||(i%500) AS txt
FROM generate_series(1, 100000) i;
ANALYZE g;
-- Insert 5,000 more rows with the same SELECT, then:
EXPLAIN SELECT * FROM g;
```

Each step follows the one above it, with no `ANALYZE` between.
The row store is the same table with no `WITH` clause.

| Step | True rows | Column store estimate | Row store estimate |
| --- | --- | --- | --- |
| `ANALYZE` | 100,000 | 100,000 | 100,000 |
| insert 5,000 | 105,000 | 132,578 | 105,007 |
| insert 7,000 more | 112,000 | 297,434 | 112,014 |
| delete `id % 10 = 0` | 100,800 | 299,622 | 130,807 |
| delete `id % 10 < 6` | 44,800 | 980,286 | 224,763 |
| `ANALYZE` | 44,800 | 44,800 | 44,800 |

**Cause.** `growth()` in `dg/src/backend/access/sm/smstore.c`
scaled the analyzed row count by the bytes before compression,
now over then.

- **The units differed.** For a column store table, `tbl_size()`
  in `sm/sm3/src/table/table.cc` added the bytes of the CG files
  to `raw`. Those bytes are compressed. The delta store's bytes
  are not, so a new row counted for many sealed rows.
- **Old versions and tombstones counted as growth.** A seal and
  a delete add bytes to the memtable, and no rows.

**The fix.** `column_store_rows()` in `smstore.c` no longer
scales by bytes. It takes the lower of two limits: the rows the
`ANALYZE` counted and the `_id`s drawn since, and the sealed rows
and the delta store's bytes over a row's
([`dg/STATISTICS.md`](dg/STATISTICS.md#22-a-tables-size-live-bytes-scaled-rows)
§2.2). In the steps above, the inserts are now exact, and the
deletes give at most 112,000. `server.sh` checks them, an update,
a rollback, a `TRUNCATE`, and an `ANALYZE` during an insert.

The last column, a row store table after a delete, is dg issue
40.

### dg issue 37: ANALYZE undercounts a clustered column's values

**Closed 2026-12-20 (was P3).** Measured 2026-12-20 on a release build of
2026-12-19. On a column store table of more than 100 RGs,
`ANALYZE` can record too few distinct values for a column whose
equal values are stored together.

**Reproduction.** Load the table of dg issue 36 with 3,000,000
rows, about 300 RGs, and analyze it.

| Column `clust` | Recorded or estimated | True |
| --- | --- | --- |
| distinct values | 1,004 | 3,001 |
| rows of `clust = 1500` | 2,982 | 1,000 |

The other columns' distinct counts were right, or, for a column
of random values, within 21%.

**Cause.** `sample_columnar()` in `sm/sm3/src/analyze/sample.cc`
reads at most `sample_rgs` (100) RGs. Each RG holds about 10
values of `clust`, so the sample sees about 1,000. Each value is
in the sample many times, so the estimator takes them as all the
values there are.

**The fix.** The first option: the RG keys. `sample_columnar()`
sorts each column's RG ranges, which it has already read for every
RG, and sums their distinct counts, less one for each RG that starts
at the value the one before ends at (`rg_distinct_of()`). It does so
as a floor under the sample's count, passed to
`compute_scalar_stats()`; dg issues 49 to 51 refined how. A
column with a long text or no value is left to the sample.
No file is read, and nothing is kept. The deleted rows of an RG
stay in its count until it is compacted, so the sum can be high.
The table of this issue gave 1,004 distinct values and now gives
3,001. The test table's estimate for one value is 19 rows, where
it was 60 for 20.

**Tests.** `sm/sm3/test/test_colstore.cc`: 200 RGs with a
clustered column whose ranges are apart (2,000 values), one whose
ranges touch (1,801), and a shuffled text column that keeps the
sample's count. `dg/test/estimate_drift.sh`: the estimate of
`clust = 1500`, and of a shuffled column. Both fail without the
fix.

### dg issue 38: an FX join aggregate delays statement cancellation

**Closed 2026-12-20 (P2), introduced by `bb9fba53` and
reproduced on `bbadfd0c`.** One probe batch can produce many
batches of joined rows. The aggregate reads those batches
through `fx_feed_next()` in
`dg/src/backend/access/sm/fx_scan.c`. It processed all of them
before the storage scan checked for an interrupt at the next
input batch.

**Reproduction.** Run these statements in psql on a debug
build. Turn timing on and leave `ON_ERROR_STOP` off.

```sql
\timing on
CREATE TABLE fan_a (k int, v int) WITH (storage = columnar);
CREATE TABLE fan_b (k int, v int) WITH (storage = columnar);
INSERT INTO fan_a SELECT 1, i FROM generate_series(1, 10000) i;
INSERT INTO fan_b SELECT 1, i FROM generate_series(1, 10000) i;
ANALYZE fan_a;
ANALYZE fan_b;
EXPLAIN (COSTS OFF)
SELECT count(*), sum(a.v) FROM fan_a a JOIN fan_b b ON a.k = b.k;
SET statement_timeout = '100ms';
SELECT count(*), sum(a.v) FROM fan_a a JOIN fan_b b ON a.k = b.k;
SELECT count(*), sum(a.v) FROM fan_a a JOIN fan_b b ON a.k = b.k
HAVING count(*) > 0;
```

`EXPLAIN` shows `FX colstore join aggregate`. Both queries
report a timeout. The FX query took 804 ms and 916 ms in two
runs. It takes 104 ms and 111 ms with the fix. The query with
`HAVING` uses the standard executor and takes 108 ms.

**Fix.** `fx_feed_next()` checks for an interrupt before each
batch that it gives. The error is held, fx is told that its
source failed, and the scan raises the error after it closes
fx, as for an error of the storage scan.

**Test.** `dg/test/fx_scan.sh` joins two tables of 200,000 rows
that all have one key, with a timeout of 1 second. The join
must stop in less than 5 seconds. The old code took 15 seconds.

### dg issue 39: a filtered FX join can leak its storage cursor

**Closed 2026-12-20, not a bug (was P3).** Found by code
inspection of `bb9fba53`.
[`open_side()`](dg/src/backend/access/sm/fx_scan.c#L417) opens
the storage cursor for a filtered join input. Then it allocates
an `fx_feed_t`, before fx takes the cursor. The issue said that a
failure of that allocation leaks the cursor.

**Why it cannot happen.** Only an allocation can fail between the
two calls, and running out of memory aborts the process by design
([`DESIGN.md`](sm/DESIGN.md#5-cross-level-decisions) §5). The
new-handler of `sm1::attach` runs inside `operator new`, so no
exception is thrown and no session is left to hold a cursor.

**Checked** under gdb on the debug build: the allocation was made
to ask for 2^62 bytes. The server logged `*** FATAL *** out of
memory` and aborted in `oom_handler()`, called from that
allocation.

### dg issue 40: a row store's row estimate rises after a delete

**Closed 2026-12-20.** Measured 2026-12-20 on a release build of
2026-12-19, in the steps of dg issue 36. After 10% of the rows
of a row store table are deleted, the planner's estimate goes up
from 112,014 to 130,807. After 60% are deleted, it is 224,763
for 44,800 rows. The next `ANALYZE` corrects it.

**Cause.** `growth()` in `dg/src/backend/access/sm/smstore.c`
scales the analyzed row count by the table's bytes. A delete
adds bytes to the memtable, and no rows.

**The fix.** `row_store_rows()` in `smstore.c` limits the rows
by the analyzed rows plus the `_id`s drawn since, as a column
store table is. A table with a primary key draws no `_id`, and
keeps the rows its bytes give: it can still read high after a
delete until the next `ANALYZE`. `dg/test/estimate_drift.sh`
checks the steps of dg issue 36 for a row store table. It failed
before the fix (130,807 after the first delete).

### dg issue 41: an index scan's cursor leaks on error

**Closed 2026-12-20.** Found 2026-12-20 by the valgrind run of dg
issue 35. A failed query ends no scan. The index scan of
`sm_idx_scanopen()` allocates a cursor
(`sm2::idx_scan()`, `sm/sm2/src/index.cc`). Transaction abort
lets go of the RocksDB iterator, and the cursor's 176 bytes stay
allocated, as the read batch of dg issue 35 did.

**Reproduction.** Run the statements of dg issue 35 under
valgrind (`make leaks` in `dg/`). The report lists one block of
176 bytes, `sm2::idx_scan`, for each failed query.

**More than the report said.** The row scans leaked too, and
more: a cursor of `sm_row_scanopen()`, of `sm_row_scanopen_columns()`
and of `sm_row_scanopen_with_index()` is 600 bytes (`sm3::scan_t`),
and an index cursor is 176. A tree index's cursor holds nothing
of sm1's, and no one frees it. `sm.h` said the next begin frees a
cursor nobody closed. It frees only sm1's part.

It was also a use after free. A cursor nobody closed has its sm1
scan freed by the next begin, and sm3 still points at it. A later
`ROLLBACK TO` of a savepoint then reads the freed scan
(`sm3::pins_rolled_back()` in valgrind). A cursor's nested loop
that begins its inner scan inside a savepoint shows it.

**The fix.** `smstore.c` lists each cursor a scan opens, with the
scan's nesting level, as it does the read batches of dg issue 35.
`smstore_endscan()` and `open_probe()` take one off as they close
it. A scan belongs to the level of the portal that runs it, not
to the level it began at (`scan_level()`): a cursor's inner scan
begins again at its first row after a rescan, in a savepoint, and
lives on in the cursor after the savepoint rolls back. The read
batches of dg issue 35 take the same level. A transaction's end closes the rest, an aborting
subtransaction closes those of its level and above, and a
committing one gives them to its parent. A cursor is closed
before its table. The list costs a push and an erase for each
scan: 100,000 index lookups of a nested loop took 0.641 s, and
0.649 s without it. The comment of `sm_row_scanclose()` and
`sm_idx_scanclose()` now says to close every cursor.

**Tests.** `make leaks` (`test/leaks.sh`) fails a scan of each
kind: a sequential scan of a row store, a primary key and a column
store table, and index scans of the primary key, of an LSM index
and of a tree index, a bitmap scan, an index only scan, and a
sequential scan in a savepoint that rolls back. The valgrind
report holds no cursor of a scan. It failed before the fix.

### dg issue 42: a delete after a seal starts misses delta rows

**Closed 2026-12-20 (was P1).** Found on the debug build, while
testing dg issue 36. A `DELETE` whose snapshot was older than a
seal left the rows that the seal took in the table. No error came
at the `DELETE`. A later read could fail with `tuple: empty`, and
`ANALYZE` with `could not analyze a table: tuple: empty`.

**Reproduction.** Fresh table, one session:

```sql
CREATE TABLE q (id int, v int) WITH (storage = columnar);
INSERT INTO q SELECT i, i FROM generate_series(1, 100000) i;
INSERT INTO q SELECT i, i FROM generate_series(100001, 112000) i
  ON CONFLICT DO NOTHING;   -- 12,000 rows to the delta store
SELECT count(*) FROM q;
DELETE FROM q WHERE id % 10 = 0;   -- DELETE 10000, not 11200
SELECT count(*) FROM q;            -- 102000, true rows 100800
```

**Cause.** The insert or the scan queues a seal, which commits
while the `DELETE` runs. The delete of a row the seal took did
this, all in one statement:

1. It put the delete marker in the row's RG.
2. It put an empty version over the seal's tombstone, so that it
   could erase it and hide the old delta row from its own
   transaction (`sm2::rel_hide_sealed()`).
3. It erased the empty version. sm1 refused with
   `SM_ERR_SELFMODIFIED`, as the statement had changed the row in
   step 2.

digres passes over a row that says `SM_ERR_SELFMODIFIED`, as
PostgreSQL does. So the row was not counted, and the empty
version stayed, live, in place of the row. The tests of sm3 and
`rel` ran the delete with no statement begun, where sm1 does not
refuse.

**Fix.** `rel_hide_sealed()` makes one write, a tombstone over
the seal's (`sm1::insert_tombstone()`,
[`COLSTORE.md`](sm/COLSTORE.md#9-writes) §9). No empty version
is made.

**Tests.** mvcc: `s13`. sm3: "a statement older than the seal
deletes a row the seal took". rel: `test_colstore_jobs.rel`,
section 13. dg: `server.sh`, at REPEATABLE READ, and
`estimate_drift.sh`, whose deletes now run over the delta store
too. All but `s13`, which needs the new call, failed on the old
code.

### dg issue 43: rollback can free a live cursor's read batch

**Closed 2026-12-20 (P1), introduced by `b0d8c96b`.** Found by code
inspection. Releasing a savepoint moves its cursor to the
parent transaction. [`smstore_subcommit()`][batch-subcommit]
moves the batches that already exist, and leaves the scan's
nesting level unchanged.

A batch allocated later inherits the old level from the scan.
Rollback at that level can free the batch while the cursor
still holds its pointer. The cursor can then use or free the
batch after its release.

**The fix.** A scan no longer keeps a nesting level. `scan_level()`
gives the level of the portal that runs the scan, read as each
batch or cursor is made. A savepoint that commits gives its
portals to its parent, so a later batch or cursor is the
parent's. `smstore_subcommit()` still moves the entries that
exist.

**Tests.** `make leaks` makes a cursor in a savepoint, releases
it, and reads it in a savepoint that rolls back, for an LSM
index scan and a nested loop. valgrind showed an invalid free
and invalid reads and writes before the fix, and none after.

[batch-subcommit]: dg/src/backend/access/sm/smstore.c#L584

### dg issue 44: column store estimates count rolled-back inserts

**Won't fix (P3), reproduced on `795cd735`.** The estimate from
dg issue 36 still counts aborted inserts into the delta store.
The inserts advance the `_id` limit and add bytes to the
memtable. Both limits in [`column_store_rows()`][col-rows]
can count those writes after rollback.

**Reproduction.** Run these statements on a debug build.
Run `EXPLAIN` in a new session to get a fresh estimate.

```sql
CREATE TABLE sealed_base (id int) WITH (storage = columnar);
INSERT INTO sealed_base SELECT i FROM generate_series(1, 20000) i;
ANALYZE sealed_base;
BEGIN;
INSERT INTO sealed_base SELECT i FROM generate_series(20001, 70000) i
  ON CONFLICT DO NOTHING;
ROLLBACK;
```

```sql
EXPLAIN SELECT * FROM sealed_base;
SELECT count(*) FROM sealed_base;
```

`EXPLAIN` estimates 70,000 rows. `count(*)` returns 20,000.
With 100 initial rows and 8,000 rolled-back inserts, the
estimate is 8,100 and the count is 100.

**Why it stays.** An abort is rare. The estimate is wrong until
the next `ANALYZE`, which corrects it, and no result changes. The
fix tried first cost more than it earned: a list of each row
inserted, in every session, and a map the sessions share, to
count the `_id`s a rollback leaves. It was reverted. The bytes
cannot say either: the bytes of a rolled back row stay in
memtables and files until a purge.

- A row store table has the same error, with the same size.
- A second rolled back insert raises the estimate again.
- A restart does not change it: the next `ANALYZE` does.

**If it is to be fixed.** Do the work at the abort, never at each
insert. No such way is known yet: an abort knows the tables its
transaction opened for write, and not how many rows it put in
them.

[col-rows]: dg/src/backend/access/sm/smstore.c#L6810

### dg issue 45: an ON CONFLICT insert is not counted to a seal

**Closed 2026-12-20 (was P3).** Found on the debug build while
testing dg issue 42. Rows from `INSERT ... ON CONFLICT` stayed
in the delta store until a scan read a full row group's rows
and queued a seal. Query results were correct.

**Reproduction.** On a debug build, where an RG is full at 1,000
rows:

```sql
CREATE TABLE t (id int, v int) WITH (storage = columnar);
INSERT INTO t SELECT i, 0 FROM generate_series(1, 900) i
  ON CONFLICT DO NOTHING;
INSERT INTO t SELECT i, 0 FROM generate_series(901, 1100) i
  ON CONFLICT DO NOTHING;
-- No CG file is written in 5 seconds.
SELECT count(*) FROM t;
-- The first CG file is there in less than a second.
```

**Cause.** `tbl_insert()` counts the row toward the seal with
`count_delta()`. `tbl_insert_arbiter()`, which an `ON CONFLICT`
insert calls, does not. Both are in
`sm/sm3/src/table/table.cc`. The design says that the insert path
counts each row
([`COLSTORE.md`](sm/COLSTORE.md#104-when-the-seal-runs) §10.4).

**The fix.** `tbl_insert_arbiter()` calls `count_delta()` when it
inserts a row into a column store table, after the row and its
index entries are in. A row it finds returns earlier and counts
nothing. The cost is the one `tbl_insert()` already pays.

**Tests.** In `sm/sm3/test/test_colstore.cc`, 99 rows inserted
by `tbl_insert_arbiter()` queue no seal. The hundredth queues
it without a scan. The test failed before the fix. `rel` has
no `ON CONFLICT` command.

`dg/test/server.sh` has the end-to-end test: `ON CONFLICT` rows
fill a row group, and it is sealed with no scan of the table.

### dg issue 46: rollback can close a live cursor's table

**Closed 2026-12-20 (P1).** Found by code inspection at
`8f41103a`, and reproduced on `6c632c39`: the server crashes,
with every session in it. `smstore.c` closed a table handle that
a cursor's scan still read by.

**Reproduction.** Sequential and bitmap scans are off. The
cursor's keys are known only at its first fetch, so its scan
opens the table there.

```sql
CREATE TEMP TABLE ct (id int PRIMARY KEY, v int);
INSERT INTO ct SELECT i, i FROM generate_series(1, 300) i;
BEGIN;
DECLARE c CURSOR FOR SELECT v FROM ct WHERE id = ANY (
  (SELECT array_agg(i) FROM generate_series(1, 100) i)::int[]);
SAVEPOINT s;
CREATE TEMP TABLE child (p int REFERENCES ct);
FETCH 2 FROM c;
ROLLBACK TO s;
FETCH 200 FROM c;  -- the server crashes
```

**Cause.** Two paths closed the handle:

1. A rollback, as above. `DECLARE` opens the table at the
   cursor's own level, but the foreign key's DDL forgets the
   table's definition and closes that handle
   (`forget_table()`). The fetch opens the table again at the
   savepoint's level, and the rollback closes that handle
   (`close_subxact_tables()`).
2. The DDL alone, with no rollback, where the scan had opened
   the table before it. A foreign key made or dropped does this
   to the referenced table, and `DROP TABLE ... CASCADE` to the
   referencing one.

sm frees a closed handle at once for a temporary table, and for
one made in the same transaction. It parks any other, and frees
its indexes if the next open finds another definition.

**Fix.** `smstore.c` lists each scan with the handle it reads by
and its portal's level. `close_table()` keeps a handle that a
scan reads by, and it closes as the last such scan ends.

**Tests.** `dg/test/cursor_table.sql`, in `make test`, and
`dg/test/leaks.sh`, under valgrind. Both failed on the old code.

### dg issue 47: a DDL makes an index a cursor reads unusable

**Closed 2026-12-20 (was P2), reproduced on `6c632c39`.** A cursor reads a table
by an index. A DDL in the same transaction then changes what
digres caches of the table, as a foreign key made to it does.
The next statement that opens the index can fail:

```sql
BEGIN;
DECLARE c CURSOR FOR SELECT v FROM ct WHERE k = 1;
FETCH 2 FROM c;
ALTER TABLE kid ADD FOREIGN KEY (p) REFERENCES ct;
-- ERROR:  relation 16387 cannot be opened: digres has no
-- catalog tables
```

The error aborts the transaction. No wrong answer was seen.

**Cause.** The cursor holds the index open, so the relation cache
does not drop its entry but loads it again in place.
`RelationReloadIndexInfo()` in `relcache.c` reads the index's row
of `pg_class` for that, through `ScanPgRelation()`, which always
fails in digres.

**The fix.** `RelationReloadIndexInfo()` refreshes an index of sm's
in place, from sm's definition. It builds the descriptor again
with `RelationBuildSmIndexDesc()`, copies into the open entry its
`pg_class` form, its sm version and the flags of its `pg_index`
form, and frees the new one. The entry's columns and access
method data stay where they are, as a cursor may use them. An
index that sm no longer has is an error, as for a table.

**Tests.** `dg/test/cursor_index_reload.sql`: a cursor on an index,
`ALTER TABLE ... ADD FOREIGN KEY` on a table with rows, in a
transaction and in a savepoint that rolls back; the cursor reads
the rest, and a second cursor reads by the same index. It fails
without the fix with the error above.

### dg issue 48: savepoint rollback can delay a column store seal

**Closed 2026-12-20 (was P3).** Reproduced on `fc5fa384` and
`f6c5ad39`. A row inserted with
`ON CONFLICT` and rolled back to a savepoint can cause the
sealer to lose count of rows from later plain inserts. A full
row group can then stay in the delta store until another
insert or scan queues a seal.

**Reproduction.** Use a row group limit of 100 rows in sm3.

1. Insert one row with `tbl_insert_arbiter()` after a savepoint.
2. Roll back to the savepoint and commit the transaction.
3. Commit 99 rows with `tbl_insert()`.
4. Wait for the sealer to become idle.
5. Commit one more row with `tbl_insert()`.
6. Wait for the sealer to become idle and check the row groups.

The parent commit `f5d8e156` seals all 100 rows. On
`fc5fa384`, there are no sealed groups. A manual seal then
seals all 100 rows.

**Cause.** [Savepoint rollback][seal-rollback] leaves
`col_inserts` intact, and [commit][seal-count-commit] sends
that count to the sealer. The rolled-back row makes 99
committed rows reach the threshold. The sealer
[resets the count][seal-count-reset] when it queues the job.
The job finds too few rows, and the hundredth insert starts
the count at one.

A plain insert had the same fault, and so did the delete
markers that queue RG compaction.

**The fix.** The session keeps its counts by savepoint depth,
as it keeps its DDL (`counts_here()`, `merge_counts()` in
`sm/sm3/src/catalog`). A rollback drops the counts made since
the savepoint. A release gives them to the depth outside it.
A savepoint itself does no work, and a counted row compares
one more integer.

**Tests.** Each fails without the fix.

- `sm/sm3/test/test_colstore.cc`: a row rolled back, with
  `COMMIT` and with `COMMIT PREPARED`; nested savepoints, some
  released; and delete markers rolled back.
- `sm/rel/test/test_colstore_savepoint.rel`: the same for a
  plain insert and for delete markers.
- `dg/test/server.sh`: `ON CONFLICT` rows after a rolled back
  one queue the seal with no scan.
- `sm/sm1/mvcc` has no test, as sm1 knows no row groups.

**Coverage gap.** [The SQL test][seal-savepoint-sql] waits
one second before the final insert. An early job that starts
after that insert can seal a full row group and pass the
test. The file check also accepts a new row group directory
from any table. The sm3 and `rel` tests wait for the sealer.

[seal-rollback]: sm/sm3/src/catalog/session.cc#L532
[seal-count-commit]: sm/sm3/src/catalog/session.cc#L654
[seal-count-reset]: sm/sm3/src/colstore/sealer.cc#L465
[seal-savepoint-sql]: dg/test/server.sh#L2867

### dg issue 49: ANALYZE counts special values once per row group

**Closed 2026-12-20 (was P3), reproduced on `9eb4fc73`.**
The planner can use a
distinct count higher than the true count for a clustered
column that contains NaN or infinities.

**Reproduction.** Use the debug build with
`default_statistics_target = 20`. Bulk insert 100,000 rows
into a column store table with a `double precision` column.
For each consecutive set of 1,000 rows, repeat one finite
value, NaN, positive infinity and negative infinity. Use a
different finite value in each set. Run `ANALYZE`.
`pg_stats` reports 400 distinct values. `count(DISTINCT v)`
returns 103.

**Cause.** [The column group writer][stats-special] keeps
NaN and the infinities out of its minimum and maximum. Its
distinct count includes them. [The row group sum][stats-rg]
sees disjoint finite ranges and counts each special value
again in each row group.

**The fix.** `rg_distinct_of()` takes NaN and the infinities out of
each row group's count, as they are out of its range, and adds each
once, if any row group has it. The reproduction now gives 103.

**Tests.** `sm/sm3/test/test_colstore.cc`: 100 row groups, each with
one finite value, NaN, +infinity and -infinity, give 103, where
they gave 400.

[stats-special]: ty/src/chunk.cc#L728
[stats-rg]: sm/sm3/src/analyze/sample.cc#L383

### dg issue 50: ANALYZE overcounts values in overlapping row groups

**Closed 2026-12-20 (was P3), reproduced on `9eb4fc73`.**
A few overlapping
ranges can inflate the planner's distinct count for a
clustered column.

**Reproduction.** Use the debug build with
`default_statistics_target = 20`. Bulk insert 100,000 rows
into a column store table with an integer column. Repeat the
same 100 values in each of the first five sets of 1,000
rows. Give each of the remaining 95 sets one unique value
outside the first five sets' range. Run `ANALYZE`.
`pg_stats` reports 595 distinct values. `count(DISTINCT v)`
returns 195.

**Cause.** [The range walk][stats-range-walk] accepts up to
one overlap per 20 row groups. It adds the whole distinct
count of every accepted range and subtracts only shared
endpoints. Four overlaps pass the check in this example.

**The fix.** Ranges that overlap form a group, and a group counts as
its largest range: a floor, which never counts a value twice. The
rule of 1 overlap in 20 is gone. A column that is not clustered is
one group, with a low floor, and the sample's count stands. The
reproduction now gives 195.

**Tests.** `sm/sm3/test/test_colstore.cc`: five row groups of the same
100 values and 95 of one value each give 195, where they gave 595.

[stats-range-walk]: sm/sm3/src/analyze/sample.cc#L401

### dg issue 51: ANALYZE revisits row group metadata for each column

**Closed 2026-12-20 (was P3), found by inspection of `9eb4fc73`.**
[The distinct count pass][stats-rg-loop] calls
`rg_distinct_of()` for each column. For each live row group,
that call walks all column entries to locate the requested
one. A table with 1,000 columns and 1,000 live row groups
can require about a billion entry checks before sorting
the ranges. This pass also runs when the sample reads
every row and `ANALYZE` skips the metadata estimate.

**The fix.** `rg_distinct_of()` finds a column's CG in an RG's list by
binary search on its attnum, as the CGs are in attnum order. The pass
runs only if the sample cannot take every row.

**Tests.** `sm/sm3/test/test_colstore.cc`: a table with a dropped column
before the last one, where a column's position is not its place in the
list, still gets its floor (2,000 values, where the sample sees
1,008). The cost of the walk is not tested.

[stats-rg-loop]: sm/sm3/src/analyze/sample.cc#L465

### dg issue 52: a DELETE in the delta store can delay a seal

**Closed 2026-12-21 (was P3), reproduced 2026-12-20.** The count toward
a seal never goes down when a transaction deletes a row of the
delta store. The sealer can then start a seal too early, find
too few rows, and start its count again at 0. A full row group
stays in the delta store until a scan of it, or until about a
row group's worth of new rows. Query results are correct. This
is the fault of dg issue 48 without a rollback.

**Reproduction.** Use a row group limit of 100 rows in sm3.

1. Commit one row, then delete it and commit.
2. Commit 99 rows. The count is 100, and the seal's job finds
   99 rows.
3. Commit one more row, and wait for the sealer to become idle.
   100 rows are live, and there is no row group.

**The fix.** The job that finds too few rows puts them back into the
count, where it left 0. A delete does not take its row off the
count, and an update of a delta row does not add one, so the
delete is the only count that is too high. After two such jobs in a
row, the count also falls by a fifth of a row group. A table that
hovers under a full row group, with a delete and an insert in each
commit, is then read once for each fifth of a row group put in, not
at each commit. The cost: after two such jobs, the seal can start
up to a fifth of a row group of rows late. A job that follows a seal
does not count as one of the two.

**Tests.** `sm/sm3/test/test_colstore.cc`: the reproduction of this
issue seals at 100 live rows, where it did not; two deletes with
inserts, then 1 row, do not seal, and 20 more do.

### dg issue 53: ANALYZE undercounts a skewed column's values

**Open for a row store table (P3), where PostgreSQL has the same
error; fixed for a column store table on 2026-12-21. Measured
2026-12-20 on `f241c2e7`.** `ANALYZE` can
record far too few distinct values for a column where a few
values are common and many are rare. The planner then expects too
many rows for a value that is not in the list of common values.
Query results are correct.

**Reproduction.** Load 3,004,000 rows into a table, with a column
`floor(exp(ln(1e6) * random()))::int8`, and analyze it at target
100. Over 5 samples, in sm3:

| Table | Recorded | True |
| --- | --- | --- |
| column store | 23,229 to 23,873 | 446,713 |
| row store, no primary key | 23,304 to 24,177 | 446,713 |

**Cause.** The sample has 30,000 rows, and most rare values are
not in it. The estimator is PostgreSQL's
(`compute_scalar_stats()` in `sm/sm3/src/analyze/estimate.cc`),
so PostgreSQL has the same error: measured on 2026-12-21 below.
The floor from the RG keys does not help: the ranges of all RGs
overlap.

**Workaround.** A higher `default_statistics_target` for the
`ANALYZE` helps a row store table: see the measures below.

**Status.** Each row group of a column store table stores a
sketch of each column, and `ANALYZE` merges those of every row
group ([`sm/COLSTATS_PLAN.md`](sm/COLSTATS_PLAN.md)). At 300 row
groups it records 444,064 of 446,873 values. A row store table is
not changed.

**Measured 2026-12-21, before the fix**, on the data of the reproduction, 5
`ANALYZE` runs for each target. PostgreSQL 18.6 is `ext/pg18.6`,
the stock server. digres is `build/digres-release` for the column
store, and the same table for the row store:

| Target | PostgreSQL 18.6 | digres row store | digres column store |
| --- | --- | --- | --- |
| 100 | 23,299 to 23,776 | 23,613 to 23,990 | 217,236 to 225,133 |
| 300 | 51,394 to 52,806 | 51,327 to 52,276 | 216,520 to 220,732 |
| 1,000 | 117,431 to 118,176 | 118,053 to 118,641 | 218,070 to 224,142 |
| true | 446,201 | 446,439 | 446,845 |

- **A row store table has the error of PostgreSQL.** The two
  match at each target: the estimator is the same. The error is
  in the estimator, not in digres.
- **A higher target helps a row store table, slowly.** Ten times
  the sample, 1,000, gives 26% of the true count. The `ANALYZE`
  reads ten times the rows.
- **A higher target does not help a column store table.** The
  count stays at 220,000, about half of the true count, at each
  target: `ANALYZE` reads 100 RGs at most (`sample_rgs` in
  `sm/sm3/src/analyze/sample.cc`), and the sketch counts their
  values.

**What closes it.** No fix is designed for a row store table,
where the error is PostgreSQL's too. To decide: whether to accept
it and close this issue as won't fix, as for dg issues 44 and 92.

### dg issue 54: RELEASE can report success after sm aborts

**Closed 2026-12-20 (was P2), reproduced on `9ce3f53d`.** Some
errors make sm abort the whole transaction: a serialization
failure, a deadlock. Inside a savepoint, `ROLLBACK TO` and
`RELEASE SAVEPOINT` then reported success. The next `COMMIT`
failed with `could not commit: no active transaction`, SQLSTATE
`XX000`. No data was kept.

**Reproduction.** At REPEATABLE READ:

1. Update one row, then set savepoints `a` and `b`.
2. Update a row that another session has updated since. It fails
   with `40001`, and sm aborts the transaction.
3. `ROLLBACK TO b` and `RELEASE a` both succeeded.

**Cause.** `smstore_subabort()` logged a warning when sm could
not roll back, and SQL's block went on.
[The SQL release][seal-count-release] discarded sm's error.

**Not the allocation failure first reported.** That report made
[the count merge][seal-count-merge] fail an allocation, and
[the sm API guard][seal-count-guard] then aborts the
transaction. It needs an injected `std::bad_alloc`. When an
allocation really fails there, the new-handler of `sm1::attach`
ends the process first
([`sm/DESIGN.md`](sm/DESIGN.md#5-cross-level-decisions) §5). Both
were tested.

**The fix.** `ROLLBACK TO` asks sm whether the transaction can go
on, and `RELEASE` releases sm's savepoint while the
subtransaction can still fail. If sm refuses, the statement fails
with `40000`, with a hint to run the transaction again. The block
stays aborted, as it is in sm.

**Tests.** `dg/test/server.sh`: the reproduction, and an ordinary
error in a savepoint, after which `ROLLBACK TO`, `RELEASE` and
`COMMIT` succeed. No SQL reaches the error of `RELEASE` now, as
`ROLLBACK TO` fails first. It was checked once by hand, with the
check of `ROLLBACK TO` removed.

[seal-count-merge]: sm/sm3/src/catalog/session.cc#L67
[seal-count-guard]: sm/src/sm.cc#L178
[seal-count-release]: dg/src/backend/access/sm/smstore.c#L689

### dg issue 55: deep savepoints repeatedly merge the same seal counts

**Closed 2026-12-20 (was P3), found by inspection of `2d1806e0`.**
`merge_counts()` folds each depth into its immediate parent.
With one distinct table at depth zero and at each of 256
savepoints, a commit updates 32,896 map entries for 257 input
counts. An outer release can do the same work. A prepare
holds [the prepared counts mutex][seal-count-prepare]
during the merge.

**The fix.** `merge_counts()` finds the destination once: the
entry at depth d - 1, or the shallowest entry at depth d or
deeper, which then moves to d - 1. It adds each other entry to it
once, and drops them. The cost is the map entries of the inputs,
and not a sum of the sums at every level. `prepare()` takes the
counts before it holds the prepared counts mutex, so the lock is
held to store them only.

**Tests.** `sm/sm3/test/test_colstore.cc`: 257 entries, one for
each depth and each for a table of its own, merge with 512 map
updates, where the level-by-level merge made 65,792 (checked by a
simulation of the old code), and with the same sums. A gap in the
depths merges to the depth above. The test counts the updates
through the return value of `merge_counts()`; it measures no
time.

[seal-count-prepare]: sm/sm3/src/catalog/session.cc#L741

### dg issue 56: a larger ANALYZE sample can undercount clustered values

**Closed 2026-12-20 (was P3), reproduced on `f241c2e7`.** A row
budget that can hold the whole table can disable the metadata
estimate while the sampler still reads only 100 row groups.

**Reproduction.** On the debug build, load 200,000 rows
into an empty column store table. Set column `v` to
`g / 1000` for integer `g` from 0 through 199,999. Set
`default_statistics_target` to 1000 and run `ANALYZE`.
The table has 200 distinct values. `pg_stats` reports 100
on `f241c2e7` and 200 on its parent `2d1806e0`.

**Cause.** [The metadata pass][stats-budget] skips the count
when the budget covers the live rows. The row group draw
still caps the sample at 100 groups, so it misses half
the values in this table.

**The fix.** The pass is skipped only if the row budget covers
the live rows and every row group is read, which is at most 100:
`total > want || rgs.size() > sample_rgs`, where it was `total >
want`. The reproduction gives 200.

**Tests.** `sm/sm3/test/test_colstore.cc`: 200 row groups of 100
rows, analyzed at target 70, give 2,000 distinct values, where
they gave 1,000.

[stats-budget]: sm/sm3/src/analyze/sample.cc#L501

### dg issue 57: ANALYZE can count deleted values in overlapping ranges

**Closed 2026-12-20 (was P3), reproduced on `f241c2e7`.** The new
overlap rule can raise the distinct estimate for an unclustered
column using values that every row group has lost.

**Since 2026-12-21** a deleted value counts again until its row
group is compacted, at a fifth of its rows dead: the count is
from the sketch that the row group stored when it was written
([`sm/COLSTATS_PLAN.md`](sm/COLSTATS_PLAN.md) §5). This is
accepted.

**Reproduction.** In the debug build, load 120 row groups
of 1,000 rows each. In each group, put one row for each
value from 1 to 100, and 900 rows of value 0. Delete all
the nonzero rows. Set `default_statistics_target` to 10
and run `ANALYZE`. One distinct value remains.
`pg_stats` reports 101 on `f241c2e7` and 1 on its parent
`2d1806e0`.

**Cause.** [The overlap walk][stats-overlap-dead] uses the
largest row group's distinct count as a floor. That count
still includes dead rows, even after their markers fold.
The old overlap check left these ranges to the sample.

**The fix.** An RG's count is less its dead rows: each takes at
most one value, so what is left is a lower bound. A special value
is noted only from an RG with no dead rows. The reproduction
gives 1.

**Tests.** `sm/sm3/test/test_colstore.cc`: 120 row groups with a
tenth of their rows deleted, all the values but 0, give 1, where
they gave 11.

[stats-overlap-dead]: sm/sm3/src/analyze/sample.cc#L413

### dg issue 58: an index reload leaves its temporary form allocated

**Closed 2026-12-20 (was P3), found by inspection of
`43adcc75`.** Reloading an index held by a cursor leaves one
temporary `pg_index` form allocated until the session ends. The
SQL regression `dg/test/cursor_index_reload.sql` exercises this
reload.

**Cause.** [The sm index descriptor builder][index-form-alloc]
allocates `rd_index` directly in `CacheMemoryContext` and sets
`rd_indextuple` to null. The reload copies the flags and
destroys the temporary descriptor.
[The descriptor cleanup][index-form-free] frees
`rd_indextuple` when it exists and deletes `rd_indexcxt`.
The separate form is outside both. The same ownership
gap affects ordinary sm index cleanup.

**The fix.** `RelationBuildSmIndexDesc()` makes the index's own
context first, and allocates the `pg_index` form in it. Deleting
the context, as `RelationDestroyRelation()` does, frees the form,
and so does the reload, which destroys the temporary descriptor.

**Tests.** `pg_get_backend_memory_contexts()` reports memory
totals per context. For a one-column index, its `index info`
context used 680 bytes before the fix and 760 after it.
An earlier check of 400 reload attempts measured 7 KB of
cache growth in both builds. `dg/test/cursor_index_reload.sql`
passes.

[index-form-alloc]: dg/src/backend/utils/cache/relcache.c#L1823
[index-form-free]: dg/src/backend/utils/cache/relcache.c#L2870

### dg issue 59: one delete per row group can halve a distinct estimate

**Closed 2026-12-21 (was P3), reproduced on `e5709675`.** A
delete can make `ANALYZE` ignore a row group's distinct count
even when every live row still has the same value.

**Reproduction.** In the debug build, bulk load integers
from 0 to 199,999 as `id`, with `v = id / 1000`, into an
empty column store table. Delete rows where `id % 1000 = 0`.
Set `default_statistics_target` to 10 and run `ANALYZE`.
There are still 200 distinct values. `pg_stats` reports 100
on `e5709675` and 200 on `f241c2e7`.

**Cause.** [The dead-row deduction][stats-single-live] takes
one from each group's distinct count and skips the group
when the count reaches zero. In this case each group has
one finite value, no nulls and 999 live rows. Its original
count of one still holds. Without the metadata floor, the
sample counts only the 100 groups it reads.

**The fix.** A row group's count is less its dead rows, but never
below one when a live row is not null and the group has no
special value: that row has a finite value, and the count of one
still holds.

**Tests.** `sm/sm3/test/test_colstore.cc`: 200 row groups of 100
rows, each of its own value, with one row deleted from each, give
200 distinct values, where they gave 100.

[stats-single-live]: sm/sm3/src/analyze/sample.cc#L393

### dg issue 60: ROLLBACK TO can exhaust unused storage savepoints

**Closed 2026-12-21 (was P3), reproduced on `a9bf520f`.**
Rolling back to a savepoint that never used sm could fail,
because the rollback created storage savepoints for the entire
SQL stack. The fix of dg issue 54 (a savepoint that outlives
sm's transaction) caused it.

**Reproduction.** Begin a transaction and insert one row.
Set 257 nested savepoints without running another statement
that calls sm. Roll back to the deepest one. On `a9bf520f`,
this failed with `XX000` and reported that the savepoint stack
was full at 256. It succeeded on `b016b058`. A rollback to the
first savepoint still let the insert commit.

**Cause.** [The ROLLBACK TO check][savepoint-eager] called
`savepoints_begin()` to detect an ended storage transaction.
It also created marks for levels that never used storage.

**The fix.** The check calls `sm_stmt_advance()`. sm refuses it
in a transaction that has ended or is doomed, and it sets no
savepoint and takes no snapshot. A subtransaction gets its
savepoint at its first call into sm, as before dg issue 54.

**Tests.** `dg/test/server.sh` (`spdeep`): `ROLLBACK TO` the
deepest of 257 savepoints, with none of them in sm, and again
with sm's stack full. The test of dg issue 54 (`spgone`) still
passes.

[savepoint-eager]: dg/src/backend/access/sm/smstore.c#L813

### dg issue 61: COMMIT PREPARED can miss a transaction's seal counts

**Closed 2026-12-21 (was P3), reproduced on `a9bf520f` with a
controlled interleaving.** A resolver can commit a prepared
transaction before sm3 registers its seal counts. Its rows
commit, and the sealer misses the counts.

**Reproduction.** Prepare a transaction that inserted one
full row group's worth of rows. Pause the preparing session
after it merges its seal counts, just before it takes
`prepared_mu`. From another session, list the prepared
transactions and commit that GID. Then let prepare finish.
The sealer creates no row group. The count map still holds
an entry for the already resolved GID.

**Cause.** [Prepare][seal-count-publish] makes the GID visible
in sm1 before registering the counts in sm3.
[Commit prepared][seal-count-resolve] can find no counts
and return. Earlier code had a race between publishing
the GID and taking the mutex. The merge now runs within
that window.

**The fix.** `prepare()` merges the counts and puts them under
the GID before `sm1::prepare()` lists it, so a resolver that
commits the GID at once finds them. It puts none if the GID has
an entry already: that prepare fails with `SM_ERR_EXISTS` and
leaves the entry. If `sm1::prepare()` fails, it takes the counts
back, as the transaction is not prepared. The cost is one lookup
more, in a prepare that fails; a prepare that works does the same
work as before. Two sessions that prepare the same GID at once
are not covered: the coordinator gives each transaction its own
GID.

**Tests.** `sm/sm3/test/test_colstore.cc`: a resolver thread
commits each GID as soon as it is listed, with 100,000 counts to
merge in each prepare, to widen the window. Before the fix, no
row group was sealed and the map kept entries; now all 3,000
rows are sealed and none stays. A prepare that fails on a
GID in use leaves the counts of the other transaction.

[seal-count-publish]: sm/sm3/src/catalog/session.cc#L753
[seal-count-resolve]: sm/sm3/src/catalog/session.cc#L780

### dg issue 62: a prepare can lose the seal counts of a reused GID

**Closed 2026-12-21 (was P3), reproduced on `be1cc966` through
the sm3 API.** The transaction that reserves a global transaction
ID (GID) in sm1 can lose its column store counts in sm3. The
winning transaction commits. The sealer can miss a full row
group.

**Reproduction.** Set the row group size to 100. Insert 40
rows in session A and 100 in session B. Pause A's prepare
after [it registers its counts][gid-counts] and before it
calls sm1. Prepare B with the same GID. B succeeds and A
gets `SM_ERR_EXISTS`. Abort A and commit B by its GID.
No row group is sealed. On `3fe30591` this seals 100 rows.

Reuse after resolution also fails on both revisions. Prepare
60 rows with an on-commit callback that
prepares a second transaction of 40 rows under the same GID.
Both transactions commit, and no row group is sealed.

**Cause.** sm3 uses the GID as the identity of the counts.
A session can take the count slot while another session
reserves the GID in sm1. sm1 also [frees the GID][gid-release]
before sm3 removes the old transaction's counts.

**The fix.** `prepare()` no longer keeps the counts under the
GID. It hands sm1 a function with `sm1::on_commit()`, which holds
the counts. sm1 keeps the function with the prepared transaction,
and runs it when `COMMIT PREPARED` commits that transaction,
whatever the GID is by then. An abort drops it with the
transaction. The map by GID, and its mutex, are gone from the
catalog. The sm1 API is as it was.

**Tests.** `sm/sm3/test/test_colstore.cc`: a transaction that
prepares a second one under the same GID as it commits seals its
row group from the 60 and the 40 rows, where it sealed none. A
quick resolver, and a prepare that fails on a GID in use, pass as
for dg issue 61.

[gid-counts]: sm/sm3/src/catalog/session.cc#L773
[gid-release]: sm/sm1/src/xct.cc#L1415

### dg issue 63: a failed prepare keeps counts past savepoint rollback

**Closed 2026-12-21 (was P3), reproduced on `be1cc966` through
the sm3 API.** A rejected prepare can leave seal counts for
inserts that a subsequent savepoint rollback removes.

**Reproduction.** Set the row group size to 100. Set a
savepoint, insert 40 rows, then prepare with an empty GID.
The call returns `SM_ERR_INVALID`. Roll back to the savepoint
and commit. Commit 60 new rows, let the sealer finish, then
commit 40 more. No row group is sealed on `be1cc966`.
On `3fe30591`, the last commit seals all 100 rows.

**Cause.** [The prepare path][prepare-count-restore] merges
all counts into depth zero. On failure it restores the sum
at depth zero. Rollback drops counts at the savepoint depth
and deeper, so the 40 rows still count. The first 60 real
rows trigger a seal too early and reset the count. The job
has too few rows to seal, and the next 40 fall below the
threshold again.

**The fix.** `prepare()` takes the stack of counts as it is, and
puts it back if `sm1::prepare()` fails. It merges the stack when
the transaction commits, so a rollback to a savepoint after the
failure drops the counts it should.

**Tests.** `sm/sm3/test/test_colstore.cc`: a failed prepare with
an empty GID, a rollback to the savepoint and two later inserts
of 60 and 40 rows seal one row group, where they sealed none.

[prepare-count-restore]: sm/sm3/src/catalog/session.cc#L775

### dg issue 64: a stale row group range can halve a distinct estimate

**Closed 2026-12-21 (was P3), reproduced on `be1cc966` and
`dbcf28c9`.** A row group with one live value can hide the counts
of disjoint row groups when its original range spans them.

**Reproduction.** Load 201 row groups of 100 rows. Put 50
rows of value 0 and 50 of value 201 in the first group.
Give each of the other groups one value, from 1 to 200.
Delete the rows of value 0. Analyze at target 10 in sm3.
Of the 201 distinct live values, `be1cc966` estimates 100
and `3fe30591` estimates 200.

**Cause.** The fix for dg issue 59 keeps a count of one for
the first group. [The overlap walk][stats-stale-range] uses
its original bounds of 0 and 201, so every other range joins
its group. The floor then comes from the largest individual
count, which is one. The result comes from the sample of
100 groups.

**Partial fix.** `5bda594f` counts row groups with and without
deletes in separate lists. This gives 200 on the original
reproduction. Delete one row from each of the other 200 row
groups too. All 201 ranges now go into the stale list. The
wide range merges the other ranges again, and `dbcf28c9`
estimates 100 for the same 201 distinct values.

**Float regression in `8659d7e7`.** Use `float8` and put 49
zeros, 49 values of 201, and two NaNs in the first group.
Delete its zeros and one row from each other group. The new
finite row count retains the first group's range of 0 to 201.
That range joins all the other stale ranges. At target 10,
`eb3d18e5` estimates 100 of the 202 distinct live values.
The sampler on `178a2bcd` skips the wide range and gives 200.

**The fix.** `clustered_distinct()` chooses the ranges that are
apart from each other, with the most distinct values in all,
where it took each group of overlapping ranges as its largest.
Ranges that are apart hold values apart, stale ranges too, as a
stale range only has more room. The wide range loses to the 200
it spans. The split of the ranges into stale and fresh lists of
dg issue 66 is gone.

**Tests.** `sm/sm3/test/test_colstore.cc`: 201 row groups, with a
delete in each of them, give 200 distinct values at least, as they
do with the first one alone. The float8 version, with two NaNs in
the first group, gives 200 too, where it gave 100. The tests of
dg issues 57, 59, 66 and the older ones still pass.

[stats-stale-range]: sm/sm3/src/analyze/sample.cc#L375

### dg issue 65: one delete per row group can drop a float column's count

**Closed 2026-12-21 (was P3), measured 2026-12-21 with a
prototype on `be1cc966`; the code it names is unchanged on
`62bf22bd`.** After one delete in each row group (RG), `ANALYZE`
can record a third or less of the distinct values of a `float8`
column that has NaN or an infinity in each RG. Query results are
correct.

**Reproduction.** In sm3, load RGs of 10,000 rows into a column
store table. Give a `float8` column, in turn, the RG's number,
NaN, infinity and minus infinity. Delete the first row of each
RG. Analyze at target 100:

| RGs | True | Before the delete | After it |
| --- | --- | --- | --- |
| 300 | 304 | 303 | 104 |
| 1,000 | 1,004 | 1,003 | 104 |
| 3,000 | 3,004 | 3,003 | 103 to 104 |

**Cause.** [The floor from the RG keys][stats-special-dead] takes
the RG's dead rows off its distinct count. An RG here counts 4:
its number and the three special values, which leaves 1 when
they are taken off, and 0 less the dead row. The fix of dg
issue 59 keeps one value for an RG with a live row, but only if
the RG has no special value. A special value is noted only from
an RG with no dead row. So no RG adds to the floor, and the count
comes from the sample of 100 RGs.

**The fix.** The zonemap of a CG has three counts more: its rows
that are NaN, infinity and minus infinity (`ty_chunk_stats_t`,
written only when one is not 0, 12 bytes, behind a spare flag
bit). A CG of the old build has the flag and no count; it stays
as it was. `rg_distinct_of()` takes an RG to have a finite value
when its rows that are not null and not special are more than its
dead rows, and a special value when its rows of it are more than
its dead rows. The reproduction gives 303.

**Tests.** `sm/sm3/test/test_colstore.cc`: 300 RGs with NaN and
the infinities in each, and a delete from each, give 303 distinct
values, where they gave 103. `ty/test/test_chunk.cc`: the counts,
their round trip, and a chunk with the flags and no counts.

[stats-special-dead]: sm/sm3/src/analyze/sample.cc#L449

### dg issue 66: deleting from half the row groups halves a distinct estimate

**Closed 2026-12-21 (was P3), reproduced on `dbcf28c9`.** A
delete can lower the distinct estimate even when every row group
keeps its only value and the ranges are disjoint.

**Reproduction.** Load 200 row groups of 100 rows each.
Give each group a different constant value. Delete one row
from every other group and analyze at target 10. The value
set still has 200 members. The estimate falls from 200 to
100 on `dbcf28c9`. The sampler on `bd3dcf7c` gives 200
before and after the deletes.

**Cause.** [The metadata estimator][stats-mixed-ranges]
takes the greater of the fresh and stale counts. Each list
counts 100. The two lists cover disjoint values, so that
choice drops the other 100. The sample also sees just 100.

**The fix.** `rg_distinct_of()` leaves out a stale range that
overlaps a range of an RG with no dead row, and counts the rest,
stale and fresh, together. A stale range apart from every fresh
one has its own values, so it adds to the count. Each range left
out only drops what the count may lack, so the count is a floor.

**Tests.** `sm/sm3/test/test_colstore.cc`: 200 RGs with a delete
from every other one give 200 distinct values, where they gave
100. The tests of dg issues 57, 59 and 64 still pass.

[stats-mixed-ranges]: sm/sm3/src/analyze/sample.cc#L463

### dg issue 67: failed prepares accumulate commit callbacks

**Closed 2026-12-21 (was P3), reproduced on `dbcf28c9` through
the sm3 API.** Each failed prepare that leaves the transaction
active can add a callback that stays until the transaction ends.

**Reproduction.** Insert one column store row. In the same
transaction, try to prepare 1,024 times with an empty GID.
Every attempt returns `SM_ERR_INVALID`. The pending commit
callback count grows from zero to 1,024. Commit runs them all.

**Cause.** [The prepare path][prepare-callback] registers a
callback before calling sm1. On failure it takes back the
counts, but sm1 still owns the callback and its allocation.
A retry registers another callback.

**The fix.** A session keeps the counts its function holds, and
the savepoint depth the function was added at (`prepare_held`).
`prepare()` adds the function once to a transaction; a retry
fills it again. A rollback past its depth, and the next `begin`,
drop it with sm1's functions.

**Tests.** `sm/sm3/test/test_colstore.cc`: 50 failed prepares
leave one function on the transaction, where they left 50. A
prepare after a rollback to a savepoint that dropped the function
adds one again, and its counts seal a row group.

[prepare-callback]: sm/sm3/src/catalog/session.cc#L785

### dg issue 68: the proposed ANALYZE estimator can ignore a full sketch

**Closed 2026-12-21 (was P3), a design finding in `b44b04a8`.**
The proposed estimator could report a column as unique even when
the sketch had read every value and showed repeats.

**Reproduction.** In the debug build, load 100 row groups of
1,000 rows, with two rows per integer value, in row groups whose
ranges overlap. Analyze at target 1, with a seed whose sample of
300 rows sees no value twice. The estimator reports 100,000
distinct values. The table has 50,000.

**Cause.** The plan's count rules (`sm/COLANALYZE_PLAN.md` in
`b44b04a8`, §3.3) inferred
uniqueness from a sample with no repeats before they considered
the sketch from a full read.

**The fix.** When every row group was read, the sketch's count is
the count, and a sample with no repeat stays unique only if the
sketch counts nine tenths of the rows that are not null or more
(`compute_scalar_stats()` in `sm/sm3/src/analyze/estimate.cc`).

**Tests.** `sm/sm3/test/test_colstore.cc`, "ANALYZE's sketch of
every row counts values the sample saw once": it finds a seed
whose sample sees no repeat, and gets about 50,000. Without the
fix it gets 100,000.

### dg issue 69: the OLTP benchmark reports success after failed rounds

**Closed 2026-12-21 (was P3), reproduced on `c079d48e` with stub
commands.** The OLTP benchmark could report a median from fewer
rounds than requested and exit successfully. It discarded the
client error.

**Reproduction.** Run three rounds with stub `pgbench` output
of 10, 30 and 90 TPS. The driver reports a median of 30. Make
the second round fail with exit status 2 and no TPS line. The
driver prints 50, omits the error, and exits with status zero.
When every round fails, it exits zero with an empty table.

**Cause.** The workload pipeline keeps only
lines with TPS. Its status comes from `sed`. The surrounding
`echo` writes a record even without TPS. The report drops that
record and computes a median from what remains.

**The fix.** Each run of `pgbench` has a log of its own. A run
fails if `pgbench` does, even with a TPS line, as it prints one
when only some of its clients abort, or if it gives no TPS. The
first failed run stops the server and ends the driver with status
1: it names the run and its log, and prints no table.

**Tests.** `bench/suites/oltp/test/run_fails.sh`, with stubs: a failure
with no TPS, a failure with one, a success with none, and every
round failed. No suite runs it, as none runs the benchmark.

### dg issue 70: overlapping OLTP runs remove each other's data

**Closed 2026-12-21 (was P3), reproduced on `c079d48e` with stub
commands.** Two runs with different ports still shared one work
directory. The second run deleted the first run's data and logs.

**Reproduction.** Pause the first run while it loads the
database, after it creates its data directory. Put a marker
file in that directory. Start another run with a different
`PORT`. The second run replaces the data directory. The
marker disappears while the first driver is still running.

**Cause.** Startup removes `build/run` before
creating a new workspace. Every invocation uses this path.

**The fix.** The driver takes a lock on `build/lock` before it
removes anything, and a second run is refused. Two runs at once
would also slow each other, and measure that. The server holds
the lock too: one that a killed driver left keeps its data.

**Tests.** `bench/suites/oltp/test/run_fails.sh`: a second run at
another port, while the first waits in its load.

### dg issue 71: terminating the OLTP benchmark leaves its server running

**Closed 2026-12-21 (was P3), reproduced on `c079d48e` with stub
commands.** Terminating the benchmark driver could leave the
server and socket directory behind.

**Reproduction.** Pause a run during the load and send
`SIGTERM` to the benchmark driver. The driver exits. The
server process is still alive and the socket directory
still exists.

**Cause.** The driver starts a background
server. It calls `stop()` on the normal path and selected
errors. It has no signal or exit cleanup for the server
or its socket directory.

**The fix.** An exit trap stops `pgbench` and the server, waits
for them, and removes the socket directory. `SIGHUP`, `SIGINT`
and `SIGTERM` exit through it. `pgbench` runs in the background,
and the driver waits for it: bash holds a signal back until a
foreground command ends.

**Tests.** `bench/suites/oltp/test/run_fails.sh`: `SIGTERM` in the load,
and in a measured round. A real run of digres ended in 0.3 s.

### dg issue 72: ANALYZE drops the floor for columns with only special values

**Closed 2026-12-21 (was P3), reproduced on `eb3d18e5`.** The
metadata can prove that NaN and infinity are both live. `ANALYZE`
can still report one distinct value when its sample misses NaN.

**Reproduction.** In sm3, load 300 row groups of 100 rows
into a column store table. Use `float8` NaN for the second
group and positive infinity for the others. Analyze at
target 10 with seed 7. The estimate is one before and after
deleting the first row of every group. Two values are live.
The sampler on `178a2bcd` also estimates one.

**Cause.** [The metadata pass][stats-special-only] collects
the special values. It returns zero before adding them when
it has fewer than two finite ranges. This column has none.
After the deletes, each group still proves its special value
is present because its count of 100 exceeds one dead row.

**The fix.** `rg_distinct_of()` no longer returns 0 for fewer
than two ranges. The special values that the row groups prove
live are added to the count of the ranges, which can be 0.

**Tests.** `sm/sm3/test/test_colstore.cc`: 300 row groups of NaN
and infinity only, with a delete in each, give 2 distinct values,
where they gave 1.

[stats-special-only]: sm/sm3/src/analyze/sample.cc#L519

### dg issue 73: a wide fresh range can hide a stronger stale floor

**Closed 2026-12-21 (was P3), reproduced on `4a22bb16`.** A fresh
range that spans many stale ranges can discard their distinct
counts.

**Reproduction.** Load 201 row groups of 100 rows. Put 50
zeros and 50 values of 201 in the first group. Give the other
groups one value each, from 1 to 200. Delete one row from
each of the other groups and analyze at target 10. All 202
distinct values remain. After the deletes, `4a22bb16`
estimates 101. The sampler on `eb3d18e5` estimates 200.

**Cause.** [The mixed-range pass][stats-drop-stale] drops
every stale range that overlaps a fresh one. The first group
has a range from 0 to 201 but only two distinct values. It
causes the pass to drop all 200 stale single-value ranges.

**The fix.** The same as dg issue 64: a range is never dropped
for overlapping another. The 200 stale single values are apart,
and add up, where the wide range of two values adds nothing to
them.

**Tests.** `sm/sm3/test/test_colstore.cc`: 201 row groups, the
first with no dead row and 200 with one, give 200 distinct values
at least, where they gave 101.

[stats-drop-stale]: sm/sm3/src/analyze/sample.cc#L408

### dg issue 74: a rejected second prepare clears the first prepare's seal counts

**Closed 2026-12-21 (was P3), reproduced on `4a22bb16` through
the sm3 API.** A second prepare on the same session can remove
seal counts from the transaction it already prepared.

**Reproduction.** Attach a sealer with a row group size of
100, insert 100 rows, and prepare the transaction. Call
prepare again on the same session. It returns `SM_ERR_PREPARED`.
Commit the original by its GID from another session. The
transaction commits, but the sealer produces no row group.

**Cause.** [The prepare path][prepare-repeat] keeps the
shared vector after a successful prepare. The next call
writes the session's empty stack to that vector before sm1
rejects the call. The first transaction's callback now has
no counts to give the sealer.

**The fix.** `prepare()` lets go of the session's reference to
the counts when `sm1::prepare()` succeeds. The function of the
prepared transaction is the only holder.

**Tests.** `sm/sm3/test/test_colstore.cc`: a second prepare of a
prepared session fails, and COMMIT PREPARED of the first seals
its row group, where it sealed none.

[prepare-repeat]: sm/sm3/src/catalog/session.cc#L805

### dg issue 75: sm3 tests use system RocksDB headers

**Closed 2026-12-21 (was P2), confirmed on `4a22bb16` with a
compiler trace.** The new prepared-transaction test uses system
RocksDB headers while the test binary links the vendored RocksDB
library.

**Cause.** [The test][sm3-rocksdb-test] includes sm1's
internal `session.h`, which includes RocksDB headers.
The sm3 compiler command omits `ROCKSDB_INC`. On this
machine the compiler reads headers from `/usr/include`
for version 8.9.1 and the target links version 11.13.2.
Without system RocksDB headers, that include cannot resolve.

**The fix.** The test counts the functions of the transaction
with `prepare_held.use_count()`, a field of sm3's own
`session_t`, and no longer includes sm1's `session.h`.

**Tests.** The test of dg issue 67 builds without sm1's
internal header. Its check of the callback count has a gap
described in dg issue 83.

[sm3-rocksdb-test]: sm/sm3/test/test_colstore.cc#L11

### dg issue 76: one port override makes parallel dg stages collide

**Closed 2026-12-21 (was P3), confirmed after `0b1010b9`, and again on `671f58c7`.** A fixed
`DG_TEST_PORT` can make `make -C dg test` fail even when
its stages pass on their own.

**Cause.** [The stage runner][dg-stage-port] starts `server`,
`run`, `slt`, and `initdb` in parallel with the same environment.
They use `DG_TEST_PORT` for their TCP listeners. In a local
smoke test with separate data and socket directories, the
second server failed with `Address already in use`.

**After `3f65cba6`.** The four `server.sh` groups use offsets
from `DG_TEST_PORT`. `run`, `slt`, and `initdb` still use the
same port. `SERVER_SERIAL=1` also puts `server.sh` on that
port.

**Reproduction.** Run `DG_TEST_PORT=45200 make -C dg test`.
`run` fails in 12 s, as its server does not start, and `initdb`
fails too. The log of `run` says `could not bind IPv4 address
"127.0.0.1": Address already in use`.

**The fix.** `stages.sh` gives each stage a block of 10 ports of
its own, from `DG_TEST_PORT` plus 10 times the stage's place in its
list. The four groups of `server.sh` add their number to the port
of their stage. A stage that does not run, with `STORE` set, leaves
its place empty, so the ports do not depend on `STORE`.

**Tests.** The run above passes in each stage. With no
`DG_TEST_PORT`, each stage finds a free port, as before.

[dg-stage-port]: dg/test/stages.sh#L39

### dg issue 77: a standalone rel build can relink against stale sm objects

**Closed 2026-12-21 (was P2), reproduced on
`4a22bb16`.** A standalone rel test build can pair new ty code with an old `libsm.a` after
the column statistics layout changes.

**Reproduction.** Leave `sm/build/libsm.a` from before
`8659d7e7`. With the updated sources, run
`DEBUG=1 make -C sm/rel -j4 test`. It relinks against the
new libty and the old storage archive. The column store and
column store byte-limit tests segfault. Rebuild with
`DEBUG=1 make -C sm -j4 rel` and rerun. The suite passes.

**Cause.** [The rel link target][rel-stale-sm] rebuilds ty
through its make rule. It uses `libsm.a` as a file dependency
without asking the storage Makefile to refresh it.

**The fix.** [The rel Makefile][rel-stale-sm] now asks
`sm/Makefile` to refresh `build/libsm.a` before it links.
`sm/Makefile` passes `SM_LIB_FRESH=1`, as it has just built the
archive. A `BUILD` other than `../build` is not refreshed.

**Tests.** After a `touch` of an sm2 source, `make -C sm/rel`
rebuilds the archive and relinks. The rel suite passes on the
debug build.

[rel-stale-sm]: sm/rel/Makefile#L47

### dg issue 78: the parallel rel recipe splits temporary paths at spaces

**Closed 2026-12-21 (was P3), reproduced with the recipe from
`0b1010b9`.** A space in `TMPDIR` can hide test output and create stray
directories while the rel target reports success.

**Reproduction.** Run the recipe with `test_basic.rel` and
a temporary path named `data path`. It reports that all
tests passed, but `cat` reports missing log fragments. It
creates separate `data` and `path` directories. With a path
without spaces, the individual test result is printed.

**Cause.** [The parallel recipe][rel-space-path] quotes the
path for `mktemp` but leaves it unquoted in later commands
that create directories and print results.

**What closed it.** The recipe now quotes every use of the
per-test path. Checked with `TMPDIR` set to `data path`: the test
prints its own result, no stray directory appears, and the
directory is removed. A failing test keeps its directory, prints
`FAILED; kept` and ends the target with an error.

[rel-space-path]: sm/rel/Makefile#L73

### dg issue 79: the drift test's clustered check fails about one run in 40

**Closed 2026-12-21 (was P3), measured on `0b1010b9`.** The last
check of `dg/test/estimate_drift.sh` expected 10 to 40 rows for
`clust = 1500`, and could get 120. The stage then fails. Query
results are correct.

**Reproduction.** In sm3, load the test's 300,000 rows into a
column store table of the debug build, and analyze it at target
100 with 40 seeds. The value 1500 is one of the 100 most common
values in 1 of the 40, with the draw of rows before the read and
with the reservoir before it.

**Cause.** `clust = id / 20` has 15,001 values of 20 rows. A
sample of 300 rows of each row group read sees each value about 6
times, and the 100 values it sees most, 11 times or more, become
the most common values. The estimate of such a value is its
sample's share of the rows, about 120. `ANALYZE` takes a random
seed (`fresh_rng()` in `sm/sm3/src/analyze/analyze.cc`), so the
check fails at random.

**The fix.** The test asks for `clust = -1` and `r = -1`, which
no row has: such a value is never a common one, and is planned as
any other value is. In 150 runs of `ANALYZE`, `clust = -1` gave
19 each time, and `clust = 1500` gave 19 in 149 and 110 in one.

### dg issue 80: the drift test's last estimate can wait on a compaction

**Closed 2026-12-21 (was P3), seen on `c2c7b51b` with
`wip-colanalyze`, in a run of every suite at once.** The check
"after the last analyze" of `dg/test/estimate_drift.sh` expected
`bulk_col` to be estimated within 3% of its 44,800 rows, and got
63,200. It got
61,600 in the dg suite alone, on `c0870fd1` with
`wip-sketch-86-87`, whose stages run side by side. The test passed
nine runs of nine when run by itself. Query results are
correct.

**Cause.** `column_store_rows()` in
`dg/src/backend/access/sm/smstore.c` takes no less than four
fifths of the sealed rows, as a row group a fifth dead is
compacted. The test deletes six tenths of the rows, and reads the
estimate before the sealer compacts the row groups: 63,200 is four
fifths of 79,000 sealed rows. Under load, the sealer is late.

**The fix.** The test reads the estimate again for 30 seconds at
most, until it is within 8% of the rows, and scans the table each
time: a compaction that met a writer gives up, and a scan queues
it again. The checks before any delete keep their 3%: at 8%, the
estimate of 105,000 rows could stay at the 100,000 analyzed.

### dg issue 81: server.sh's open insert into tcolload can miss its wait

**Closed 2026-12-21 (was P3), seen on `c7bf88ab` with
`wip-colanalyze`, twice in runs of every suite at once.** The
check "an open insert into tcolload" of `dg/test/server.sh`
failed: a held session's insert of 20,000 rows printed `loaded`
after the 5 seconds that `held_wait` waited. The dg suite alone
passed. Query results are correct.

**Cause.** `held_wait` waited 50 times 0.1 seconds. The debug
build's insert of 20,000 rows into a column store table takes
longer when every suite runs at once.

**The fix.** `held_wait` waits 30 seconds at most. It returns as
soon as the line is there, so a run that passes is no slower.

### dg issue 82: an incremental debug build can mix optimization levels

**Closed 2026-12-21 (was P3), reproduced on `c2c7b51b`.** An existing debug
build can keep `-O0` objects after the switch to `-O1`.
The build report can show `-O1` for the mixed binary.

**Reproduction.** Keep the objects from a debug build before
`b496e85e` and run the normal build after pulling it. The
build recompiles `main.o` at `-O1` but keeps `costsize.o`,
whose DWARF producer still records `-O0`. `digres --build`
reports `-O1`. After building sq at `-O1`, asking for
`OPT="-O0 -g"` also leaves its up-to-date objects at `-O1`.

**Cause.** The [dg object rule][dg-opt-dep] and
[sq object rules][sq-opt-dep] have no dependency on the
effective compiler flags. dg reports flags compiled into
`main.o`, even when other objects keep the old flags.

**The fix.** dg and sq now write the effective compiler flags
to a stamp file, `build/obj/.flags` and `build/.flags`. The
file changes only when the flags change, and each object
depends on it. A switch of `OPT` compiles the objects again,
and a second build compiles none. The first build after the
change compiles every object once, as no stamp exists yet.

**Test.** sq: a build at `-O1`, at `-O0 -g`, and at `-O1`
again. The DWARF producer of an object followed each switch,
and a build after it compiled nothing. dg: the same switch on
`OPT`. `digres --build` and the producer of `costsize.o`
reported `-O0`, then `-O1`; the second build compiled only
`rocksdb_build.o`, which the link rule always compiles. The sq
and dg suites ran, as both Makefiles changed.

**What closes it.** Track the effective flags as build
dependencies. Verify an incremental switch in both directions
with debug assertions enabled.

[dg-opt-dep]: dg/Makefile#L263
[sq-opt-dep]: sq/Makefile#L102

### dg issue 83: the prepare retry test can pass with 50 callbacks

**Closed 2026-12-21 (was P3), reproduced on `c7bf88ab` with a
test mutation.** The retry test can miss the extra callbacks from dg issue 67.

**Reproduction.** In a separate copy of `session.cc`, make
`prepare()` register a new callback on every attempt again.
Run the existing test of 50 failed prepares. The transaction
holds 50 callbacks and the test still passes.

**Cause.** [The assertion][prepare-callback-test] counts
the owners of the session's latest shared vector. Each older
callback holds a different vector, so that assertion stays
at two when the transaction has 50 callbacks.

**What closed it.** `sm1::on_commit_count()` gives the number of
functions on the active transaction, for tests. The test checks
that it is 1 after 50 failed prepares. With `!s->prepare_held`
removed from `prepare()`, the test now fails: `50 == 1`.

[prepare-callback-test]: sm/sm3/test/test_colstore.cc#L3205

### dg issue 84: an invalid server test group can report success

**Closed 2026-12-21 (was P3), reproduced on `c7bf88ab`.** A group
that does not exist could make `server.sh` report a passing test
group.

**Reproduction.** Run `SERVER_GROUP=5 dg/test/server.sh`.
It ran the three checks shared by all groups, printed
`server: PASSED`, and exited with status zero. It ran no
group-specific check.

**Cause.** [The group filter][server-group-filter] did not
validate the group. It always keeps the common checks.

**The fix.** `server.sh` exits with status 2 for a `SERVER_GROUP`
that is not 1 to 4, before it makes a script or starts a server.

**Tests.** `dg/test/server.sh`, group 1: groups 5, 0, 12 and
`all` are refused, and make no script.

[server-group-filter]: dg/test/server.sh#L82

### dg issue 85: the grouped server suite can delete an active group's files

**Closed 2026-12-21 (was P3), reproduced with a copy of
`server.sh` from `c7bf88ab`.** Separate ports do not protect the work of an
active group when two invocations share the test root.

**Reproduction.** Pause a standalone group 1 after work
directory setup and mark its directory. Start the default
four-group run with a different port base. The marker is
gone while the standalone group is still running.

**Cause.** [The driver][server-group-work] deletes every
`build/test/serverN` directory and log before launching its
groups. The standalone run uses those same paths.

**What closed it.** `server.sh` rejects an overlapping run
before it removes files, as the issue allowed. It takes locks on
files in `build/test` with `flock -n`, so the run that starts
second fails at once, exit status 2, and leaves the other's files:
1. The driver holds the lock of all groups, exclusive.
2. A group or a serial run holds it shared, unless its driver
   does, and holds the lock of its own directory, exclusive.

Checked: with group 1 running, a driver and a second group 1 are
rejected, the marker file stays, and group 2 runs beside it. With
a driver running, a group, a second driver and a serial run are
rejected. The full driver passes.

[server-group-work]: dg/test/server.sh#L53

### dg issue 86: ANALYZE counts equal annexed values as distinct

**Closed 2026-12-21 (was P3), reproduced on `345f8e24`.** A
column store sketch can count separate copies of the same long value when
the row sample misses all the copies.

**Reproduction.** Load 30 row groups of 1,000 rows, with
the same short string in all rows but 40 of the first group.
Put the same 3,000-byte string in those 40 rows, outside the
sample's draw at target 1 and seed 7. The column has two
distinct values. `ANALYZE` estimates 41.

**Cause.** [The sketch][sketch-annex-pointers] hashes each
annex pointer. Each copy has its own pointer. The estimator
checks for wide values in the sampled rows, so it still uses
the sketch when those rows contain only short values.

**What closes it.** Count equal wide values equally, or
skip the sketch when it encounters an unresolved pointer.
Test equal annexed values that the sample does not keep.

**The fix.** A column with a value out of line in the rows read,
an annex pointer or a TOAST pointer, has no sketch, and keeps the
sample's count: 1 in the reproduction, where the sample sees one
of the two values. Each copy's pointer is its own, and reading
each value back costs an annex read for every long value of up to
100 RGs.

**Tests.** `sm/sm3/test/test_colstore.cc`: the reproduction gives
1, where it gave 41.

[sketch-annex-pointers]: sm/sm3/src/analyze/sample.cc#L491

### dg issue 87: a full ANALYZE sketch can lose a rare value

**Closed 2026-12-21 (was P3), reproduced on `345f8e24`.** The
estimator can keep the sampled distinct count when a sketch of every row
shows an extra value.

**Reproduction.** Load 30 row groups of 1,000 rows. Give
groups 2 to 30 the integer values 0 to 11. Give group 1
the value 0 except in its first row, which has value 12.
Analyze at target 10 with seed 7. The row sample misses
value 12. The table has 13 values and the estimate is 12.

**Cause.** [The estimator][sketch-confirmed-floor] treats a
known lower bound as exact when the sketch is at most 10%
above it. A whole-table sketch of 13 with a floor of 12
takes this path, even when the gap is real.

**What closes it.** Preserve evidence of extra values from
a full read. Test a column with a rare value outside the row
sample as well as a column whose sample sees every value.

**The fix.** A known count holds if the sketch is within three of
its standard errors of it: linear counting's for a small count,
0.15 at 12 values, and HyperLogLog's, 1.6%, for a large one. A
sketch past that saw other values, and gives the count.

**Tests.** `sm/sm3/test/test_colstore.cc`: the reproduction gives
13, where it gave 12. The test of overlapping row groups keeps
its exact 195, where the sketch says 200.

[sketch-confirmed-floor]: sm/sm3/src/analyze/estimate.cc#L255

### dg issue 88: the changed-test selector skips the Column Store sampler tests

**Closed 2026-12-21 (was P2), reproduced on `345f8e24`.** A change to the
Column Store sampler selects the row store tests and skips
the sm3 and rel tests for the sampler.

**Reproduction.** With `sm/sm3/src/analyze/sample.cc` as
the only changed path, run `./test.sh --changed`. The driver
selects `sm/sm3(row)`, `sm/rel(row)`, `aa` and `dg(row)`.
It passes `STORE=row` to sm3 and rel, which exclude
`test_colstore.cc` and `test_colanalyze.rel`.

**Cause.** [The selector][changed-store-path] treats
everything in sm3 outside the listed column store paths as
row store code. `sample.cc` serves both stores.

**The fix.** A path under `sm/sm3/src/analyze/` now selects
sm3, rel, aa and dg, each with both stores. Only the sampler
and the estimator are covered. Other sm3 code that both stores
share is not, and still selects the row store alone.

**Test.** With `sample.cc` as the only change, the selector
picks `sm/sm3`, `sm/rel`, `aa` and `dg`, each with both stores.
No suite ran: only `test.sh` changed.

[changed-store-path]: test.sh#L107

### dg issue 89: the test runner hangs when --store has no value

**Closed 2026-12-21 (was P3), reproduced on `345f8e24`.** `./test.sh --store`
loops in the argument parser before any tests start.

**Cause.** [The parser][store-option-shift] reads the missing
value and calls `shift 2` with one argument left. The failed
shift leaves the same option at the front of the list.

**The fix.** `test.sh` now prints "--store needs a value" and
exits 1 when `--store` is the last argument.

**Test.** `timeout 5 ./test.sh --store` exits 1 at once, where
it ran to the timeout (exit 124) before. `./test.sh sm --store`
exits 1 too. No suite ran: only `test.sh` changed.

[store-option-shift]: test.sh#L47

### dg issue 90: pgregress does not test the Column Store

**Open (P3, was P2), found on `5fde5272`.** `dg/test/pgregress`
runs the 231 ported PostgreSQL files on row store tables only. No
test of the Column Store runs the breadth of SQL that these
files cover.

**Cause.** A table is a Column Store table only through
`CREATE TABLE ... WITH (storage = columnar)`. No setting makes
it the default, and the ported files do not give the option.
PostgreSQL 18's expected output also does not fit a Column
Store table. Its `PRIMARY KEY`, `UNIQUE`, `FOREIGN KEY` and
`CREATE INDEX` are ignored with a warning
([`COLSTORE.md`](sm/COLSTORE.md#141-keys-indexes-and-constraints)
§14.1), so an error it expects does not come, and the warning
adds a line.

**What closes it.**
1. Add a setting `default_table_storage`, `row` or `columnar`,
   as PostgreSQL's `default_table_access_method` is. A
   `CREATE TABLE` with no `storage` option takes it.
2. Add a differential run to `pgregress.py`. It runs each file
   on digres twice, once on row store tables and once on Column
   Store tables, and compares the two outputs. It does not use
   PostgreSQL 18's output for the Column Store side.
3. Skip the known differences: the warnings, and the errors of
   a key that the Column Store ignores. Compare rows as sets,
   with the sort helper that the runner has.
4. Start with the files that are analytics: aggregates, joins,
   windows, subqueries, and the `select_*` files. Add the other
   files as their differences are named.
5. Tag the run `col` in `dg/test/stages.sh`, so that
   `./test.sh --store row` skips it. Add its paths to
   `--changed`.
6. Later, add a mixed run, with some tables in each store, for
   example the setup tables in the row store and the others in
   the Column Store.

**Cost.** About 1 to 2 minutes of CPU for the analytics files.
The setting is the only change to the server.

### dg issue 91: a queued seal can count the same committed rows twice

**Closed 2026-12-28 (was P3).** A seal job could count the same
rows in its scan and in the commit's count. The job then retried
early, and the next eligible seal came late.

**Cause.** A job clears the table's count, and sets a cut: a
commit's count with a `commit_ts` at or below the cut is dropped,
as the scan has its rows. The job set the cut to
`sm1::visible_ts()` before it took the table lock. A commit
that held the lock committed above the cut, and the scan saw its
rows after the wait, so the commit also counted them. With 96
live rows and two rows inserted under the exclusive table lock,
the sealer ran two jobs at 98 rows. It left all 100 rows in the
delta store after two more inserts.

**The fix.** [`tbl_seal()`][seal-scan-stmt] scans in a statement
of its own, after it takes the table lock. Before the scan,
[the sealer's hook][seal-at-scan] does three things in one hold
of the sealer's mutex:
1. It takes the scan's snapshot by the new
   [`sm1::stmt_snapshot()`][stmt-snapshot].
2. It clears the count.
3. It sets the cut to the snapshot.

A commit reports its count after it is visible. So a count that
arrives before the hold is of rows the scan sees, and a count
after it is compared with the scan's own snapshot. The window of
a few microseconds between the cut and the snapshot is gone too.
A job that fails before the lock now keeps the count.

**Tests.** A new `test_colstore.cc` test pauses the job before
its first attempt. It inserts two rows under the exclusive table
lock, waits until the job waits for the lock, and commits. It
failed on the old code, 3 runs of 3. A new `test_xct.cc` test
checks `sm1::stmt_snapshot()` at each isolation level. No mvcc or
`.rel` scenario, and no dg test, can pause the sealer's worker.

[seal-scan-stmt]: sm/sm3/src/table/table.cc#L2326
[seal-at-scan]: sm/sm3/src/colstore/sealer.cc#L185
[stmt-snapshot]: sm/sm1/src/xct.cc#L2018

### dg issue 92: a row lock can still make a seal lose its count

**Won't fix (P3), reproduced on `05b14517`.** A failed seal can
lose the count when the worker saw a full group but could
not lock enough rows to take it.

**Reproduction.** Queue a seal of 100 committed rows with
a row group size of 100. Hold an exclusive lock on one row
before the worker starts. Wait for the job to end, release
the lock, and commit one more row. The table has 101 live
rows and no row group seals.

**Cause.** `seal_rows()` sets `found` if the first scan sees
too few rows. [The later return][seal-lock-short] also says
the seal found too few rows, but leaves `found` at zero
when the build fell short after skipping a locked row.

**Why it stays.** A seal is best effort. It passes over a row
that is locked, or changed since the scan, and takes the next one.
With too few rows left, it takes none, and the table waits for the
next row group's worth of rows, or for a scan of the delta store
(`COLSTORE.md` §10.4). The delay is one row group of rows at most,
and the rows are read as those of a row store table meanwhile. A
count that keeps the lost seal would add a job at each commit while
the row stays locked, for a delay of bounded cost.

[seal-lock-short]: sm/sm3/src/table/table.cc#L2376

### dg issue 93: the SQL test summary overstates concurrent coverage

**Closed 2026-12-21 (was P3), reproduced on `05b14517` with stub
commands.** `run.sh` still reports eight sessions for all files after
five files moved to two concurrent sessions.

**Reproduction.** Run one `columnar.sql` fixture and one
ordinary SQL fixture. The first produces two thread outputs
and the second eight. The summary reports two files, alone
and in eight sessions.

**Cause.** [The success message][run-session-summary] uses
a fixed session count. The test loop now picks the count
by file name.

**What closed it.** The runner counts each file by the sessions
it ran in. The summary now says how many files ran in 8 sessions
and how many in 2. Checked with `STORE=col` (4 files, all in 2)
and `STORE=row` (64 in 8, 1 in 2).

[run-session-summary]: dg/test/run.sh#L164

### dg issue 94: the drift test accepts a larger row store estimate error

**Closed 2026-12-21 (was P3), confirmed on `e1a84f61` with a stub
estimate.** The final row store check allowed an 8% error after
`ANALYZE`. It used to allow 3%.

**Reproduction.** Return an estimate of 48,000 for
`bulk_row` after the last `ANALYZE`, with 44,800 live rows.
The new check accepts the 7.1% error on its first poll. The
prior check fails.

**Cause.** [Both final checks][drift-final-checks] use
`expect_settled`, which waits for Column Store row groups
to compact. The row store estimate has no row group floor.

**The fix.** The row store's final check is `expect_near` again,
within 3%. The Column Store's keeps the polling check, within 8%.

[drift-final-checks]: dg/test/estimate_drift.sh#L128

### dg issue 95: the OLTP benchmark can report success with zero rounds

**Closed 2026-12-21 (was P3), reproduced on `e1a84f61` with stub
commands.** The OLTP benchmark printed an empty median table and
exited with status 0 when the round count yielded no rounds.

**Reproduction.** Run `ROUNDS=0 bench/suites/oltp/run.sh pg` with
the stubs from `bench/suites/oltp/test/run_fails.sh`. The driver
loads the data, starts no measured workload, and prints a
table with no TPS values. `ROUNDS=typo` has the same result,
with an error from `seq` on stderr.

**Cause.** The round loop uses the output
of `seq` without checking its status. When that output is
empty, the reporting code accepts an empty results file.

**The fix.** Before it removes or starts anything, the driver
refuses a `ROUNDS` that is not a positive integer, a `CLIENTS`
that is not a list of them, and a system that is not `pg` or
`dg`. The report then has every measurement: each run gives one,
or ends the driver (dg issue 69).

**Tests.** `bench/suites/oltp/test/run_fails.sh`: each wrong setting has
a status that is not 0, starts no server, and keeps the data of
the run before.

### dg issue 96: a range of a clustered column is estimated badly

**Fixed 2027-01-01 (was P3): for a column store table on
2026-12-21, for a row store table with no primary key on
2026-12-25, and with one on 2027-01-01.** The planner's estimate
of a range could be far from the true rows, for a column that
grows with the row number.

**Reproduction.** Make a table of 3,000,000 rows with a column
that grows at a rate that changes every 10,000 rows. Run `ANALYZE`
at target 100, and `EXPLAIN` 60 ranges of 30,000 rows each. The
estimate over the true rows, for 5 runs of `ANALYZE`:

| System | 5th percentile | Median | 95th percentile |
| --- | --- | --- | --- |
| digres, column store, before the fix (`f414ac1b`) | 0.16 | 0.99 | 2.18 |
| digres, column store, fixed | 0.37 | 1.00 | 1.44 |
| digres, row store | 0.05 | 0.54 | 3.85 |
| PostgreSQL 18.6 | 0.40 | 1.02 | 1.48 |

**Cause.** `ANALYZE` of a column store table read 100 of the 300
row groups, and the others left gaps in the histogram. A row
store table had the same fault in another form. Its sample of
30,000 rows came from about 60 runs of 8 KB, so a histogram of
100 parts had gaps. PostgreSQL reads every page of a table of
this size.

**The fix.** Each row group stores 30 random rows, and `ANALYZE`
samples those of every row group
([`sm/COLSTATS_PLAN.md`](sm/COLSTATS_PLAN.md)). A row store's run
is now 512 bytes of rows, not 8 KB
([`sm/STATISTICS.md`](sm/STATISTICS.md#94-the-sample) §9.4).

**Measured** on 2026-12-25 on a release build, with
warm caches, with and without a primary key:

| Row store table | 5th percentile | Median | 95th percentile | `ANALYZE` |
| --- | --- | --- | --- | --- |
| no primary key, before | 0.11 | 0.48 | 2.95 | 20 ms |
| no primary key, fixed | 0.52 | 1.00 | 1.53 | 23 ms |
| primary key, before | 0.12 | 0.62 | 3.09 | 83 ms |
| primary key, fixed | 0.28 | 0.95 | 2.13 | 239 ms |

**The fix for a primary key.** A slot of a keyed table cannot be
shorter than a data block, so its sample has few slots, and slots
drawn at random leave gaps. Two changes close it, once the slots
became cheap to place (1.110):

1. The slots left are cut into equal parts, and one is drawn from
   each (`more_slots()` in
   [`sample.cc`](sm/sm3/src/analyze/sample.cc)).
2. The sample reads five times the rows it keeps, where it read
   three.

Measured on 2027-01-01 on a table made as in the reproduction,
with its own rates, 8 runs of `ANALYZE`, on a release build. The
digres rows are the median of 3 such measures:

| System | 5th percentile | Median | 95th percentile | `ANALYZE` |
| --- | --- | --- | --- | --- |
| primary key, before | 0.34 | 0.90 | 1.94 | 65 ms |
| primary key, fixed | 0.63 | 0.99 | 1.45 | 79 ms |
| PostgreSQL 18.6, which reads the whole table | 0.76 | 1.00 | 1.33 | 118 ms |

Even slots alone, at three times the rows, gave 0.58 and 1.60.
Random slots at ten times gave 0.55 and 1.64, in 100 ms.

**What stays.** The distinct values of such a column are still
far too low: 2,200 recorded of 30,000, in the same table. The
rows of one slot repeat the same few values
([`ROWSTORE_STATS_PLAN.md`](ROWSTORE_STATS_PLAN.md)).

**Tests.** `sm/sm3/test/test_colstore.cc`, "ANALYZE's histogram of
a clustered column has no gap", and the ranges of
`dg/test/estimate_drift.sh`. For a row store,
`sm/sm3/test/test_sample.cc`, "a sample without a primary key
leaves few gaps", "a keyed table's sample is spread evenly over
the table" and "more slots are spread evenly, and none is drawn
twice". rel and dg cannot express it: an `ANALYZE` there draws
from a new seed each time.
### dg issue 97: a failed seal retry can discard a commit's count later

**Closed 2026-12-25 (was P3).** After both attempts of a seal
job failed, a commit that reported its count later could lose
it. All 100 rows of a full row group stayed in the delta store.

**Cause.** The retry saved the first failed attempt's cut as the
cut to give back. The sealer then filtered a commit at or below
it, although no scan had covered that commit.

`seal_table()` now gives back the cut of the last scan that
ended. The test in `sm/sm3/test/test_colstore.cc` injects both
errors with `sealer_test_before_seal()`.

A count that arrives while the attempts are in flight can still
be lost. A later scan queues the seal again.

### dg issue 99: collecting row group stats can reject a wide bulk load

**Closed 2026-12-23 (was P2), reproduced on `95375b3b`.** A column
store bulk load failed when it stored a sample of a row whose values
fit in the column groups.

**Reproduction.** In a debug build, `COPY` 32 CSV rows into
an empty column store table with 40 text columns. Each field
has 1,800 bytes. The load fails at line 15 with `a row of 72242
bytes is longer than 65535`. The old build loads all 32 rows
and can read a projected column. A 36-column control loads
on both builds.

**Cause.** [The stats sample][rg-stats-sample] encoded every
selected row as a single sm2 tuple. Each value fits inline,
but the complete sample tuple exceeds the 65,535-byte limit.
The encoder error aborts the bulk load.

**Fix.** A stored row is its values, each one with a length of
2 bytes, as its CG holds it: at most 2,048 bytes, or its annex
pointer. `ANALYZE` reads them a column at a time, and copies each
value by reference to an aligned place
([`sm/COLSTATS_PLAN.md`](sm/COLSTATS_PLAN.md) §3.3).

**Tests.** `sm/sm3/test/test_colstore.cc`, "a bulk load of rows
too wide for a tuple stores them for ANALYZE" (it fails on the
old code at the first row group's flush), and "ANALYZE's sketch
counts an added column's missing value"; the 32 rows in
`dg/test/columnar_annex.sql`, and their `ANALYZE` in
`dg/test/estimate_drift.sh`.

[rg-stats-sample]: sm/sm3/src/colstore/colstore.cc#L516

### dg issue 100: FX grouping fails on a short text key stored out of line

**Closed 2026-12-23 (was P2), reproduced on `06f930ba` and
`631bc4a8`.** FX rejected `GROUP BY` on a `varchar(64)` key
after an insert put the key out of line in the delta store.

**Reproduction.** Make a column store table with a
`varchar(64)` column `k` and 35 text columns. Insert 1,000 rows
with the same 64-byte key and nulls in the other columns.
Run `ANALYZE`. Insert one row with a different 64-byte key
and 63 bytes in each text column. Now `SELECT k, count(*)
FROM t GROUP BY k` takes FX and fails with `a key of a
column store table is out of line`. The previous build
returns the two groups, as does grouping by `k || ''` on
the new build.

**Cause.** A wide delta row can put a short key in TOAST.
The planner checks the key's declared length, and the batch
passes the pointer to [the FX text reader][fx-text-toast].
The reader rejects it.

**Fix.** [The FX text reader][fx-text-toast] reads the value
of a key that is sm's TOAST pointer before it interns the key.
Only an out-of-line key costs a fetch. A sealed row needs no
fetch: the seal stores a value of at most 2,048 bytes in line.

**Tests.** `dg/test/fx_decimal.sh`, step 5: a load of 2,000
wide rows seals row groups, and 3 wide rows in the delta store
keep their key out of line. `GROUP BY k` is on FX and gives the
row store's groups. The step fails on the old code with the
error above. sm passes the pointer as it is documented, so no
sm test changes; no concurrency is involved, so no mvcc
scenario.

[fx-text-toast]: dg/src/backend/access/sm/fx_scan.c#L104

### dg issue 101: a decimal128 sum can fail before values cancel

**Closed 2026-12-25 (was P3).** A decimal128 sum in libfx could
report a range error for a result that fits in 36 digits. The
row order and the batch boundaries could change the result.

**Cause.** The grouped sum in fx tested the limit after each
add, and `tyvec_dec128_sum()` tested it after each batch.

The sum now keeps a carry past 128 bits, and fx tests the limit
on the final sum. The tests are in `fx/test/test_dec.cc` and
`ty/test/test_vec.cc`.

digres cannot reach this error. Its fx plans sum decimal64
values only, which hold at most 17 digits.

### dg issue 102: server.sh's lock_timeout restart check fails under load

**Fixed on 2026-12-25 (was P3), seen once on `312531cb`.** The
check "lock_timeout restarts for each wait of a statement" in
`dg/test/server.sh` failed in a run of dg's suite. The third
session's update got `canceling statement due to lock timeout`,
not `UPDATE 2`. Query results were correct.

**Cause.** The check had a margin of 0.8 s. `lock_timeout` was
2 s, and each wait was 1.2 s by `sleep`. It failed once, with 3
pgregress servers running; it was not reproduced.

**The fix.** `lock_timeout` is 4 s. The check polls
`pg_blocking_pids()` until the update waits for A, and then for
B. It commits each holder 2.5 s after that. A wait can be 1.5 s
late, less the time of one poll. A slow start of the third
session no longer shortens the first wait.

**Checked.** With B's commit 1 s later, the check passes. With
`statement_timeout` of 4 s, which does not restart, it fails.

### dg issue 103: a timeout in a bulk load's final sort gives sm's error

**Closed 2026-12-25 (was P3), seen on 2026-12-23 and
2026-12-25.** The check "statement_timeout ends a load" in
`dg/test/copy_alarm.sh` failed in runs of dg's suite. The `COPY`
got `could not end a bulk load: sort: interrupted`, not
`canceling statement due to statement timeout`. The load ended,
as it must: only the message was wrong.

**Cause.** A timeout that fires in the load's final sort ends the
sort with `SM_ERR_INTERRUPTED`. `smstore_load_end()` raised sm's
error at once. The other calls into sm go through `waiting()`,
which calls `CHECK_FOR_INTERRUPTS()` on that error, so PostgreSQL
raises the timeout's own error.

**The fix.** [`smstore_load_end()`][load-end] calls
`CHECK_FOR_INTERRUPTS()` when the load's end fails with
`SM_ERR_INTERRUPTED`, before it raises sm's error. It does not
call the end again, as `waiting()` would: the load is over.

**Tests.** `copy_alarm.sh` runs a `COPY` under a
`statement_timeout` at 8 points across the last half of the first
`COPY`'s time. Each one loads its rows, or ends with PostgreSQL's
timeout error and leaves the table empty. On the old code, 3 of
the 8 fell in the final sort and got sm's error. The scenario
reaches only dg: sm's error is right, and only dg turns it into
PostgreSQL's.

[load-end]: dg/src/backend/access/sm/smstore.c#L3438

### dg issue 104: copy_alarm.sh times its first COPY by the wall clock

**Closed 2026-12-25 (was P3), seen once, in the full suite
before 1.19's merge.** The check "a stale timer" in
`dg/test/copy_alarm.sh` failed 16 times in one run of dg's
suite, each time in a transaction, at `-939ms of -1770ms` and on
down. The time of the first `COPY` was negative.

**Cause.** The test timed the first `COPY` by `date +%s%N`, the
wall clock. The WSL2 clock can step back. The step made
`copy_ms` negative, and each value of `statement_timeout` derived
from it negative too. `SET` refuses a negative value. In a
transaction, that error aborts the block, so the `COPY` after it
fails.

**The fix.** The test [times the first `COPY`][ca-time] by the
first field of `/proc/uptime`, in hundredths of a second. A step
of the wall clock does not change it.

**Tests.** Group 4 of `server.sh` ran with a `date` on `PATH`
that steps back 3 s on every second call. The old test failed
"a stale timer" at `-1516ms of -2857ms` and on down; the fixed
test passed. Only dg runs this test.

[ca-time]: dg/test/copy_alarm.sh#L37

### dg issue 105: a kept size ages by the wall clock

**Closed 2026-12-28 (was P3), seen in several runs of the full
suite.** The check "a size taken again after 10 s" in
`dg/test/server.sh` failed now and then. The estimate after the
test's `pg_sleep(10.5)` was still the kept 40,000 rows, not
60,000.

**Cause.** A session keeps a table's size for `size_cache_age`,
10 s. [`kept_estimate()`][kept-est] ages it by
`GetCurrentTimestamp()`, the wall clock. The WSL2 clock steps
back about 3 s every 30 s, measured on 2026-12-20. `pg_sleep()`
also ends by the wall clock, so a step in the sleep only makes it
longer. A step after the size is kept and before the sleep
starts, in the insert of 20,000 rows, takes the step from the
size's age: the 10.5 s read as about 7.5 s, and the kept size
answers. A server whose clock steps back keeps a size longer than
10 s in the same way.

**The fix.** [`keep_estimate()`][kept-est] keeps the time of an
estimate by `sm_now_us()` of `sm_sys.h`, the monotonic clock, and
`kept_estimate()` ages it by the same clock. The check stays as
it is.

**Tests:** no test steps the wall clock back: that needs root or
libfaketime, and this machine has neither. The checks of
`server.sh` still cover a size kept for 10 s and one taken again
after it.

[kept-est]: dg/src/backend/access/sm/smstore.c#L7007

### dg issue 106: COPY FREEZE is refused where PostgreSQL takes it

**Closed 2026-12-26 (was P3).** dg refused each
`COPY ... (FREEZE)`, also where PostgreSQL takes it:

```sql
begin;
create table u (a int);
copy u from '/path/d.txt' (freeze);  -- PostgreSQL: COPY 3
-- dg: ERROR:  cannot perform COPY FREEZE because the table was
-- not created or truncated in the current subtransaction
```

`TRUNCATE` and then `COPY ... (FREEZE)` in one transaction failed
the same way. A load script that uses `FREEZE` failed on dg.

**Cause.** `CopyFrom()` kept PostgreSQL's checks: the table was
created or truncated in the current subtransaction, and no other
snapshot or portal is open. dg's relation cache never sets
`rd_createSubid` or `rd_newRelfilelocatorSubid`, so the first
check always failed.

**The fix.** [`CopyFrom()`][copy-freeze] takes `FREEZE` and
ignores it. In PostgreSQL it writes rows already frozen, and the
checks keep that from breaking MVCC. sm has no freezing: a `COPY`
into an empty table uses file mode with no option. So the checks
protect nothing in dg. The errors for a partitioned and a foreign
table stay. The cost: a `FREEZE` PostgreSQL refuses, as on a
table with rows, runs on dg.

**Tests.** `dg/test/copy_freeze.sql` loads with `FREEZE` into a
new table, after a `TRUNCATE` in a transaction and in a
savepoint, both rolled back, and into a table with rows.
pgregress's `copy2` is trimmed again: the three `FREEZE` loads
after a `TRUNCATE` in a transaction run, and the three that
PostgreSQL refuses are marked `--dg-differs`. Only dg can reach
it: sm has no `FREEZE`.

[copy-freeze]: dg/src/backend/commands/copyfrom.c#L746

### dg issue 107: six dg scripts wait 10 s for the server to start

**Closed 2026-12-26 (was P3), seen once, in the full suite before
dg issue 106's merge.** `dg/test/fx_decimal.sh` failed at its
start. The server log ended in `recovering database postgres`,
with no `ready to accept connections`. A rerun of dg's suite
passed.

**Cause.** The script waited 10 s for the server's ready line. sm
took 5.3 s to open `pg_global`, then went on to `postgres`, while
sm1's suite loaded the machine. The 10 s ran out first.
`estimate_drift.sh`, `fx_scan.sh`, `run.sh`, `isolation.sh` and
`slt.sh` waited 10 s too.

**The fix.** The six scripts [wait as `server_ready()`
does][fx-dec-ready] in `server.sh`: 30 s at most, and they stop
at once if the server exits.

**Tests.** `fx_decimal.sh` ran with a server started 12 s late:
the old script failed at 12 s, and the fixed one passed. With a
server that exits at once, the fixed script failed in 1 s, not
10 s. Only dg has these scripts.

[fx-dec-ready]: dg/test/fx_decimal.sh#L41

### dg issue 108: a TRUNCATE rolled back to a savepoint breaks the table

**Fixed 2026-12-29 (was P2)**, [`dg/WORKNOTE.md`](dg/WORKNOTE.md)
step 515. Found by a comparison with PostgreSQL 18.6 at
`2976420f`. After `ROLLBACK TO` undid a `TRUNCATE`, the next
statement on the table failed with `XX000`, "could not scan a
table: store N does not exist". It needed an `ACCESS EXCLUSIVE`
lock on the table from before the savepoint: an earlier
`TRUNCATE`, or `LOCK TABLE`. Row store and column store tables
both failed. The transaction aborted, and no row was lost. A
commit with no other use of the table kept the right rows.

**Reproduce:**

```sql
CREATE TABLE t (a int); INSERT INTO t VALUES (1), (2);
BEGIN;
LOCK TABLE t IN ACCESS EXCLUSIVE MODE;
SAVEPOINT x;
TRUNCATE t;
ROLLBACK TO x;
SELECT count(*) FROM t;   -- must be 2
```

**Cause.**

1. The lock opens an exclusive handle of the table, at the outer
   nesting level.
2. [`smstore_truncate()`][trunc-dg] finds that handle and uses
   it. `tbl_truncate()` moves it to the new store.
3. `ROLLBACK TO` drops the new store.
   [`close_subxact_tables()`][trunc-close] closes only the
   handles that the subtransaction opened, so this one stays, on
   a store that is gone.

With no exclusive lock before the savepoint, the handle is the
subtransaction's own, and it works.

**The fix.** `smstore_truncate()` gives the handle it truncates
the current nesting level, so the rollback closes it. The next
use opens one afresh. sm keeps the outer level's lock, so that
open does not wait. The cost is one assignment a `TRUNCATE`.

**Test.** `dg/test/truncate_savepoint.sql`, on both storages.
sm's own tests cannot show it: the fault was in digres's list of
handles.

[trunc-dg]: dg/src/backend/access/sm/smstore.c#L7990
[trunc-close]: dg/src/backend/access/sm/smstore.c#L586

### dg issue 109: date_part of an infinite date is an internal error

**Fixed 2026-12-30 (was P3). Found by an expression fuzzer
against PostgreSQL 18.6 at `2976420f`.**

```sql
SELECT date_part('hour', date 'infinity');
-- PostgreSQL: NULL. digres: XX000, function 0x... returned NULL
```

**Cause.** `date_part(text, date)` was an SQL function in
PostgreSQL. digres's `date_part_date()` called
`timestamp_part()` by `DirectFunctionCall2()`, which refuses a
NULL result. A field that rises and falls, such as the hour, day
or month, is NULL for an infinite timestamp.

**Fix.** `date_part_date()` calls `timestamp_part()` with a call
information of its own, and passes its NULL on. By reading, no
other function of `sql_bodies.c` drops a NULL result.

**Beside it.** `extract(year from date 'infinity')` is `Infinity`
in PostgreSQL. digres's `numeric` has no infinity, so it stays an
error. The error was "invalid input syntax for type numeric",
which named an input that the user did not write. It is "cannot
convert infinity to numeric" now, for a date, a timestamp and an
interval. `dg/UNSUPPORTED.md` lists the case.

**Test.** `dg/test/select_part_ops.sql`.

### dg issue 110: a tiny float cast to numeric is an overflow

**Fixed 2026-12-30 (was P3). Found by the same fuzzer at
`2976420f`.** A float with a digit past the 36th decimal place
could not be cast or assigned to `numeric`:

```sql
SELECT '1e-40'::float8::numeric(17,3);
-- PostgreSQL: 0.000. digres: 22003, value overflows numeric format
```

An `INSERT` of such a float into a `numeric` column failed too,
so one tiny measurement stopped a load. A float with 15 digits
failed from about 1e-22 down.

**Cause.** `ty_dec128_from_float()` read the float's text as it
reads a user's text, which may not have more than 36 places.

**Fix.** It rounds the places past 36 away, so a tiny float is
zero. Text and literals are still refused. The decision is in
`dg/DECIMAL.md` §2.4.

**Tests.** `test_decin.cc` in ty, whose recorded vectors had 12
such floats as errors, and `dg/test/select_decin_ops.sql`.

### dg issue 111: SET of a restricted parameter gives a wrong error

**Fixed 2026-12-30 (was P3), found by a comparison of privileges
with PostgreSQL 18.6 at `2976420f`.** A role that is not a
superuser ran `SET log_statement = 'none'` or `ALTER SYSTEM`.
digres refused, as it must, but with the wrong error:

```
0A000: relation 6243 cannot be opened: digres has no catalog tables
```

PostgreSQL gives `42501`, "permission denied to set parameter".
`RESET`, `set_config()`, a parameter of the connection, and
`has_parameter_privilege()` had the same wrong error.

**Cause.** `pg_parameter_aclcheck()` read `pg_parameter_acl`,
relation 6243, which digres does not have.

**Fix.** It reads no table. A superuser has each privilege, and
no other role has one. That is PostgreSQL's answer for a
parameter that no `GRANT` names. The errors are now the same as
those of PostgreSQL 18.6 for the same statements.

**What stays.** `GRANT` and `REVOKE ... ON PARAMETER` still fail
with the error above, as digres has no place to keep the grant.

**Test.** `dg/test/param_privs.sh`, where 13 checks fail on the
old code. sm and aa have no parameters of a session, so their
tests cannot express it.

### dg issue 112: ANALYZE fails when it names a table twice

**Fixed 2026-12-29 (was P3)**, [`dg/WORKNOTE.md`](dg/WORKNOTE.md)
step 518. Found while issue 1.36 (a cancel does not stop
`ANALYZE`) was fixed, and reproduced at `02b12d84`. PostgreSQL
18.6 analyzes the table twice, with no error.

```sql
ANALYZE t, t;
-- XX000: could not analyze a table: the row was already changed
-- by this statement
```

It failed in a transaction block too. Two `ANALYZE t` statements
in one block succeeded, and so did `VACUUM t, t`.

**Cause.** [`smstore_analyze()`][an-twice] analyzed all its
tables in one statement of sm. The second analyze wrote the
statistics rows that the first one wrote, and sm1 refuses a
second change of a row by one statement.

**The fix.** `smstore_analyze()` calls
`CommandCounterIncrement()` after each table the list names, so
each is a statement of sm's.

**Tests.** `dg/test/analyze_twice.sql`, for both kinds of store
and at each isolation level. Two statements of pgregress's
`vacuum` run again. `sm` cannot express it: it refuses the second
change by design.

[an-twice]: dg/src/backend/access/sm/smstore.c#L7807

### dg issue 113: VACUUM loses a cancel or a timeout

**Fixed 2026-12-29 (was P3)**, [`dg/WORKNOTE.md`](dg/WORKNOTE.md)
step 517. Found while issue 1.36 (a cancel does not stop
`ANALYZE`) was fixed. `VACUUM` of many tables went on to its end
after a `statement_timeout`. Then it succeeded, with no error:
the request was lost.

**Measured** before the fix, on the debug build, one run each:
40 tables of 20,000 rows, of about 200 bytes, in one `VACUUM`:

| `VACUUM` | digres | PostgreSQL 18.6 |
| --- | --- | --- |
| no timeout | 871 ms | 302 ms |
| `statement_timeout` of 60 ms | succeeds after 1016 ms | fails after 71 ms |

**Cause.** [`smstore_vacuum()`][vac-dg] did not call
`CHECK_FOR_INTERRUPTS()` between tables, nor after the last.
`sm_tbl_compact()` cannot be stopped inside a table either
([`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 516), which is not this
issue.

**The fix.** `smstore_vacuum()` calls `CHECK_FOR_INTERRUPTS()`
after each table, as `smstore_analyze()` does. The table in
progress still runs to its end.

**Test.** `dg/test/vacuum_timeout.sql` and `vacuum_timeout.sh`: a
`statement_timeout` fails a `VACUUM` of many tables, and of one.
`sm` and `sm/sm1/mvcc` cannot express it, as the check is
digres's.

[vac-dg]: dg/src/backend/access/sm/smstore.c#L7777

### dg issue 114: a column store row over 64 KB cannot be deleted

**Fixed 2026-12-30 (was P2), found 2026-12-29.** A row of a
column store table with more than 65,535 bytes in place could be
loaded and read. But `UPDATE`, `DELETE` and
`SELECT ... FOR UPDATE` of it failed while it was in a row group,
and so did a `DELETE` of the whole table. `ALTER COLUMN ... TYPE`
and `SET NOT NULL` failed too.

- It takes more than 31 values near 2,048 bytes in one row. A
  longer value is in the annex, and counts as 31 bytes.

**Cause.** Each of them read the row as one sm2 tuple, which
holds at most 65,535 bytes.

**Fix.** Each reads the row's datums
([`COLSTORE.md`](sm/COLSTORE.md#123-a-row-of-an-rg-as-datums)
§12.3):

- A read by `_id` into a pin, and the old row of a write, are a
  copy of the row's datums that the pin owns.
- digres fetches, locks, updates and deletes by the pin. The
  reads of a row store table are as before.

**Tests.** `test_colstore.cc` in sm3, `test_colwide.rel`,
`dg/test/columnar_wide.sql`, and `dg/test/columnar_wide_lock.sh`
for two sessions. `sm/sm1/mvcc` cannot express it: sm1 has no
columns.

### dg issue 115: TRUNCATE of a cached view or index aborts the server

**Fixed 2026-12-30 (was P2), found by reading at `c5c2f913`.**
`TRUNCATE` of a view or an index that was in the session's
relcache ended a debug server with `SIGABRT`. PostgreSQL 18.6
reports `42809`, `"..." is not a table`.

**Cause.** `truncate_in_sm()` resolved each name with no lock,
and opened the relation before it looked at its kind.
`relation_open()` asserts that the caller holds a lock.

**Fix.** It resolves each name as PostgreSQL does: check the kind
and the privilege, then take the lock exclusive, and only then
open it. A table that `CASCADE` adds is locked the same way, at
its first open.

- 20 other commands were tried on a cached view, index and
  sequence. None ended the server.
- The issue also expected two `TRUNCATE`s at once to deadlock. 4
  sessions did not, before or after the change. They fail in
  another way: dg issue 116.

**Tests.** `dg/test/truncate_kinds.sql`. Its messages are the
same as PostgreSQL 18.6's. sm has no view or index to truncate by
name, so its layers cannot express it.

### dg issue 116: a TRUNCATE that waits for another fails

**Fixed 2026-12-30 (was P2).** A `TRUNCATE` or a `DROP TABLE`
that waited for another session's `TRUNCATE` of the table failed
when that one committed. PostgreSQL runs it.

```sql
-- A:
BEGIN; TRUNCATE t;
-- B, which waits:
TRUNCATE t;
-- A:
COMMIT;
-- B: ERROR: could not truncate a table: key was changed by a
-- transaction that committed after this one began;
-- sm1_read_latest it first
```

**Cause.** A `TRUNCATE` gives the table a new store. So B drops a
store that is newer than its snapshot. At READ COMMITTED, sm1
lets a transaction delete such a row only after a read of its
newest version. `sm1::rmstore()` deleted the store's catalog row
without that read.

**Fix.** When the delete fails so, `rmstore()` reads the newest
version under the row's lock, and deletes it again. If another
transaction dropped the store, the error stands: the scenario
`b32` (two drops of one store) is unchanged. A drop that did not
wait does no new work.

- An `ALTER TABLE` that writes every row again also drops the old
  store. It works after the wait too.
- **What remains**: at REPEATABLE READ and SERIALIZABLE, B still
  fails, with a conflict, as first-committer-wins has it.
  PostgreSQL runs the `TRUNCATE` there.

**Tests.** `sm/sm1/test/test_access.cc`,
`sm/rel/test/test_truncate.rel` and `dg/test/truncate_wait.sh`.
The scenarios in `sm/sm1/mvcc` name one store, made before they
start, so they cannot express it.

### dg issue 117: a DROP SEQUENCE fails another session's statement

**Fixed 2026-12-30 (was P3).** A `CREATE TABLE` with a primary
key failed with `could not read a sequence: no error`, when
another session dropped a sequence at that moment.

**Cause.** The statement lists the relations with no lock. For
each sequence it finds the oid, and then reads the definition.
`sm_cat_sequence_def()` returns 1 for a sequence dropped between
the two. `add_sequence()` took that for an error, but sm set
none. `sequence_owner_table()` had the same test.

**Fix.** `read_sequence_def()` returns false for a sequence that
is gone, and both callers go on without it. Only -1 is an error.

**Tests.** None that stays. A debugger held a `CREATE TABLE`
between the two reads while another session dropped the sequence:
it failed before the fix, and works after it. A stress of 8
sessions for 10 seconds did not meet the race once, so it would
prove nothing.

### dg issue 118: LOCK TABLE of a view says it does not exist

**Fixed 2026-12-30 (was P3).** PostgreSQL locks the view, and
each table and view that its query reads, in the same mode.

```sql
CREATE TABLE t (a int);
CREATE VIEW v AS SELECT a FROM t;
BEGIN; LOCK TABLE v;
-- ERROR: relation "v" does not exist
```

**Cause.** `LockTableCommand()` gave each user relation to
`smstore_lock_table()`, which opened a table in sm. A view is
none. PostgreSQL's `LockViewRecurse()` was never reached.

**Fix.** `smstore_lock_table()` locks a view too, and
`LockViewRecurse()` runs for it. The walk reads each name from sm
with no lock, as `NOWAIT` must not wait (dg issue 119).

- **What remains**: a view that reads a system catalog is
  refused, as a `LOCK TABLE` of the catalog itself is.

**Tests.** `dg/test/lock_view.sh`, and 11 statements of
PostgreSQL's `lock.sql`, whose output is the same. sm has no
`LOCK TABLE`, so its layers cannot express it.

### dg issue 119: the name of a locked table waits for the lock

**Fixed 2026-12-30 (was P3).** A session that printed the name of
a table by its oid waited while another session held the table
exclusively. PostgreSQL prints it at once.

```sql
-- A:
BEGIN; LOCK TABLE u;
-- B, a new session, which waited (16385 is u's oid):
SELECT 16385::regclass;
```

**Cause.** `RelationGetClassForm()` built the relation's
descriptor if the session had none. The build takes sm's lock IS.
Each lookup by oid goes through it: `get_rel_name()`,
`get_rel_relkind()`, `get_rel_namespace()` and more.

**Fix.** With no valid descriptor, it reads the name, the schema
and the kind from sm's catalog, with no lock, and builds none.
With one, nothing changes.

- `LOCK TABLE ... NOWAIT` took the lock before it checked the
  privilege, to keep that check from a wait. It checks first now,
  as PostgreSQL does.
- The cost, on the debug build, for 400 tables never opened: the
  first query takes 4.4 ms, from 5.3, and a repeat 3.6 ms, from
  2.2. A repeat found the descriptors that the first one built.

**Tests.** `dg/test/name_lookup.sh`. sm's own lookups took no
lock before, so its layers have nothing to test.

### dg issue 120: a new session knows no index by its oid

**Fixed 2026-12-30 (was P3).** An index's oid printed as a
number, and `pg_get_indexdef()` of it was null, in a session that
had not used the index's table. PostgreSQL gives the name and the
definition.

```sql
CREATE TABLE t (a int); CREATE INDEX i ON t (a);
-- A new session; 16385 is i's oid:
SELECT 16385::regclass, pg_get_indexdef(16385);
-- It gave 16385 and null.
```

**Cause.** sm keeps an index in its table's record. digres found
the table of an index only in a map of the thread's own, which
has the tables that the thread has met.

**Fix.** sm3's catalog keeps the table of each index by the
index's oid, and `sm_cat_index_table()` reads it with no lock.
`smstore_find_index_table()` asks it for an oid that the thread's
map does not have.

- The lock of a table or a view, which is on every query's path,
  asks nothing new. Only an oid that is neither one asks.
- The map in sm takes about 40 bytes for each index.
- A query of `pg_class` on one index no longer lists every
  relation to find it.

**Tests.** `test_overlay.cc`, `test_temp.cc` and `test_ddl.cc` in
sm3, and `dg/test/name_lookup.sh`. 14 lookups of an index by its
oid gave the same as PostgreSQL 18.6.

### dg issue 121: a write reports no row, but is done, over a new TOAST value

**Fixed 2026-12-30 (was P1).** Session B is at READ COMMITTED. A
commits a long value, which goes to TOAST, after B's transaction
began. Then B's statement on that row went wrong:

- **`DELETE 0`, or `UPDATE 0`, and `RETURNING` gave no row, but
  the row was deleted, or updated**;
- **`INSERT ... ON CONFLICT DO UPDATE` stopped the server** with
  a segmentation fault;
- a read of the value, `SELECT ... FOR UPDATE` too, failed with
  `could not read a value stored out of line`.

```sql
CREATE TABLE t (id int PRIMARY KEY, b text);
INSERT INTO t VALUES (2, 'x');
-- A:
BEGIN; UPDATE t SET b = (SELECT string_agg(md5(g::text), '')
  FROM generate_series(1, 200) g) WHERE id = 2;
-- B, which waits: DELETE FROM t WHERE id = 2;
-- A: COMMIT;
-- B printed DELETE 0. The row was gone.
```

**Cause.** B works on the row's newest version, whose chunks are
newer than B's snapshot.

1. sm wrote the row, and then erased its chunks with
   `sm1::erase`. sm1 refused with `SM_ERR_UPDATED`, as for a row
   that B has not read again.
2. digres took the code for the row's own, so the executor locked
   the row and tried again. It found its own write, and passed
   over the row. `ON CONFLICT` has no old row to try with.
3. `toast_read()` looked for the chunks at the snapshot alone.

**What closed it.** `sm1::erase_owned` erases a key of a row that
the transaction has just written, with no second judgement. A
fetch that finds nothing at the snapshot reads what was committed
since ([`sm/TOAST.md`](sm/TOAST.md) §2.9). Tests:
`dg/test/toast_latest.sh`, `sm/rel/test/test_toast.rel`, and unit
tests of sm1 and sm2.

### dg issue 122: `smstore_relation_now()` misreports a dropped table as a view

**Fixed 2026-12-30 (was P3). Found by reading at `42afa886`,
reproduced on `6309bb4a`.** A lookup by oid of a table that the
session has no descriptor of could give a view's kind, if another
session dropped the table meanwhile. A `TRUNCATE` by a role with
no privilege then failed with `"kt" is not a table`: 13 times in
20 s, with one session that made and dropped the table, and three
that tried to empty it.

**Cause.** [`smstore_relation_now()`][rel-now] read the name, and
then asked sm a second time to choose between a table and a view.
A `DROP` could commit between the two. An error of the second
call also read as a view.

**Fix.** The lookup that finds the name says the kind, and the
index's table, which `RelationGetClassForm()` looked up twice. An
error of sm is raised.

**Test.** `dg/test/name_lookup.sh` runs that race for 5 s. The
code before the fix failed such a run three times of three. sm's
tests cannot express it, as sm answers each call correctly.

[rel-now]: dg/src/backend/access/sm/smstore.c

### dg issue 123: `SELECT ... FOR KEY SHARE` fails over a replaced TOAST value

**Fixed 2026-12-30 (was P2). Found by reading at `9803fa9c`,
reproduced there in a row store and a column store table.** At
READ COMMITTED, `SELECT ... FOR KEY SHARE` could fail with
`could not read a value stored out of line: toast: datum N is not
there`, if two updates replaced the value during the statement.

1. B's statement takes its snapshot.
2. A gives the row a long value, `D1`, and commits.
3. B locks the row in KEY SHARE, and takes its newest version,
   which has a pointer to `D1`.
4. C replaces `D1`, and commits. KEY SHARE does not stop an
   update that keeps the row's key.
5. B reads `D1`. It was not there at the snapshot, and it was
   erased in the newest state.

**What closed it.** A fetch that finds no chunk at the snapshot
reads the version that was committed after it, erased since or
not (`sm1::read_unseen`, [`sm/TOAST.md`](sm/TOAST.md) §2.9). GC
keeps that version while B's snapshot is held. Tests:
`dg/test/toast_latest.sh`, and unit tests of sm1 and sm2. A
script of rel cannot express it, as its read fetches the values
at once.

### dg issue 124: a waiting UPDATE can still miss a new TOAST value

**Fixed 2026-12-30 (was P1), reproduced at `70f41656`.** This is
the case of dg issue 121, which its fix did not close in full. At
READ COMMITTED, B's `UPDATE` waits for A, which gives the row a
value of 64,000 bytes. After A committed, B could fail with
`could not read a value stored out of line: toast: datum N is not
there`. In a loop of this case with 8 workers for 45 s, 68 of
1,609 runs failed. `dg/test/toast_latest.sh` failed once in a full
run.

**Cause.** The leader of a commit batch (`lead_batch()`) did two
things in the wrong order:

1. It moved A's xid to the commit cache, and woke the writers that
   waited for the xid.
2. It raised `visible_ts` past A's commit.

B could go on between the two. It read the row's newest version by
the xid's status, and then looked for the chunks at `visible_ts`,
which did not have them yet.

**What closed it.** The leader does both in one hold of `txn_mu`,
which each lookup of an xid takes, and wakes the writers after it
([`sm/XCTMGR.md`](sm/XCTMGR.md) §8.2). Test:
`sm/sm1/test/test_groupsync.cc`, "a commit that has a status is
visible". The case needs two threads in a race, so the scripts of
mvcc and rel cannot express it.

### dg issue 125: `TRUNCATE` that loses a race to `DROP` gives an internal error

**Fixed 2026-12-30 (was P3). Reproduced at `6309bb4a`.** A
statement that finds a table by its name, and then checks it by
oid before it locks it, failed with `cache lookup failed for
relation N` if another session dropped the table between the two.
That is an internal error (`XX000`).

**Seen.** One session made and dropped a table, and three sent
the statement, for 5 s, as a role with no privilege. PostgreSQL
18.6 gives no such error in 4 s of any of them.

| Statement | internal errors before | after |
| --- | --: | --: |
| `TRUNCATE` | 477 | 0 |
| `CREATE INDEX` | 464 | 0 |
| `LOCK TABLE` | 5 | 0 |
| `ALTER TABLE` | 2 | 0 |

`ALTER TABLE ... RENAME`, `DROP TABLE` and `SELECT` gave none
before either.

**Cause.** sm's catalog is read as last committed at each call.
PostgreSQL's checks take it that a name just found has its row of
`pg_class`.

**Fix.**

- The checks of `TRUNCATE` and `CREATE INDEX` return if the table
  is gone. The name is looked up again after the lock, and the
  error is `relation "kt" does not exist`.
- The check of `LOCK TABLE` reads the kind and the persistence in
  one lookup, not two.
- `object_ownercheck()` of a relation that is gone says `relation
  with OID N does not exist` (`42P01`), as PostgreSQL's check of
  a privilege does. A few statements a race still get this one.

**Test.** `dg/test/name_lookup.sh`, in the race of dg issue 122.
sm's tests cannot express it, as the checks are dg's.

### dg issue 126: DDL of one table from two sessions is a deadlock

**Fixed 2026-12-30 (was P3, but it is P2: it needs no `DROP`).
Reproduced at `2056aa51`.** Two sessions that each made an index
on one table, or altered it, could fail with `deadlock detected`.
A restore with several jobs does that. PostgreSQL 18.6 gives
none.

**Seen.** Three sessions, with 60 statements each:

| Statement | failed before | after |
| --- | --: | --: |
| `CREATE INDEX` on one table | 157 of 180 | 0 |
| `ALTER TABLE ... ADD COLUMN` of one table | 49 of 180 | 0 |
| `ADD FOREIGN KEY` to one table, from three (40 each) | 1 of 120 | 0 |

Beside a `DROP` of the table, `ALTER TABLE` also failed with
`could not open relation with OID N` (`XX000`).

**Cause.** sm's DDL ends with the table's lock X. The session
read the table before that under IS: `CREATE INDEX` looked it up
so, and `ALTER TABLE` built its descriptor so. Two sessions that
hold IS and ask for X wait for each other.

**Fix.** The lookup takes the lock.

- `ALTER TABLE` takes X, after the check of the owner.
- `CREATE INDEX` takes SIX, which one session holds at a time. A
  column store table makes no index, so its `CREATE INDEX` does
  not wait for a reader.
- `ADD FOREIGN KEY` takes X on the table it refers to, as sm did
  later. The rows were checked under both locks before too.

**What changed for a user.** `ADD COLUMN ... NOT NULL` with no
default waits for a table in use, as in PostgreSQL. It was
refused at once, with `could not obtain lock on relation`.

**What stays.** `VALIDATE CONSTRAINT` of a foreign key checks the
rows under IS, so that others can write, and then takes X. So two
at once on one table can still be a deadlock. By reading alone.

**Test.** `dg/test/ddl_deadlock.sh`, which fails on the code
before the fix for each of the three. sm's tests cannot express
it, as the weaker lock was dg's.

### dg issue 127: `RENAME` and `DROP` lock a table before they check its owner

**Fixed 2026-12-30 (was P2, but it is P3). Reproduced at
`84a961cb`.** A role that does not own a table could wait for its
lock X with `ALTER TABLE ... RENAME` or `DROP TABLE`, and was
refused only once it had the lock. PostgreSQL refuses it at once.

**Seen.** One session read `o`, and the view `v` on it, in a
transaction. Another, a role with no privilege, with a
`statement_timeout` of 0.8 s, got the timeout from each of:

- `ALTER TABLE` or `ALTER VIEW ... RENAME` of the relation, a
  column or a constraint;
- `DROP TABLE` and `DROP VIEW`, also of a name of another kind.

**Not so.** This issue first said that every new reader waits
behind such a role. That is wrong: sm1 keeps no queue
([`LOCKMGR.md`](sm/LOCKMGR.md)), and a reader and a writer that
came next went on at once.

**Fix.** The checks are the lookup's callback, which comes before
the lock. A `RENAME` has PostgreSQL's
`RangeVarCallbackOwnsRelation()`, as `ALTER TABLE` has. A `DROP`
has `check_drop()`: the kind, then the owner, or the owner of the
schema. The errors are now PostgreSQL's for each of them.

**Test.** `dg/test/owner_first.sh`. sm's tests cannot express it,
as sm knows no owner.

### dg issue 128: a foreign key and `OWNED BY` check no privilege

**Fixed 2026-12-30 (was P1). Reproduced at `84a961cb`.** Two
statements acted on a relation of another role with no check.
PostgreSQL 18.6 refuses both.

1. **`REFERENCES` a table** needed no `REFERENCES` privilege on
   it. A role that could not read `par` made a foreign key to it,
   and inserted a row. The owner of `par` could then not delete
   the row that it referred to. Such a key also tells the role
   which keys `par` has, as an insert fails for the others: by
   reading alone.
2. **`ALTER SEQUENCE ... OWNED BY`** checked the owner of neither
   the sequence nor the table. A role made a table, gave it
   another role's sequence, and dropped the table: the sequence
   was gone.

**Fix.**

- `check_references()` asks for `REFERENCES` on the table, before
  its lock: `permission denied for table par`. digres has no
  privileges of a column, so it asks for none.
- `smstore_own_sequence()` asks for the owner of the sequence:
  `must be owner of sequence sq`. The table must have the same
  owner.
- For the second rule, the sequence of a column that `ALTER
  TABLE` adds belongs to the table's owner, as in PostgreSQL. It
  belonged to the role that ran the statement.

**Not repaired.** A sequence that an older build made keeps the
wrong owner, if a role other than the table's owner added the
column. `ALTER TABLE ... OWNER TO` another role and back repairs
it, by reading alone.

**Other statements.** A role with no rights ran 162 statements on
digres and PostgreSQL: the DDL of each kind of object, `GRANT`,
roles, `COPY` with files, and DML. No other one was let through
that PostgreSQL refuses, but `REINDEX` and `CLUSTER`, which do
nothing in digres. The statements about roles ran again outside a
transaction block, as digres needs, and were refused as
PostgreSQL refuses them. Not covered:

- the objects that digres cannot make, as types, functions and
  statistics;
- a schema where the role has no `CREATE`, but for a plain table
  and a view. The role had it on `public`, so the run missed dg
  issue 130.

**Test.** `dg/test/ddl_privs.sh`. sm's tests cannot express it,
as sm knows no role.

### dg issue 129: `DROP` that loses a race to `DROP` gives an internal error

**Fixed 2026-12-30 (was P2), found by reading `b5bf3cf6`,
reproduced at `4821303a`.** Another session can drop a relation
between two lookups of a `DROP`, which has no lock on it yet. The
`DROP` then gave an internal error.

**Seen.** One session made and dropped an object, over and over.
Two others dropped it, one of them with `IF EXISTS`, for 8 s:

| Error | Object | Role |
| --- | --- | --- |
| `cache lookup failed for schema 0` | each kind | not the owner |
| `relation with OID N does not exist` | each kind | not the owner |
| `"ks" is not a sequence` | sequence | any |
| `sequence N does not exist`, internal | sequence | the owner |
| `could not open relation with OID N` | index | the owner |
| `deadlock detected` | index | the owner |

The deadlock needs no race on one name. `DROP INDEX` read the
table's definition, which locks the table IS, and then asked for
X. So two sessions that drop two indexes of one table could each
wait for the other.

**Fix.**

- `check_drop()` and `drop_sequence()` read the kind, the owner
  and the schema in one lookup, `RelationGetClassForm()`. If the
  relation is gone, `DROP` finds no such object, and `IF EXISTS`
  skips it.
- `lock_index()` locks the index's table X before anything reads
  its definition. Then it looks the name up again.
- A sequence that is gone when sm locks it is no such object too.
- `DROP TABLE pg_class` is refused before the lock. sm locks no
  catalog, so the lock did no harm.

**Left.** Two rarer errors in the same runs have another cause:
issue 1.50, and issue 1.51, a `DROP` of what is newer than the
statement.

**Test.** `dg/test/drop_race.sh`. sm's tests cannot express it:
the lookups are dg's.

### dg issue 130: `CREATE SEQUENCE`, `CREATE TABLE AS`, and `SELECT INTO` skip schema `CREATE` privilege checks

**Closed 2026-12-30 (was P1), found by reading `b47f3b9d`.** A
role with no `CREATE` privilege on a schema could create
sequences and tables in that schema, including in `public` (where
`PUBLIC` has only `USAGE`) or in another role's schema. It could
also add a `serial` column to its own table there. PostgreSQL
18.6 refuses each with `permission denied for schema ...`.

**Cause.** PostgreSQL checks schema `ACL_CREATE` inside
`DefineRelation()` via `RangeVarGetAndCheckCreationNamespace()`.
digres bypasses `DefineRelation()` in two paths that call
`RangeVarGetCreationNamespace()` instead (which does not check
`ACL_CREATE` or `ACL_USAGE` on explicit schemas):

1. **`CREATE SEQUENCE [schema.]s`**: `DefineSequence()`
   ([`sequence.c`][def-seq]) delegates straight to
   `smstore_create_sequence()` ([`smstore.c`][create-seq]), which
   calls `RangeVarGetCreationNamespace(stmt->sequence)` and never
   checks `ACL_CREATE`.
2. **`CREATE TABLE [schema.]t AS SELECT ...` and `SELECT ... INTO
   [schema.]t`**: `create_ctas_internal()`
   ([`createas.c`][ctas-int]) delegates directly to
   `smstore_create_table()` ([`smstore.c`][create-tbl]),
   bypassing both `DefineRelation()` and `transformCreateStmt()`.
   Neither `CreateTableAsRelExists()`
   ([`createas.c`][ctas-exists]) nor `smstore_create_table()`
   checks `ACL_CREATE`.

Plain `CREATE TABLE` checks `ACL_CREATE` only because
`transformCreateStmt()` ([`parse_utilcmd.c`][xform-create]) calls
`RangeVarGetAndCheckCreationNamespace()`.

**The fix.** `smstore_create_sequence()` and
`smstore_create_table()` use
`RangeVarGetAndCheckCreationNamespace()`, which asks for
`CREATE` on the schema.

**Test.** `dg/test/ddl_privs.sh`: each statement refused and then
allowed, in another role's schema and in `public`. PostgreSQL 18.6
gives the same results.

[def-seq]: dg/src/backend/commands/sequence.c#L69
[create-seq]: dg/src/backend/access/sm/smstore.c#L2644
[ctas-int]: dg/src/backend/commands/createas.c#L117
[create-tbl]: dg/src/backend/access/sm/smstore.c#L2475
[ctas-exists]: dg/src/backend/commands/createas.c#L388
[xform-create]: dg/src/backend/parser/parse_utilcmd.c#L182

### dg issue 131: `WHERE CURRENT OF` takes an fx aggregate's row for a table's row

**Fixed 2026-12-30 (was P2), found on `bf6faf00`** by running the
ported file `portals` on column store tables. A cursor over an
aggregate has no current row of the table, so `UPDATE` and
`DELETE ... WHERE CURRENT OF` must fail. On a column store table,
where fx ran the aggregate, they did not. A debug build aborted
on an assertion. An optimized build gave no error, and changed no
row.

**No wrong row could change.** A column store table has no
primary key, so its rows are named by their rowno. The
aggregate's row has rowno 0, which names no row.

**Cause.** `search_plan_tree()` accepted each `CustomScanState`
whose `ss_currentRelation` is the table. The fx node has one, but
its scan tuple is a row of the aggregate.

**Fix.** It passes over a custom scan with a `custom_scan_tlist`:
the tuple of such a scan is not a row of its table. The error is
the row store's, `cursor "c" is not a simply updatable scan of
table "u"`, before the first `FETCH` too. The join aggregate of
fx has no `ss_currentRelation`, and gave that error already.

**Test.** `dg/test/cursor_aggregate.sql`, which fails on both
builds of the old code. It is not in `dg/test/colcursor.sh`, as
this issue first asked: that file tests a benchmark's script. sm
and fx have no cursors of SQL, so their tests cannot express it.

### dg issue 132: a cast of a JSON null to `numeric(p, s)` is an error

**Fixed 2026-12-30 (was P3), found that day while issue 1.64 was
fixed, and reproduced in SQL.** With a p of at most 17, or none,
this failed with `function 0xb6a2198ba1f4 returned NULL`:

```sql
SELECT 'null'::jsonb::numeric(17,2);
```

PostgreSQL gives NULL. `numeric(36,2)` and `int4` were right.

**Cause.** `jsonb_decimal64()` and `jsonb_decimal64_typmod()`
called `jsonb_numeric()` by `DirectFunctionCall1()`, which refuses
a NULL result.

**Fix.** They pass it their own `fcinfo`, and return NULL if it
does (`dg/WORKNOTE.md` step 551).

**Test.** `dg/test/select_jsonb_numbers.sql`.

### dg issue 133: an index-only scan of an expression index fails when it reads the row

**Fixed 2026-12-30 (was P2), found while fixing issue 1.56.** An index-only scan
reads the row when the key does not give the columns back, as for
a key too long for an entry. `entry_from_row()` in `smstore.c`
read each index column as a table column. An expression has no
table column, so the statement failed:

```sql
CREATE TABLE e (id int, t text);
CREATE INDEX e_x ON e ((t || ''), t);
INSERT INTO e VALUES (1, repeat('a', 3000));
VACUUM e;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT length(t) FROM e WHERE t || '' < 'b';
-- ERROR: could not read a row: tuple: attribute ... is past
-- the schema's 2
```

**The fix.** For an index with expressions, `entry_from_row()`
computes the columns from the row with `FormIndexDatum()`. It is
set up at the first row that a scan reads, so other scans pay
nothing.

**Test.** `dg/test/expression_reread.sql`, whose output is that
of PostgreSQL 18.6.

### dg issue 134: a reload skips a repaired log directory

**Fixed 2026-12-31 (was open). Reproduced 2026-12-30.** With
both automatic rotation limits zero, `log_directory` was set
to `new/log`, with no directory `new`. The reload could not
open the file, as is right. After `new` was made, another
reload did not try again. The server wrote to the old file
until `pg_rotate_logfile()` was called.

**Cause.**
[logfile_reload()](dg/src/backend/utils/error/logfile.c)
stored the new settings before it tried the new file. It
compared the next request with those settings, and saw no
change.

**Fix.** The server keeps whether the last rotation failed.
A reload then tries again, until the switch succeeds
(`dg/WORKNOTE.md` step 561). It makes the last directory of
the path itself, as before, but not `new`.

**Tests.** `dg/test/log_rotate.sh` covers the failure, a
second failure, the repair, and a reload with no switch
pending. It also covers a server out of descriptors. The
other layers have no log file.

### dg issue 135: log rotation reports success if redirection fails

**Fixed 2026-12-30 (was open). Found by inspection
2026-12-30.** If a rotation opened the next log file and
could not point stderr at it, the server recorded the new
file as active. The old file still got the messages.
`pg_rotate_logfile()` returned true, and a start went on.
No such failure was seen in use: `dup2()` onto stderr
rarely fails.

**Cause.**
[logfile_rotate_locked()](dg/src/backend/utils/error/logfile.c)
set the byte count before `dup2()`, and only logged its
failure.

**Fix.** It records the new state only after `dup2()`
succeeds. On a failure it closes the new file, keeps the old
state and returns false. Automatic rotation stops until a
reload, as when a file cannot be opened. A start stops with
an error (`dg/WORKNOTE.md` step 559).

**Tests.** `dg/test/log_rotate.sh` makes `dup2()` fail with
a small library loaded before libc. It covers a reload,
`pg_rotate_logfile()` and a start. The other layers have no
log file.

### dg issue 136: a change to column writes skips their tests

**Fixed 2026-12-30.** `./test.sh --changed` ran only the row
tests for a change to [table.cc](sm/sm3/src/table/table.cc),
which has `col_write()` and `col_read()` too. The rule took a file
of sm2, sm3 or rel as the row store's, unless a list named it. The
list lacked `table.cc`, `sm2.h`, `sm3.h`, the catalog, DDL, types,
tuples and rel's own source.

The rule is now the other way round. A file of these parts
runs both stores' tests, unless it is the row store's alone: the
B-tree, the index entries, the index builder, the btree reaper and
the row tests. A column store table has no index. A file that the
list lacks now costs time, and does not skip a test.

**Check.** `--changed` with `table.cc` alone picks both stores in
sm3, rel and dg. For each file of the repository, the new rule
picks all that the old one did. No suite tests `test.sh`.

### dg issue 137: ON UPDATE leaves a stored generated column stale

**Fixed 2026-12-30 (was P1). Reproduced 2026-12-30.** An UPDATE
that left out a column with an update default wrote the default,
but did not compute the stored generated columns that read it. A
later statement read the wrong value. A unique index on the
generated column accepted rows whose expressions are equal. Both
stores were affected.

```sql
CREATE TABLE t (
  id int PRIMARY KEY, x int,
  v int DEFAULT 0 DEFAULT 1 ON UPDATE,
  g int GENERATED ALWAYS AS (v + 1) STORED UNIQUE
);
INSERT INTO t(id,x) VALUES (1,1);
UPDATE t SET x = 2 RETURNING v,g;   -- gave (1,1), not (1,2)
```

**Cause.** `ExecInitGenerated()`
([`nodeModifyTable.c`](dg/src/backend/executor/nodeModifyTable.c))
skips a generated column that reads no column in `updatedCols`.
That set has only the columns the statement assigns.

**Fix.** It counts each column with an update default as written
too, as every UPDATE writes them all. `updatedCols` does not
change, as it is also the set of columns on which a role needs
the UPDATE privilege. The cost is one lookup a statement, and
only for a table with a generated column.

**Tests.** [`on_update.test`](dg/test/slt/on_update.test), steps
14 to 16: `RETURNING`, a later read, the unique index, a prepared
statement, ON CONFLICT DO UPDATE, a view, a cascade, the column
store, and foreign keys. sm and `rel` cannot express it: sm does
not know what a generated column is.

**Rows already affected stay stale** until an UPDATE computes
them again. For each stored generated column that reads a column
with an update default, find and repair them so, with the
column's own expression:

```sql
SELECT count(*) FROM t WHERE g IS DISTINCT FROM v + 1;
UPDATE t SET v = v WHERE g IS DISTINCT FROM v + 1;
```

Assign every column with an update default to itself, as `v` here,
or the repair writes its default. The repair fails on a unique
index if two rows are true duplicates: change or delete one
first. It was tested on 3,571 stale rows in each store.

### dg issue 138: FX cancellation tests can pass without a timeout

**Closed (2026-12-31).** [fx_scan.sh](dg/test/fx_scan.sh) now
requires each of the three statements to fail, and reads that
statement's own errors for the statement timeout. The elapsed
time and file cleanup checks stay.

**It was.** All three discarded the exit status. The spill check
tested only file cleanup, and the joins checked the last line of
a shared log. This was a test defect, not a failure to cancel.

**Also changed.** The spill statement's timeout is 500 ms, not
1,500 ms: with no timeout it took 2.3 s, too close for a check
that requires the failure. The test now also checks that `fx`
made temporary files before the cancel.

### dg issue 139: concurrent parser tests can hide a wrong result

**Fixed 2026-12-30.** [test.sh](test.sh) runs sq's suite and dg's
at the same time, and both run
[the parser driver](sq/test/run.sh): one with sq's parser, one
with digres's. Both wrote to `sq/build/test`. One run could
replace a wrong result of the other before it was compared, and
both passed.

The driver now writes the results of a parser that `SQ_PARSE`
names to `sq/build/host`, and those of sq's parser to `sq/build`
as before. No caller has to choose a directory.

**Check.** One parser gave a wrong result and waited, while a run
of the right parser went to its end. Before the fix, both runs
passed. Now only the run of the wrong parser fails, whichever of
the two it is. This overlap was run by hand: no suite has it.
Two runs with `SQ_PARSE` still share a directory; no suite starts
two.

### dg issue 140: `DROP TABLE` keeps the entry of its own sequence

**Fixed 2026-12-31 (was P3). Found during the fix of issue
1.71.** A table with a serial column has a sequence of its own.
`DROP TABLE` dropped the sequence, but `pg_global` kept the
sequence's row in `pg_object`. `DROP COLUMN` did the same.

```sql
create table o (a serial);
alter table o owner to r;
drop table o;   -- the sequence's entry still named r
drop role r;    -- worked here, but in no other database
```

**Effect.** It was worse than a row that stays. In the table's
own database, `DROP ROLE` passed over the entry, as the object is
gone. In any other database it counted the entry: `1 object in
database postgres`. It then refused to drop the role. With such
an entry in two databases, no database could drop the role.
`DROP OWNED` and `REASSIGN OWNED` did not help.

**Cause.** `sm` drops the sequences that a table or a column
owns, and does not say which. `dg` forgot the table's entry alone.

**Fix.** `owned_sequences()` lists them before the drop, and
`forget_dropped_sequences()` forgets the entry of each that is
gone after it. A sequence that another session took from the
table meanwhile stays, with its entry. A drop costs about 1 µs
more for each sequence in the schema, on the debug build.

**Test.** `dg/test/owned_sequence.sh`, in `server.sh`. It counts
the entries by a `DROP ROLE` that another database refuses. sm, aa
and mvcc cannot express it: the entry is dg's to forget.

**What remains.**

- An entry that an older build left stays until `DROP OWNED BY`
  its role runs in that database (dg issue 142).
- A `REPEATABLE READ` or `SERIALIZABLE` drop misses a sequence
  that `ALTER SEQUENCE ... OWNED BY` gave to the table after its
  snapshot. `sm` drops it after the commit
  ([`sm/SEQUENCE.md`](sm/SEQUENCE.md) §3.5), and its entry stays
  in the same way.

### dg issue 141: `GRANT ... ON ALL TABLES IN SCHEMA` fails

**Fixed 2026-12-30 (was P2). Reproduced 2026-12-30.**

```sql
create table g (a int);
create role r;
grant select on all tables in schema public to r;
-- ERROR:  relation 1259 cannot be written: digres has no
--         catalog tables
```

`GRANT ... ON g` succeeded. `REVOKE`, and the forms for
sequences, functions, procedures and routines, failed too.

**Cause.** Nothing wrote `pg_class`. `getRelationsInNamespace()`
and `objectsInSchemaToOids()` read it, and `pg_proc`, by
`catalog_scan_next()`, which refuses every scan.

**Fix.** They read by `systable_beginscan()`, as other code of
digres does (`dg/WORKNOTE.md` step 558). A schema with no
functions has nothing to do. Privileges on functions, and `ALTER
DEFAULT PRIVILEGES`, are still not supported, so a table made
after the `GRANT` needs its own.

**Tests.** `dg/test/grant_all.sh`, and PostgreSQL's own
statements in `dg/test/pgregress/sql/privileges.sql`. The other
layers have no SQL.

### dg issue 142: `DROP OWNED BY` leaves an entry whose object is gone

**Fixed 2026-12-31 (was P3). Found during the fix of dg issue
140.** An entry of `pg_object` can name an object that no longer
exists: an older build left it (dg issue 140), or a crash between
the two commits of a `DROP` did ([`aa/ROLE.md`](aa/ROLE.md) §3).
`DROP OWNED BY` passed over such an entry. `DROP ROLE` in another
database counted it, and refused. With one in each of two
databases, no command could drop the role.

**Fix.** `DROP OWNED BY` removes the entries of its database that
name the role and whose object is gone, as `entry_is_dead()` says.
It waits out a commit in flight first. An entry is written after
its object is committed, and an oid is never reused, so an object
not found is gone for good.

**To drop a role that is stuck**, in each database that the
`DETAIL` of `DROP ROLE` names:

```sql
reassign owned by r to other;   -- to keep its objects
drop owned by r;
```

Then `drop role r` works in any database.

**Test.** `dg/test/drop_owned_dead.sh`, in `server.sh`. sm, aa and
mvcc cannot express it: whether the object is gone is dg's to ask.

**What remains.** Nothing looks for dead entries unless a role is
dropped. Each is a row in `pg_global` that does no harm until
then.

### dg issue 143: the test of `VACUUM` fails now and then

**Fixed 2026-12-31 (was P3), found by a first run of
`nightly.sh`.** `server.sh` checks that `VACUUM` takes a table
whose rows are all deleted to under a third of its size. It failed
once on the release build, in about 20 runs of its group: `vacuum
drops dead versions: 4620067 of 4216820`.

**Cause: the check, not `VACUUM`.** `VACUUM` keeps the versions
that a snapshot from before the `DELETE` still sees. With such a
snapshot held by a session, the table takes 4,619,982 bytes after
`VACUUM`, as in the failed run. Once the session ends, the next
`VACUUM` takes it to 0.

The test has no such session. The sealer, the builder and the
btree reaper of `sm` open short transactions of their own. Which
of them held the snapshot is not known: the failure did not come
again, and a seal in the background did not cause it.

**Fix.** The check runs `VACUUM` again until the size falls, for
10 s at most.

### dg issue 144: `make tsan` fails in the test of log rotation

**Fixed 2026-12-31 (was P3), found by a first run of
`nightly.sh`.** Eight checks of
[`log_rotate.sh`](dg/test/log_rotate.sh) failed under the thread
sanitizer, each time. The sanitizer itself reported nothing.

**Cause.** The test makes `dup2()` and `open()` fail by a library
in `LD_PRELOAD`. `make tsan` starts the server by `env
LD_PRELOAD=.../nobti.so`, which replaced the test's own. No call
failed then, and the checks saw no failure.

**Fix.** The test puts its library in front of the preload that
`DIGRES` names, if it names one.

### dg issue 145: a cancel or a timeout could be lost in an fx spill

**Fixed 2027-01-01, found 2026-12-31 while testing issue 1.91.**
A cancel or a timeout that came while fx logged a spill file it
had deleted was dropped, and the statement ran to its end. The
step of [fx_scan.sh](dg/test/fx_scan.sh) that cancels a spill
with a timeout failed so, once, with "no timeout of 500ms".

**When.** Only with `log_temp_files` set, so that each deleted
file is logged, and only if the interrupt came during the write
of that line. A slow log makes it likely.

**Cause.**

1. fx deletes a spill file, and calls `fx_spill_gone()` in
   [`fx_scan.c`](dg/src/backend/access/sm/fx_scan.c), which logs
   the file.
2. `ereport()` ends with `CHECK_FOR_INTERRUPTS()`. That takes the
   pending cancel, and raises its error.
3. `fx_spill_gone()` must not fail, as fx calls it while an error
   unwinds. Its `catch (...)` dropped the error, and nothing was
   left to stop the statement.

**Reproduction.** With the server's log on a pipe that is read
slowly, 5 of 8 timeouts were lost. The failed run's log fits: it
shows a file logged every few milliseconds at the time the
timeout was due.

**Fix.** `fx_spill_gone()` holds interrupts while it logs. The
cancel stays pending, and fx's next check raises it. With the
same slow log, 0 of 16 timeouts were lost.

**Test.** [fx_log_cancel.sh](dg/test/fx_log_cancel.sh) cancels a
spill three times, and lets one time out, with a slow log. It
fails on the old code.

### dg issue 146: the `vacuum_timeout` test fails now and then

**Fixed 2027-01-01 (was P3), found 2027-01-01 while fixing issue
1.99.** `dg/test/vacuum_timeout.sql` set a `statement_timeout` of
1 ms, and expected a `VACUUM` of four tables and one of a single
table to fail. Under load, one sometimes succeeded: 30 of 528
runs on a busy machine.

**Cause.** The test, not digres. A busy machine fires the timer
late, and the `VACUUM` can end before it. digres loses no
timeout: a build that logs each statement's end ran 3,200
statements with a timeout of 1 ms. None ended with no error after
its timer had fired. The misses of the test itself did not repeat
on the machine used, where its `VACUUM` takes 13 ms or more. With
a table of 20 rows, 16 busy loops and no disk syncs, 23 of 400
succeeded, each before its timer fired. The timer was up to 17 ms
late.

**Fix.** Only the tests changed.

- `vacuum_timeout.sql` names one table 100 times. The statement
  ends at the first table after the timer fires, so the length
  costs nothing. It is one table, as the open of another looks
  for a timeout too, and hid a missing check.
- `vacuum_timeout.sh`, sourced by `server.sh`, has the `VACUUM`
  of one table. It tries until one fails, 100 times at most.

**Checked** on builds of digres with the check after each table
removed, and with only the one after the last table removed. The
first fails both tests, and the second fails `vacuum_timeout.sh`.

### dg issue 147: digres has no `pg_partitioned_table`

**Open (P3), found 2026-12-28 by a run of `pgbench`, reproduced
2027-01-01 on `b9a0767f`.** digres has no such catalog, so a
query of it fails.

```sql
SELECT * FROM pg_catalog.pg_partitioned_table;
-- ERROR:  relation "pg_catalog.pg_partitioned_table" does not exist
```

`pgbench` reads it at the start of each run, to learn if its
table is partitioned. It goes on, and the server log gets an
error each time. Another tool that reads it may not go on.

**What closes it.** Give digres the catalog, empty while it has
no partitioned table.

### dg issue 148: a test's server can lose its port before it starts

**Fixed 2027-01-01 (was P3), found on `d0036fd7`** by a run of
the full suite. Group 3 of `server.sh` failed, and its checks did
not run: `could not bind IPv4 address "127.0.0.1": Address
already in use`.

**Cause.** With no `DG_TEST_PORT`, a script of `dg/test` bound
port 0, took the port the kernel gave, and released it. Its
server binds the port later, after `initdb`. Meanwhile the kernel
can give the port to another program that binds port 0, as the
other suites do. dg issue 76 fixed only the runs with
`DG_TEST_PORT` set.

**Reproduction.** 640 times, take a port, wait 1 second, and bind
it, while other threads bind port 0 about 4,000 times a second in
all and hold each port 1 second. The old way lost the port 214
times. The fix lost none.

**The fix.** [`free_port.py`](dg/test/free_port.py) gives every
script its port:

- The port is from 20000 up to the kernel's own range, which
  starts at 32768 by default.
- Calls take the ports in turn, by a file in `/tmp` that the
  user's checkouts share. So two scripts at once do not get the
  same port.

**Left.** A program that asks for a port of that range by its
number can still take it. Two users have a file each, and can get
the same port.

**Test.** `dg/test/free_port.sh`, a stage of `make test`.

### dg issue 149: a test can read the output of an earlier session

**Fixed 2027-01-01 (was P3), found at `b8c66988`** by a run of
the full suite. `dg/test/toast_latest.sh` failed: `toast, key
share: B has not read the row`, and then `got '2|f'`. Only the
test is wrong.

**Cause.** `held_start()` of `dg/test/server.sh` starts a psql in
the background, and the shell there empties the session's output
file. The test uses the names `tl_h1` and `tl_h2` in two rounds.

1. The second round starts `tl_h1`. Its output file still has the
   line `held` of the first round.
2. `held_wait()` finds that line, and returns at once.
3. B starts before `tl_h1` and `tl_h2` have their advisory locks,
   and does not wait for them.

In the failed run, B's session had a lower pid than both. In a
run that passes, B's is the highest.

**Reproduction.** A script with the same redirections, on the
disk of the tests, while 8 processes write and sync: 2 of 400
rounds read the old line. With no load on the disk, none did.

**The fix.** `held_start()` and `bg_start()` empty the output
file themselves, before they start the background shell. So no
line of an earlier session is there to find.

**Test.** None of its own: the race needs a slow disk, and the
tests that use the two functions run them.

### dg issue 150: the port override cannot start all test stages

**Fixed 2027-01-02 (was P3).** Reproduced at `fed43497` after
`619b1fba`. When the kernel assigns ports starting at 20000 or
below, [`free_port.py`](dg/test/free_port.py) exits and tells the
user to set `DG_TEST_PORT`. Two stages still called it with the
override set: `pgregress`, and the TLS checks of `server.sh`.

1. Set `DG_TEST_PORT=15432`.
2. Stub `kernel_first()` to return 20000.
3. Construct a [`pgregress`](dg/test/pgregress/pgregress.py)
   server. It exits with the same advice before startup.

The [port test](dg/test/free_port.sh) also asked for 200
distinct ports even when the range had fewer than 200.

**Fix.** A caller of `free_port.py` says which server of its test
it is. With `DG_TEST_PORT` set, server N gets port
`DG_TEST_PORT + N`. So the servers of `pgregress` take the
stage's ports from 0 on, and the TLS server takes the one at 5,
after those of the four groups. `duck.sh` does so too.

**Test.** `dg/test/free_port.sh` sets a range of 1,000 ports of
its own. It also checks a range with no port, with and without
`DG_TEST_PORT`, and the port of a `pgregress` server.
dg's whole suite passed with `DG_TEST_PORT=15432` and a stub that
shows a kernel range from 20000.

### dg issue 151: the port test fails when all candidates are busy

**Fixed 2027-01-02 (was P3).** Reproduced at `eadf76c6` with a
simulated kernel range and a busy port. Only the test failed.

1. Set `DG_TEST_PORT=15432`.
2. Simulate a kernel range starting at 20001.
3. Make port 20000, the only candidate, report address in use.
4. Run `dg/test/free_port.sh`. It failed with
   `no port, and no advice`.

[The test](dg/test/free_port.sh) unsets the override to check
the host range. It expects advice to set `DG_TEST_PORT`.
[`free_port.py`](dg/test/free_port.py) gave that advice for
an empty range. For a full range it said `no port is free`.

**Fix.** It gives the same advice for both, and names the range
it tried.

**Test.** `free_port.sh` also runs on a range whose one port is
taken, without the override and with it.

### dg issue 152: statistics go stale, as nothing runs `ANALYZE`

**In progress (P2).** Found and reproduced 2027-01-02 on `dc16bff7`.
digres has no autovacuum, so the statistics of a table are those
of the last `ANALYZE` that someone ran. Query results are
correct.

**Reproduction.** Make a table of 100,000 rows, where the primary
key `id` and the column `d` rise by one a row. Analyze it, and
insert 100,000 rows with higher values. PostgreSQL is 18.6 with
autovacuum off:

| Filter | True | digres | PostgreSQL |
| --- | --: | --: | --: |
| `id > 100000` | 100,000 | 20 | 1,978 |
| `d > 100000`, no index | 100,000 | 20 | 20 |
| none | 200,000 | 199,946 | 199,774 |

After a new `ANALYZE`, digres estimates 100,418 for both filters.

**Cause.**

- A histogram keeps its old ends, and says that no row is past
  them. The count of all rows is right, and does not help.
- PostgreSQL reads the real ends of `id` from its index, and
  stretches the histogram's last bucket. digres skips that for an
  index in sm ([`STATISTICS.md`](dg/STATISTICS.md) §2.4).

No query was timed, so the effect on plans is not known. A join
of the newest rows is at risk: with an estimate of 20 rows, a
nested loop looks cheap.

**What closes it.** An `ANALYZE` that starts by itself after
enough rows changed, and the index's ends at plan time
([`ROWSTORE_STATS_PLAN.md`](ROWSTORE_STATS_PLAN.md), parts 1 and
2). The count of changed rows costs work on each write, so it
needs the user's approval.

### dg issue 153: a row store's row estimate follows its bytes

**In progress (P3).** Found by the study of 2026-12-31
(`ROWSTORE_STATS_STUDY.md`, in git at `1f22cfdd`), and
reproduced 2027-01-02 on `dc16bff7`. The planner scales the rows
of the last `ANALYZE` by the change of the table's bytes. An
update adds the bytes of an old version, and a delete adds those
of a tombstone. `VACUUM` removes them later.

**Reproduction.** A table of 100,000 rows with a primary key.
Each step follows the one above it. PostgreSQL is 18.6 with
autovacuum off:

| Step | True | digres | PostgreSQL |
| --- | --: | --: | --: |
| `ANALYZE` | 100,000 | 100,000 | 100,000 |
| update each row | 100,000 | 315,198 | 200,000 |
| `VACUUM` | 100,000 | 99,991 | 100,000 |
| delete half | 50,000 | 189,012 | 100,000 |
| `ANALYZE` | 50,000 | 50,000 | 50,000 |
| `VACUUM` | 50,000 | 13,234 | 74,961 |

With no primary key, the update does not change the estimate, and
the last step gives 13,365.

The last step is the worst, as an estimate that is too low can
make the planner pick a nested loop over a large table. No query
was timed.

**What closes it.** An estimate from the rows inserted and
deleted since the `ANALYZE`, and until then a floor for the last
step ([`ROWSTORE_STATS_PLAN.md`](ROWSTORE_STATS_PLAN.md), part
3). The count costs work on each write, so it needs the user's
approval.

### dg issue 154: `ANALYZE` undercounts a clustered column's values in a row store

**In progress (P3).** Found in the work on dg issue 96 (a range of a
clustered column is estimated badly), and reproduced 2027-01-02
on `dc16bff7`. The same error in a column store was dg issue 37.

**Reproduction.** Load 600,000 rows in the order of the primary
key, with a column that has each of 6,000 values 100 times in a
row. Analyze the table, and estimate the rows of one value. Three
runs of `ANALYZE`:

| | digres | PostgreSQL 18.6 | True |
| --- | --: | --: | --: |
| rows of one value | 286 to 308 | 100 | 100 |
| distinct values | about 2,000 | 5,988 to 5,994 | 6,000 |

digres's count is worked out from its estimate of the rows.

**Cause.** The sample is made of slots, each of neighboring rows.
The rows of one slot repeat the same few values. The estimator is
PostgreSQL's, made for rows drawn one at a time. It sees each
value many times, and takes those as all the values there are.

**What closes it.** With no primary key, a sample of single rows
in place of runs: the study of 2026-12-31 then got 6,003 values,
and `ANALYZE` took 71 ms in place of 47 ms. With a primary key,
an estimator that knows which rows came from one slot, which has
no design yet
([`ROWSTORE_STATS_PLAN.md`](ROWSTORE_STATS_PLAN.md), part 4).

### dg issue 155: `ANALYZE` of a column store ignores the values in its delta store

**Open (P3).** Found by the study of 2026-12-31
(`COLSTORE_STATS_STUDY.md`, in git at `de91cacf`), and reproduced
2027-01-02 at `de91cacf` on a release build. `ANALYZE` counts the
rows of the delta store, and reads none of their values. Query
results are correct.

- A table with fewer rows than a row group, 10,000, has no
  statistics of its columns at all.
- In a larger table, a value that is only in the delta store is
  not known.

**Reproduction.** Load each table in one statement, and analyze
it. Each figure is the same in 7 runs. PostgreSQL is 18.6:

| Table and filter | True | digres | PostgreSQL |
| --- | --: | --: | --: |
| 8,000 rows, 90% of them 1; `k = 1` | 7,200 | 40 | 7,200 |
| 8,000 rows, 1,000 values; `k = 113` | 8 | 40 | 8 |
| 10,000 rows of 1, then 9,000 of 2; `k = 2` | 9,000 | 1 | 9,000 |
| 19,000 rows, 1,000 values; `k = 113` | 19 | 10 | 19 |

It is P3, as the delta store holds about the last 10,000 rows of
a table, and the rows that were updated. No query was timed.

**What closes it.** A sample of the delta store's rows, from the
scan that `ANALYZE` already makes
([`COLSTORE_STATS_PLAN.md`](COLSTORE_STATS_PLAN.md), parts 1 and
2). It adds no work to writes.

## 4. RocksDB: known issues

Problems in RocksDB, which `ext/` builds
([`ext/Makefile`](ext/Makefile)), that digres's tests meet. Each
says which versions have it and what closes it.

### RocksDB issue 1: a data race on `pmull_runtime_flag`

`make tsan` fails now and then on a race inside RocksDB, in
`server.sh`. Seen on RocksDB 8.9.1 and 11.13.2, and present in
RocksDB's `main` on 2026-11-15. It is not in digres's code or
sm's.

**Reported** upstream on 2026-11-17 as
[meta/rocksdb#15711](https://github.com/meta/rocksdb/issues/15711).
Its comment has a standalone repro that fires on every run.

**What races.** `util/crc32c.cc` keeps `pmull_runtime_flag`, a
plain global `bool`, on ARM64 alone:

1. Static initialization sets it from a CPU probe
   (`Choose_Extend()`).
2. Every `DB::Open` writes it again:
   `DumpSupportInfo()` calls `IsFastCrc32Supported()` to log a
   line, and that sets the flag (11.13.2, `crc32c.cc:380`).
3. Every checksum reads it, in `crc32c_arm64()`
   (`crc32c_arm64.cc:127`).

sm opens several RocksDB instances in one process, so one
instance's `DB::Open` writes the flag while another's flush,
compaction or WAL write reads it. A database made by `CREATE
DATABASE` opens beside the open ones, so the race fires when a
background thread computes a checksum at that time.

**Effect.** None at run time: each write stores the same probe
result into one aligned byte. It is still a data race to the
C++ memory model, so the sanitizer reports it, and the server
that met it exits with the sanitizer's status: `server.sh` then
fails that server's shutdown check too (seen as `crashed
retype: shutdown status`). Some runs pass clean, as the timing
decides.

**What closes it**, from one of:

- **A TSan suppression**,
  `race:rocksdb::crc32c::IsFastCrc32Supported`, given through
  `TSAN_OPTIONS` by dg's `make tsan`. RocksDB stays as it is;
  recommended. `nightly.sh` gives it since 2026-12-31; `make
  tsan` alone does not.
- **A patch in `ext/`**: delete the write in
  `IsFastCrc32Supported()`. Static initialization has set the
  flag already. Carried through each RocksDB upgrade.
- **A fix upstream**: the same deletion, offered to RocksDB.
  The suppression stays until a release has it.

### RocksDB issue 2: a read that runs out of memory breaks the next one

**Known limitation (P3).** Found 2027-01-02 in the work on issue
1.140, with RocksDB 11.13.2. If an allocation fails inside a read
of RocksDB, the thread's next read of the same store can crash. A
crash ends every session of digres.

**Seen in a test.** A test of `sm.h` made each allocation of a
repeated `sm_tbl_read()` fail in turn. After one failed inside
RocksDB, a later read got SIGSEGV in `DBImpl::GetImpl()`. sm
itself reported the failed read as `SM_ERR_NOMEM`, as it must.

**Cause, by reading `db/column_family.cc`.**

1. A read takes the store's `SuperVersion` from a thread-local
   slot, and leaves the mark `kSVInUse` there
   (`GetThreadLocalSuperVersion()`).
2. It puts the `SuperVersion` back when it ends. No destructor
   does this, so a `std::bad_alloc` in between skips it.
3. The next read finds the mark in the slot, and uses it as a
   pointer. Only an `assert()` checks it, and the release build
   has none.

sm cannot repair the slot: RocksDB has no call for it. The
chance is low, as Linux by default seldom fails an allocation:
it stops the process instead.

**What closes it**, from one of:

- **A fix upstream**: put the `SuperVersion` back in a
  destructor. Not reported yet.
- **A stop in sm**: end the process with a clear message when an
  exception comes out of RocksDB, as the thread cannot be used
  again. It would end every session, as the crash does, but not
  at a random place.

`test_api.cc` in `sm/rel/test` fails only the allocations made
before RocksDB is called, for this reason.

## 5. Review workflow

### 5.1 A branch-local issue claim is invisible to the preflight

**Closed by `621fe630`, introduced by `f5d8e156`.** The
[preflight] read issue status on `origin/main` while each
developer marked the issue in progress on their own branch.
Two developers could both start the same work.

**The fix.** `CLAUDE.md` now says to push the claim to
`origin/main` before starting work. The preflight can read
the published claim.

[preflight]: CLAUDE.md#L149

## 6. Documentation accuracy

Reviewed 2026-12-30 at `06be318c`.

### 6.1 The build guide lists an obsolete threshold for deletes

**Fixed 2026-12-30.**
The limits table in [BUILDING.md](BUILDING.md)
says 10 markers in debug or 100 in release queue a fold
into the validmap. It cites `sealer_count_marks()`, which
no longer exists.

[COLSTORE.md](sm/COLSTORE.md) describes the current deletes
entry. It already contains the validmap. The
[session](sm/sm3/src/catalog/session.cc) flushes pending
deletes and reports committed counts to the sealer.
[sealer_count_deletes()](sm/sm3/src/colstore/sealer.cc)
queues compaction at one fifth of the configured row count.

**Fix.** The row on the validmap is gone. The row on
compaction names `sealer_count_deletes()`.

### 6.2 The test guide overstates the suites selected for changes

**Fixed 2026-12-30.**
[TESTING.md](TESTING.md) says that changes to
column store code select FX as well as sm2, sm3, rel and dg.
It also includes aa for changes to rel outside that store.

The [selector](test.sh) gives these results for single paths.

| Changed path | Suites selected |
| --- | --- |
| `sm/sm2/src/col/cg.cc` | sm2, sm3, rel and dg, column tests only |
| `fx/src/fx_group.cc` | FX and dg, column tests only |
| `sm/rel/src/rel_ops.cc` | rel and dg, row tests only |

**Fix.** [TESTING.md](TESTING.md) has a table of what each
path selects. One path of each kind, given to the selector,
selects what the table says.

### 6.3 The API guides omit calls and parameters

**Fixed 2026-12-30.**
Three guides differ from the current declarations.

- [SM_API.md](sm/SM_API.md) promises one heading per call.
  It omits `sm_cat_index_table()`. The [header](sm/include/sm.h)
  declares it. It looks up an index's table without a lock.
- [The sm1 contract](sm/sm1/API.md) omits the optional
  `entries` argument to `chain_insert()` and
  `chain_insert_new()`. Both `chain_update()` signatures
  omit `kept` and `ctx`. See [sm1.h](sm/sm1/include/sm1.h).
  The shorter calls still compile with the defaults.
- [ONUPDATE.md](dg/ONUPDATE.md) names a per-column lookup,
  `smstore_update_default(rel, attno)`. The
  [implementation](dg/src/backend/access/sm/smstore.c)
  uses `smstore_update_defaults(Oid relid)`. It returns an
  array indexed by attribute number minus one, or a null
  pointer if no column has an update default.

**Fix.**

- [SM_API.md](sm/SM_API.md) has `sm_cat_index_table()`. The
  heading of `sm_tbl_seal` now names `sm_seal_wait` too. Each
  function that [sm.h](sm/include/sm.h) declares has a heading.
- [The sm1 contract](sm/sm1/API.md) has `entries`, `kept` and
  `ctx`, and says what each does.
- [ONUPDATE.md](dg/ONUPDATE.md) names
  `smstore_update_defaults(relid)` and what it returns.

### 6.4 Six local links lead to missing documents

**Fixed 2026-12-30.**
[REPORT.md](REPORT.md) links its December scan
findings to a missing `REVIEW.md`. The following reports
link to `../suites/rowstore/README.md`.

- [Row store](bench/results/20261228-rowstore.md)
- [Insert batch](bench/results/20261229-insert-batch.md)
- [Primary key insert](bench/results/20261229-insert64-pk.md)
- [Insert](bench/results/20261229-insert64.md)
- [Range read](bench/results/20261230-range.md)

**Fix.** [REPORT.md](REPORT.md) gives the revision that has
the review, `93f8c785`. The five reports link to the
[row store guide](bench/rowstore/README.md). No local link in
a tracked `.md` file leads to a missing file.

### 6.5 The MVCC guide understates the scenario count

**Fixed 2026-12-30.**
[MVCC.md](sm/sm1/mvcc/MVCC.md) says 150 scripts.
The [Makefile](sm/sm1/Makefile) selects all 152 files in
[`mvcc/in/`](sm/sm1/mvcc/in/) that end in `.t`. The guide
names all 152. The five separate C++ cases are correct.

**Fix.** [MVCC.md](sm/sm1/mvcc/MVCC.md) refers to the
directory, and gives no count that can go stale.

### 6.6 Several guides name obsolete files or omit FX

**Fixed 2026-12-30.**
The source tree differs from these references.

- [ty/README.md](ty/README.md) names `text_vl.cc` and
  `bytea_vl.cc`. The wrappers are in [text.cc](ty/src/text.cc)
  and [bytea.cc](ty/src/bytea.cc).
- [DISTQUERY.md](fx/DISTQUERY.md) names `../ty/ty_vec.h`.
  The [header](ty/include/ty_vec.h) is under `ty/include/`.
- [REL.md](sm/rel/REL.md) refers to `../../bench/relq6`
  for `scan-count`. This path is absent.
- [BUILDING.md](BUILDING.md), [AGENTS.md](AGENTS.md)
  and [CLAUDE.md](CLAUDE.md) omit FX from the list of
  parts that `make format` formats. The [Makefile](Makefile)
  selects every part except dg.

**Fix.** The paths in [ty/README.md](ty/README.md) and
[DISTQUERY.md](fx/DISTQUERY.md) are correct.
[REL.md](sm/rel/REL.md) gives a revision that has the old
benchmark, `64493dd9`. The formatting list has fx in
[BUILDING.md](BUILDING.md), [CLAUDE.md](CLAUDE.md) (which
[AGENTS.md](AGENTS.md) links to) and a comment of the
[Makefile](Makefile).

### 6.7 The covering index report puts all 18 medians on one line

**Fixed 2027-01-01 (was P3), found at `76b1df49`.**
The [report](bench/results/20270101-covering-index.md#medians)
used literal `\n` between rows, so Markdown rendered one data
row.

**The fix.** The separators are line breaks. The table shows six
workloads at three client counts each, and a script found each
of the 18 rows equal to the medians of the raw runs.

### 6.8 The GUC plan misstates who reads and copies settings

**Fixed 2027-01-01 (was P3), found at `00013c08`.**
The [plan](dg/GUCPLAN.md) said that other files read
`current_role_is_superuser`. The header declares it, but only
[guc_tables.c](dg/src/backend/utils/misc/guc_tables.c#L874)
references the variable.
[fd.c](dg/src/backend/storage/file/fd.c#L2200)
reads `data_sync_retry` directly.

The summary also omitted `publish_postmaster_settings()`. At
startup, it copies settings such as `MaxConnections` to
`postmaster_tcb` and `cluster_name` to `pcb`.

**The fix.** The plan says which file reads each of the two
settings, and lists each way that a setting is copied, with its
time and its destination. That includes `log_file_settings()`,
which the plan also omitted.

### 6.9 The soak guide gives the wrong window for the final comparison

**Fixed 2027-01-01 (was P3), found at `00013c08`.**
The [pass criteria](bench/leak/SOAK.md) used the last 10% of
the entire run. The [report](bench/leak/soak/report.py#L153)
excludes warm-up before it selects both the first and last
tenths.

**The fix.** The guide gives both windows as tenths of the
scored part, as the report does. For throughput, it compares the
medians of the total transactions per second across all client
groups. For latency, it compares the 99th percentile of each
persistent group.

### 6.10 `aa.h` omits two rules of a commit

**Fixed 2027-01-02 (was P3).** Found by the review of `aa/` at
`aa62cf48`. digres followed both rules, but
[`aa.h`](aa/include/aa.h) did not state them. It now does:

- At `aa_commit()`: after 0, the host must call
  `aa_post_commit()` or `aa_abort()`, as the session can hold
  the commit order until then. After a failure the host must
  call `aa_abort()`, which drops the changes.
- At the error codes: what makes an `AA_ERR_CONFLICT`. Nothing
  was written, and the host can run the transaction again.

`aa.h` also says that `aa_abort()` does not take back role
changes that `aa_commit()` wrote. The example in
[`USAGE.md`](aa/USAGE.md) did not call `aa_abort()` after a
failed commit, and now does.

### 6.11 sm: the API guide still gives the old end of scan rule

**Fixed 2027-01-02.** After `30c301a0`, the summary in
[`SM_API.md`](sm/SM_API.md#conventions) still said that 1 means
no row or the end of a scan. A caller that waited for 1 could
miss the end.

**Fix.** The summary, the rules in the guide and
[`sm.h`](sm/include/sm.h) now say the same:

- No row, or the end of a scan, is a return of 0 with the `bool&`
  false.
- A table in the guide says what true and false mean for `found`,
  `locked`, `inserted` and `whole`. With `inserted` false,
  `sm_tbl_insert_arbiter()` gives the row that has the key.
- Four calls return more than 0. `sm_errdup()` was missing.

No test: documents only. The list of four is from a search of
each comment in `sm.h` and `sm_error.h`.

## 7. API improvements

### 7.1 sm index cursors disagree on backward seeks

**Fixed 2027-01-01.** SM_REPORT.md, `485813cb`.

A tree permitted a backward seek and an LSM index rejected it.
`sm_idx_scan_seek()` also gave no signal when it shortened a
lower bound. No host calls it yet: digres aims a tree's cursor
with `sm_row_scan_rebound()`.

- **One rule**: a cursor of either kind moves forward only. A
  seek fails with `SM_ERR_INVALID` if its bound is before the
  cursor's start or its last seek's bound, if it is not past the
  last entry read, or if the cursor has given its end
  ([`SM_API.md`](sm/SM_API.md#sm_idx_scan_seek)). The cursor then
  stays where it is.
- **SERIALIZABLE**: a tree's cursor tells SSI of its range when
  it opens. A seek before its start read keys that SSI did not
  know of, so a conflict could be missed. Such a seek now fails.
- **Cut bounds**: the call has an output, `widened`, as
  `sm_idx_scanopen()` has. If the last entry's key was cut to the
  same bytes, the cursor stays, as the bound may be past it.
- **Cost**: a seek compares a few keys. A step to the next entry
  does nothing more, but at the end.
- **Tests**: `test_tree_index.cc` runs the same seeks on an LSM
  index and a tree, unique and not, and seeks to texts of 9,000
  bytes. `sm/rel/test/test_cursor.rel` does so through `sm.h`, by
  a new command, `cursor-seek`. mvcc has no index, and no SQL
  reaches the call.

### 7.2 sm exposes test controls and unused settings to hosts

**Fixed 2027-01-02 (was an open proposal).**
SM_REPORT.md, `485813cb`. `sm.h` exported calls
for tests such as `sm_set_qa_nowait()`. A host set options in
separate calls before it opened a database, and
`group_commit_us` had no effect.

**Fix.**

- **The calls for tests are in `sm_test.h`**, which a host does
  not include: `sm_set_qa_nowait()`, `sm_reaper_run()`,
  `sm_seal_wait()`, `sm_tbl_row_groups()`, `sm_tbl_rg_job()`,
  `sm_tbl_rg_deletes()` and the three `sm_set_rg_` calls. `rel`
  includes it. digres calls none of them.
- **`sm_attach()` takes the settings.** `sm_attach_options_t`
  adds `toast`, `reaper_workers` and `index_eval` to sm1's
  options. So they are in place before a database can open, and
  `sm_set_toast()`, `sm_set_reaper_workers()` and
  `sm_set_index_evaluator()` are gone. The defaults are the same.
- **`group_commit_us` is gone.**

`sm_set_log()` stays a call of its own: the hook is one for the
process, and is set before `sm_attach()`, which can log.

**Tests.** `sm/rel/test/test_scan_count.rel` checks that a
negative count of reaper threads is refused. The settings have
the tests they had.

### 7.3 sm accepts interchangeable arguments in catalog calls

**Fixed 2027-01-01.** SM_REPORT.md, `485813cb`.

`sm_cat_create_index()` ends in three Boolean parameters. Several
catalog fields use letters for identity, generated columns and
foreign key actions.

- **Options**: `sm_index_options_t` and `sm_table_options_t` in
  `sm.h`, and `index_options_t` and `table_options_t` in
  `sm3.h`, hold the options by name. Nothing is positional after
  the oid.
- **Enums**: [`sm_catalog.h`](sm/include/sm_catalog.h) has
  `sm_identity_t`, `sm_generated_t`, `sm_fk_action_t` and
  `sm_fk_match_t`. Both levels use them. The stored bytes are
  the same letters, and digres asserts that they are
  PostgreSQL's.
- **Tests**: each option of an index and of a table, each
  identity kind, each action and each match type is read back
  after a restart
  ([`test_ddl.cc`](sm/sm3/test/test_ddl.cc),
  [`test_fkey.cc`](sm/sm3/test/test_fkey.cc)). The generated
  kinds had such a test.

### 7.4 sm has three ways to scan columns

**Fixed 2027-01-01.** SM_REPORT.md, `485813cb`.

Row, filter and vector scans use different predicate types. A
bound that prunes a row group need not filter individual rows.

- **One type**: the three scans take `sm_pred_t`, and
  `sm_col_bound_t` is gone. `preds_to_filters()` in
  [`sm.cc`](sm/src/sm.cc) converts and checks the predicates of
  all three. The rows each scan gives are as before.
- **What to test again** is in `sm.h`, at `sm_pred_t`, and in
  [`SM_API.md`](sm/SM_API.md#sm_row_scanopen_columns).
- **Test**: [`test_colscan.rel`](sm/rel/test/test_colscan.rel)
  runs each operator through the three scans, on sealed and
  delta rows with nulls and deleted rows. Each scan gives the
  rows that the script finds by its own test.

### 7.5 sm uses several row identifiers and return conventions

**Fixed 2027-01-02 (was an open proposal).**
SM_REPORT.md, `485813cb`. Six calls of `sm.h`
took a row by its `_id` or by its key. A return of 1 had five
meanings: no row or object, the end of a cursor, a lock not free,
a key already there, and a key that does not give its columns
back.

**Fix.** Two changes of `sm.h`:

- **One name for a row.** The forms by `_id` are gone. An
  `sm_row_key_t` names a row in every table. In a table with no
  primary key it is the `_id`. `sm_tbl_update_at` and
  `sm_tbl_delete_at` still name a row by its place.
- **A `bool&` for the outcome.** 29 calls now return only 0 or
  -1. Their `bool&` is `found`, `locked`, `inserted` or `whole`.
  It is false on an error too. `sm_tbl_read_keys` fills an array
  of `found`.

`sm_retryable` and `sm_row_scan_plain` are tests, and still
return 1 for yes. The levels below `sm.h` keep their 1.

**The host mappings.** Seven lookups of digres took an error of
sm as "there is none". Six of them then gave a wrong answer with
no message, as a listing without one of its views. One raised
another message. They now raise sm's error.

**Cost.** A scan stores one more byte for each row, and the host
reads it. Not measured.

**Tests.** The suites of sm, aa and dg cover each outcome. aa's
tests make its calls of sm fail. No test covers the seven lookups
of digres. They read the catalog in memory, and fail only when
memory runs out, which dg has no way to inject.

### 7.6 sm index keys cannot specify a collation

**Open proposal.** SM_REPORT.md, `485813cb`.

`sm_index_key_spec_t` has no field for a collation.

**What closes it.** Let the caller specify the collation. Check
order and uniqueness before and after reopening the catalog.

### 7.7 sm gives the NOT NULL column only in the error text

**Fixed 2027-01-02 (was an open proposal).**
SM_REPORT.md, `485813cb`. `need_not_null()` named
the column in the message alone, so a host had to parse it.

**Fix.** `sm_errattnum()` gives the column's 0-based place, as
`sm_errdup()` gives a duplicate key's index. It is set on an
insert, an update and a bulk load. Of several such nulls in a
row, it is the first. After any other error it is -1.

A call that changes a column, as `sm_cat_set_not_null()`, leaves
it at -1: the caller named the column.

digres does not call it: its executor refuses the null before sm
sees the row, with PostgreSQL's message.

**Tests.** `test_null_column.rel` writes to a row store and a
column store table with two required columns. `test_ddl.cc` drops
a column before the one refused, and `test_load.cc` and
`test_error.cc` check the value too.

### 7.8 sm cannot interrupt a long checkpoint or compaction

**Fixed 2027-01-01 (was an open proposal)**, filed from
SM_REPORT.md at `485813cb`. `sm_tbl_compact()`
ran to its end after a cancel, and so did `sm_checkpoint()`. A
`CHECKPOINT` then succeeded, and the cancel was lost. A close of
a database waited for a transaction status sweep, which compacts
every store.

**Measured** in digres, release build, three runs of each. The
table has 5,000,000 rows and one more index:

| Statement | Before | After |
| --- | --: | --: |
| `VACUUM`, with a `statement_timeout` of 100 ms | 16.4-18.3 s | 130-165 ms |
| `VACUUM`, with none | 15.8-21.9 s | 9.0-23.4 s |

**Fix.**

- RocksDB stops a compaction for a flag alone, and only the
  session's thread can judge its interrupts. So `sm1::compact()`
  ([`stats.cc`](sm/sm1/src/stats.cc)) runs the compaction on a
  thread of its own, and waits for it by `sm_wait_work()`. An
  interrupt sets the flag.
- `sm1::checkpoint()` looks for an interrupt before each flush.
- `sm3::tbl_compact()` and `tree_prune()` look between the pages
  that they reap. Pages not reaped go back on the queue.
- `gc_stop()` cancels a sweep's compaction.
- digres calls both through `waiting()`
  ([`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 572).

**What is left.** A cancel waits out one flush, and another
compaction that this one waits behind: RocksDB looks at the flag
in neither wait.

**Tests.** `test_stats.cc` and `test_gc.cc` in sm1, `test_tree.cc`
in sm2 and in sm3, and `dg/test/vacuum_timeout.sh`. Each also runs
the work again to its end. The mvcc scenarios and the `.rel`
tests cannot express it: neither has an interrupt.

### 7.9 fx needs a host adapter between operators

**Fixed 2027-01-01.** `485813cb`.

**The fix.** `fx_exec_source()` and `fx_join_source()` make an
`fx_source_t` of an execution or a join, which the next one
reads. The source owns the execution, allocates nothing and
cannot fail. Its close writes the execution's counts where the
host says, and closes the execution. `fx_feed_t` and its two
functions are gone from digres.

**Tests.** `fx/test/test_source.cc` runs a join of two filters
under an aggregate, in memory and with a spill. The source
overwrites each batch at the next call. A failed read, a failed
filter, and a plan refused at each stage close each source once.
`test_nomem.cc` fails each allocation of such a chain in turn.

**What is left.** The plan that reads a source says its column
types again, and fx compares only their number.

**As filed.** `fx_feed_next()` in digres converts each operator
result into a source batch for the next operator.

**What closes it.** Let an operator supply a source directly.
Verify batch lifetimes and exactly one close on success and on
error.

### 7.10 fx plan text cannot express a join

**Fixed 2027-01-02 (was an open proposal).**
FX_REPORT.md. Pipelines and joins had separate
plan types, and only a pipeline had a text. digres wrote three
texts and four lists for a join, and put them together itself.

**Fix.**

- **`fx_tree_t`** is a source, a plan over one input, or a join
  of two. `fx_tree_compile()` reads it from a text, where a plan
  or a join may stand for the columns of a plan
  ([FX_DESIGN.md](fx/FX_DESIGN.md#the-text-of-a-tree)).
- **`fx_tree_open()`** runs it over one source for each leaf,
  with one memory limit, spill and cancel for the tree. Each
  join, and each plan with keys, gets an equal share of the
  memory.
- **An aggregate may have a name**, `(as name (sum x))`, for a
  plan above it to use.
- **digres sends one text** for a join under an aggregate.

A text that was valid is still valid, and has the same errors.

**Changed.** With no `GROUP BY`, a join in digres now has all of
fx's memory limit. It had half, though the aggregate over it
keeps one row.

**Left.** No call writes a tree as text: a host writes the text.

**Tests.** `test_tree.cc` runs a filtered join under an aggregate
from one text. It compares the rows and the counts of each node
with the same nodes put together by hand, and with a plain loop,
in memory and with spills. It also has each kind of join, an
inner aggregate, 19 bad texts, and 9 opens that fail and close
each source once. `test_nomem.cc` fails each allocation of a
compile and a run. `dg/test/fx_scan.sh` has the joins of digres.

### 7.11 fx reports filter errors only when the plan opens

**Fixed 2027-01-02.** `485813cb`.

**The fix.** `fx_plan_compile()` compiles the filter, and checks
that it is a bool vector of the source's columns. ty finds an
error at a place in the program that fx writes. fx notes where
each form of that program came from, and reports the line and
the column of the caller's text. A calc's error had two
positions, such as `2:2: 1:30: why`, and has the one place now.
`fx_open()` still compiles the programs, for a plan made without
a text. The second compilation takes about 0.5 µs.

**Tests.** `fx/test/test_text.cc` has ten bad expressions, and
puts an unknown name in the place of each atom of an expression
over three lines, in a filter and in a calc.

**As filed.** `fx_plan_compile()` checks the filter columns but
leaves compilation to `fx_open()`. Error positions refer to generated
text.

**What closes it.** Compile filters with the plan. Test that an
invalid expression reports its location in the caller's text.

### 7.12 fx ties cancellation checks to spill settings

**Fixed 2027-01-01.** The check hook is no part of `fx_spill_t`
now. Both plans have a field `cancel`, an `fx_cancel_t`, which
works with a spill and with none.

**It was.** A plan that had a check and no spill directory was
refused. With a directory, fx asked only once it had spilled, and
the error was `FX_ERR_SPILL`.

- fx asks before each batch it reads, from a source or from a
  file. A join also asks for each block of its table.
- A plan that is stopped fails with `FX_ERR_INTERRUPTED`, a new
  code.
- digres gives the check to the join and the aggregate. Its feed
  has no check of its own now (dg issue 38).

**Measured** on the optimized library, with everything in memory.
A join of 15 million build rows asked every 10 ms or sooner.

**What stays.** fx does not ask while the table of an aggregate's
groups grows. That took up to 0.25 s with 15 million groups.

Tests: "a host that stops a join in memory" in `test_join.cc`,
for each kind, and "a host that stops a plan with no spill" in
`test_fx.cc`. Each stops at every call of the check in turn. The
tests of a spill that is stopped stay, with the new code.
`dg/test/fx_scan.sh` already stops a join by a timeout.

### 7.13 fx borrows spill path strings for the execution

**Fixed 2027-01-01.** `dir` and `prefix` of `fx_spill_t` are
strings, not pointers. Each copy of a plan owns them, so a caller
can free its own when `fx_open()` or `fx_join_open()` returns.

**It was.** fx kept the caller's two pointers, and read them at
the first spill. A caller that had freed them could get an error,
or files in the wrong directory. digres kept its directory until
the end, and was right.

- An empty `dir` now means no spill, as null did. It was an error
  before. A hook or a prefix with no `dir` is an error still.
- digres keeps no directory of its own now.
- `ctx` must stay valid until the close, as `fx.h` now says.

Tests: "the host frees its strings" in `test_spill.cc` and
`test_join.cc`. Each frees the plan and blanks both strings
before the run. Both failed on the old code. SQL cannot express
the case.

### 7.14 fx does not state how to encode Boolean values

**Fixed 2027-01-01.** [`fx.h`](fx/include/fx.h) states it: a
Boolean is one byte, 0 or 1, in a batch and in a result. The byte
of a null or a dead row may be anything. fx does not look for
another byte, as this would cost each batch. The code did not
change: digres gives 0 and 1 already.

Tests, each with both values and with nulls over odd bytes:

- `test_fx.cc`: groups of a flat column, a dictionary and a calc.
- `test_spill.cc`: groups of two keys, in memory and in files.
- `test_join.cc`: each kind of join, in memory and in files.

`dg/test/fx_scan.sh` groups by a Boolean already. digres sends no
join on a Boolean to fx.

### 7.15 fx supplies too few execution statistics

**Fixed 2027-01-01 (was an open proposal)**, filed from
FX_REPORT.md at `485813cb`. digres counted the
batches of the source, and `EXPLAIN ANALYZE` showed nothing of
the rows, the groups or the spill.

**Fix.**

- `fx_exec_stats()` and `fx_join_stats()`
  ([`fx.h`](fx/include/fx.h)) give the rows in, the rows the
  filter dropped, the rows out, and the rows, bytes and levels of
  spill. The rows that a level of spill reads again are not rows
  in.
- `EXPLAIN ANALYZE` shows them
  ([`dg/WORKNOTE.md`](dg/WORKNOTE.md) step 573).

**Cost**, by callgrind on a batch of 10,000 rows, release flags.
No time was measured:

| Plan of one int4 column | Before | After |
| --- | --: | --: |
| `count`, `sum` | 190,366 | 190,371 |
| the same, with deleted rows | 188,379 | 195,904 |
| the same, with a filter | 284,768 | 269,772 |
| the same, with a key | 1,674,769 | 1,674,774 |

**Tests.** `test_fx.cc`, `test_spill.cc` and `test_join.cc` check
known counts. Plans that spill give the counts of plans that fit,
and the bytes are those of the files. `dg/test/fx_scan.sh` checks
`EXPLAIN ANALYZE` against the row store and the server's log. The
mvcc scenarios and the `.rel` tests cannot express it: neither
runs fx.

### 7.16 ty reports error details through several interfaces

**Fixed 2027-01-01.** `ty_errhint()` gives the hint of the
thread's last error, beside `ty_errnum()`, `ty_errmsg()` and
`ty_erridx()`. It is "" for an error with no hint, and each new
error clears it.

- ty now has the hints that digres kept: of `format()`, `LIKE`'s
  escape, `unistr`, base64, an interval's `to_char`, and a date
  field that the date order may explain.
- digres reads them by `ty_report_hint()`. It no longer compares
  the text of a message to choose a hint.
- The reason (`*dterr`, `*why`) and the detail (`ty_dch_error_t`)
  stay with the calls that give them, as the user chose.

**Tests.** `ty/test/test_error.cc`: the hint is per thread, is
cut to fit, and goes with the next error; a vector's error keeps
its row; each operation gives its hint. digres's tests of these
messages did not change.

### 7.17 ty requires host hooks for common date conversions

**Fixed 2027-01-01.** `ty_dtzone_default` in
[`ty_timezone.h`](ty/include/ty_timezone.h) is a table of zone
hooks for a host that uses ty's zones and has no abbreviations of
its own. It reads the thread's session zone. It knows each zone of
ty's database, the abbreviations of the session's zone, and `Z`.

- A NULL table still means a host with no zones.
- The formatting hooks needed no change: a NULL locale already
  gives English names and the C locale's symbols.
- digres keeps its own hooks, as its table of abbreviations is a
  setting.

**Tests.** `ty/test/test_dtzone.cc` reads the same texts by
explicit hooks and by the default ones, across both changes of
daylight time in New York, and compares them with the known UTC
times.

### 7.18 ty accepts integers for units, styles and flags

**Fixed 2027-01-01.** Units, date styles, interval styles and
field orders have an enum type each: `ty_unit_t`,
`ty_datestyle_t`, `ty_intstyle_t` and `ty_dateorder_t`. Each flag
that a call in ty's headers takes is a `bool`. A result that is 0
or 1, such as `*overflow` or `*isdst`, stays an `int`.

The values did not change. digres casts its settings at the call,
and asserts that PostgreSQL's constants are ty's. No call site had
its arguments swapped.

**Test.** `ty/test/test_datetime.cc` checks, as it compiles, that
a swapped style and order, and an integer for a unit, are refused.
Two flags next to each other are still both `bool`, so the
compiler cannot see a swap of those.

### 7.19 ty mixes public operations and implementation helpers

**Fixed 2027-01-02 (was an open proposal).**
TY_REPORT.md. Public headers listed slow paths
and error helpers with the operations, and `ty_datetime.h` had
text conversion with arithmetic.

**Fix.** Declarations moved; no function's code changed.

- **`ty_datetime_text.h`** has the text of date, time, timestamp
  and interval, in and out, and the zone hooks that it needs.
  `ty_datetime.h` has the calendar and the arithmetic.
- **`ty_cold.h`** has the 27 out-of-line halves of in-line
  operations. The headers include it, as the in-line bodies need
  them, and no host does.
- **`ty_datetime_part_unit_slow()`** is in `src/dtparse.h`: only
  a test calls it.
- **No export is gone.** Thirteen have no caller in sm, digres,
  aa or fx. [DESIGN.md](ty/DESIGN.md#2-the-call) lists them as
  reserved.

**Tests.** None new: the change is of declarations. Every part
builds, and the suites pass.

### 7.20 ty cannot estimate memory before creating a run

**Fixed 2027-01-02 (was an open proposal).**
TY_REPORT.md. `ty_run_new()` sizes the arrays of
each slot from the batch limit, and a host could not know the
bytes before.

**Fix.** `ty_run_size(prog, max_n)` gives the bytes that
`ty_run_new()` asks for. It makes nothing, and cannot fail. It
does not count what the allocator adds, nor the lists that
`ty_run()` makes of the rows that fail.

**Tests.** `test_eval_alloc.cc` counts the bytes that `operator
new` is asked for, and they are equal to the size. It has a
shallow program, one 30 deep, one with locals, one with constants
kept as vectors, and one of 16-byte values, at limits of 0, 1,
100, 2,048 and 10,000 rows. A run where no row fails asks for no
more.

### 7.21 aa: its interface is easy to misuse

**Fixed 2027-01-02 (was P3).** Found by the review of `aa/` at
`aa62cf48`. digres used [`aa.h`](aa/include/aa.h) correctly, but
seven points made a mistake easy. Five changed:

- **The view**: each check takes one `aa_view_t`, `{env, session,
  dbid}`, which says what each can be NULL for. digres makes it
  in `pg_global_view()`.
- **Temporary objects**: `aa_object_t` has a flag `temp`. Five
  calls are gone, and digres looks in one place for an owner or
  an ACL.
- **Outputs** are references. A pointer is a handle, or an output
  that can be NULL.
- **The class** of an object is an enum, `aa_class_t`. digres
  makes it in one place, which refuses any other catalog. No
  class has the default ACL of a relation by mistake.
- **The nesting level**: a debug build asserts that a change, or
  the commit of a subtransaction, is not above an earlier
  change. There is no `aa_subbegin()`: digres makes its session
  of aa at the first use, often inside a savepoint, so it would
  have to tell aa the level in any case.

Two points stay as they were:

- **A handle for the commit.** digres's commit is in three
  functions, so the handle would be in the session. The session
  already releases the commit order at its end. The calls that
  can fail are now `[[nodiscard]]`, and issue 6.10 states the
  rule.
- **Oids from `sm_cat_create_sequence()`.** It changes what a
  data directory has, for no gain to a user.

**Tests.** aa's tests of temporary objects use the flag, and also
abort the one that makes an object. `server.sh` grants on a
temporary table and view, and changes the owner of one, with and
without a rollback. sm, ty and fx have no part in it.

## 8. Test coverage

### 8.1 sm lacks a permanent DELETE variant of the write skew test

**Fixed 2027-01-02.** SM_REPORT.md, `485813cb`.

The regression for issue 1.88 used an update as the third write.
Now each layer runs the schedule with a delete too:

- the mvcc scenario `c41`, on versioned and chained stores;
- [`test_stamped_ssi.rel`](sm/rel/test/test_stamped_ssi.rel);
- [`stamped_ssi.sh`](dg/test/stamped_ssi.sh), in SQL.

With the fix of issue 1.88 undone, all three fail. `c41` then
fails on chained stores alone, where the bug was.

### 8.2 sm2 lacks direct tests of row and tree operations

**Fixed 2027-01-02.** SM_REPORT.md, `485813cb`.

The sm2 suite had no direct calls to `rel_seal()`,
`rel_read_batch()` or `idx_drop_tree()`. The new tests found no
bug.

- **A sealed row**, in [`test_rel.cc`](sm/sm2/test/test_rel.cc),
  on a versioned and a chained store. The row is gone for a later
  reader, and an older snapshot still reads it. A delete of it
  fails with `SM_ERR_SEALED`. The other rows are still read.
- **A sealed row's long value**, in
  [`test_toast.cc`](sm/sm2/test/test_toast.cc). With `hold`, its
  chunks go at `rel_release()`, and stay after `rel_forget()` and
  a rollback.
- **A batch with missing keys**, in `test_rel.cc`, on both kinds
  of store. Deleted rows, rows of another relid and a key past
  the last are missing. The order is ascending, descending, and
  ascending with a kept iterator.
- **A dropped tree**, in
  [`test_tree_index.cc`](sm/sm2/test/test_tree_index.cc). The
  trees on each side, an LSM index and the rows still read. An
  aborted drop leaves the tree.

Nine faults put in the three functions, one at a time, each fail
a test. An isolation scenario cannot express these: `mvcc` drives
sm1 alone.

### 8.3 sm lacks tests of file set and table failure paths

**Fixed 2027-01-01.** SM_REPORT.md, `485813cb`.

Issue 1.96 changed file set iteration, update cleanup and table
handles, with no tests of the failure paths. The code was right.
Each test below fails if its fix is taken out.

- **A disk error while a directory is listed**, in
  [`test_fileset.cc`](sm/sm1/test/test_fileset.cc). The test
  binary has a `readdir()` of its own, which fails on request. A
  commit succeeds and keeps the pending key. GC keeps the file
  set's key. An open works, and the next open does the rest.
- **An update that fails after one with the other `hold`**, in
  [`test_toast.cc`](sm/sm2/test/test_toast.cc). Another datum has
  the next TOAST id, so the write of the new datum fails.
- **A truncate that fails once the table is empty**, in
  [`test_table.cc`](sm/sm3/test/test_table.cc). The transaction
  gives the table a primary key on a dropped column, so the table
  does not open. The handle reads and writes after a rollback to
  a savepoint.

SQL and the `.rel` tests cannot cause these failures.

### 8.4 sm lacks a test for a refused database drop during an index build

**Fixed 2027-01-02.** SM_REPORT.md, `485813cb`.

`sm_rmdb()` checks for open sessions before it stops the workers.
No test had a session waiting for a build at that time. The code
was right.

**Test.**
[`test_drop_build.rel`](sm/rel/test/test_drop_build.rel) holds a
build at its first row, and another session waits for the index.
Two drops fail with `SM_ERR_INUSE`, and the index is still being
built. The build then goes on. The wait ends with no error, and
the index has every row it should. The test fails if the workers
stop before the check, and also if they then start again.

`rel` has new commands for it: `index-wait-start` and
`index-wait-join`, `build-hold` and `build-held`.

- The unit tests of sm1 to sm3 cannot express it: `sm_rmdb()` is
  in the C wrapper above them.
- digres cannot hold a build at a known point: it has no function
  of a user's for an index to call.

### 8.5 fx needs a reference test for random pipelines

**Fixed 2027-01-02.** A test only, in
[`test_random.cc`](fx/test/test_random.cc). It found no bug.

- A draw makes rows and the text of a plan from a seed: all eight
  types, nulls, dead rows, dictionaries, a filter, calcs, keys,
  and aggregates or columns to give. A plain loop, which calls
  neither fx nor ty, says what the plan must give.
- 800 draws run at three batch sizes each, at random memory
  limits with a spill. The rows, the counts and the errors with
  their rows are the loop's.
- A failure prints its seed. `FX_PIPE_SEED` and `FX_PIPE_DRAWS`
  run one draw again, or many: 12,000 more draws agreed.
- 16 of 20 faults put into fx one at a time are found. Of the
  others, one changes no result. Two are in the carry of a
  `decimal128` sum and one in an address that is not aligned,
  which `test_dec.cc` tests.
- The draws have no infinity, and no error in a filter:
  `test_fx.cc` tests the latter.

### 8.6 fx lacks ungrouped int8 and unused calculation cases

**Fixed 2027-01-02.** FX_REPORT.md, `485813cb`.
Tests only, in [`test_fx.cc`](fx/test/test_fx.cc). They found no
bug.

- **Ungrouped `int8`.** The test of issue 2.54 already checks
  `count`, `min` and `max` with nulls and dead rows. The new one
  has batches of nulls alone, before and after the values, and no
  value at all.
- **An unused calculation** that divides by zero gives no error,
  in a plan of aggregates, of groups and of rows. It gives none
  either when its only reader is itself unused. Each plan fails
  with `TY_ERR_DIVZERO` when something reads the calculation.

The tests fail if fx runs every calculation, if an unused one
marks its columns as read, and if no value gives no null.

### 8.7 fx lacks join key and unmatched row boundary cases

**Fixed 2027-01-01.** Tests only, in
[`test_join.cc`](fx/test/test_join.cc). They found no bug.

- A decimal64 or a decimal128 key is refused, as the only key and
  as the second of two.
- `FX_BATCH_MAX` unmatched build rows come as one batch, and the
  next call reports the end. One row more makes a second batch.
  Both hold for a right and a full join, with keys and with null
  keys.
- Issue 7.14 added the tests of Boolean keys.

### 8.8 fx needs tests of source and plan diagnostics

**Fixed 2027-01-02.** Tests only. They found no bug.

- **Batches**, in [`test_source.cc`](fx/test/test_source.cc): no
  row, too many rows, a column too few, a column too short or too
  long, no values, and a dictionary with no codes. A plan of
  columns, a plan of aggregates, and each side of a join refuse
  each with its message, and close each source once.
- **Plans**, in [`test_text.cc`](fx/test/test_text.cc): a second
  filter, an empty output list, an unknown clause, and an
  aggregate of two columns or of none, each with its line and
  column. `fx_open()` refuses a plan that gives nothing.
- **Names**: a table of every code up to `FX_ERR_LAST` and its
  name. A new code with no entry does not compile.

### 8.9 fx lacks spill depth and concurrency tests

**Fixed 2027-01-02.** FX_REPORT.md, `485813cb`.
The tests found no bug.

- **Depth**, in [`test_spill.cc`](fx/test/test_spill.cc) and
  [`test_join.cc`](fx/test/test_join.cc). A test can now lower
  the limit of ten levels (`fx_spill_levels`). An aggregation and
  each kind of join run with as many levels as they need, and
  give the same rows. With any fewer they fail with
  `FX_ERR_LIMIT`, and no file is left.
- **Two threads in one directory**, in the same files: two
  aggregations, and two joins of each kind. Each thread waits for
  the other at its first write and its first delete, so the files
  of both are there at once. Each gives its own rows. No path is
  of both, and no file is left. The thread sanitizer finds
  nothing.

Each test fails with a fault put in the code it checks: a level
too many or too few, or two executions with one file name.

### 8.10 ty needs repeatable SQL comparisons in the nightly run

**Fixed 2027-01-02.** The review of ty compared digres with
PostgreSQL, and its row store with its column store, by scripts
that were not kept.

[`sqldiff.py`](dg/test/sqldiff.py) makes both comparisons, and is
the job `sqldiff` of `nightly.sh`. It runs random queries on
PostgreSQL 18, on a row store table and on a column store table,
all with the same rows.

- **The queries** have an expression for each type that digres
  stores: operators, functions, casts, constants, `CASE`, nulls
  and aggregates. About a third of them can fail. One that fails
  is run again for a few rows, one at a time, and its SQLSTATE
  is compared.
- **The seed** is the date, so each night has another. Query `K`
  depends on the seed and `K` alone. `sqldiff.py --seed S --only
  K` makes it again.
- **The record**: the log has the seed and each difference. The
  work directory has the SQL of the tables and of the queries,
  the differences, and those that are expected, each with its
  reason.
- **What is expected** is in two functions of the script: the
  digits of a quotient or of a deviation, no NaN and no infinity
  in `numeric`, the rounding of a sum of floats, and which of
  some equal values is given.

It found issues 1.138 and 1.139. Each of six faults put in digres
on purpose was found in a run of 1,500 or 4,000 queries: two in
the zone map, one in `interval * f`, one in `left()`, one in
`count(x)`, and issue 1.138. The nightly job runs 20,000.

**Not covered**: joins, subqueries and window functions. Random
factors of an interval are left out. On ARM, GCC fuses the
multiply and the add of PostgreSQL's `interval_mul()`. This moves
some results by a microsecond.

### 8.11 ty needs independent checks of decimal results

**Fixed 2027-01-01.** Tests only. The checks found issue 1.126 (a
quotient is rounded twice).

- [`gen_vectors.py`](ty/test/gen_vectors.py) already worked out
  decimal results from Python integers, with a seed and with its
  rules stated. It calls neither ty nor digres. It now has 1,484
  more vectors: results at the largest value and one past it,
  products at the most places, ties of a fit to 17 digits, exact
  powers, the edges of a bucket, typmods, and the cast to an
  int8.
- Its rule for a fit to 17 digits rounded twice, as ty did before
  issue 1.64 (a cut `numeric` is rounded twice). It rounds once
  now. No older vector changed.
- [`test_eval_run.cc`](ty/test/test_eval_run.cc) compares values of
  `d64` and `d128` whose order is known, in every form: two
  scalars, two constants, two vectors, and a vector with a scalar
  on either side.
- The random programs take `d64` and `d128` too.
- 26 faults put into the code one at a time are all found. The
  tests before this change missed 6 of them.
- `exp`, `ln`, `log` and the real powers are computed in double,
  so they are checked to 12 digits only, as before.

### 8.12 ty lacks concurrent tests of time zone lookups

**Fixed 2027-01-02.** A test only, in
[`test_timezone.cc`](ty/test/test_timezone.cc). It found no bug.

- Two threads find all 341 zones of `tz_known.txt`, in one order,
  so that they ask for each new zone at about one time. They
  check each zone against the file. A third thread checks a zone
  found before, until the two end.
- Each check is of the name, the offsets, the abbreviation, the
  local fields, and the casts of `timestamp` and `timestamptz`.
- A zone is new once in a process, so the test runs itself in 10
  processes. They take 0.3 s in all.
- It passes under the thread sanitizer. It fails if the lookup
  takes no lock, and if `pg_localtime()` has one result for all
  threads.

### 8.13 ty lacks checks of every error name and the exact allocation limit

**Fixed 2027-01-02.** Tests only. They found no bug.

- **Names**, in [`test_error.cc`](ty/test/test_error.cc): a table
  of every code up to `TY_ERR_LAST` and its name. A new code with
  no entry does not compile. A number past the last is
  `TY_ERR_UNKNOWN`.
- **The limit**, in [`test_alloc.cc`](ty/test/test_alloc.cc): for `TY_VARLENA_MAX_LEN` bytes, `ty_vl_new()` calls a refusing
  allocator once, for 4 bytes more, and reports `TY_ERR_NOMEM`.
  One byte more is `TY_ERR_RANGE`, with no call.
- A wrong name, and a limit one too low, each fail a test.

### 8.14 ty lacks direct tests of several type operations

**Fixed 2027-01-02.** TY_REPORT.md, `485813cb`.

The original coverage run missed Unicode predicates, regression
state merges, the slow path for cube roots and number formatting.
Four cases in `ty/test` now call them directly. They found no
bug in ty.

- **Unicode predicates** (`test_unicode.cc`): characters of each
  kind, and the count of all that have each property. On
  2027-01-02, `ty_u_cased()` and `ty_u_case_ignorable()` agreed
  with Perl on every code point, and `ty_u_isalnum()` and
  `ty_u_isgraph()` with PostgreSQL 18.6.
- **`ty_float_regr_combine()`** (`test_float.cc`): 40 pairs cut
  at each place give the state of a single pass, also with an
  infinity or a NaN. Each sum that overflows is an error.
- **Cube roots** (`test_float.cc`): zeros, infinities, NaN and
  the extremes.
- **`ty_num_describe()` and `ty_num_to_char_digits()`**
  (`test_tochar.cc`): the texts that PostgreSQL 18.6 prints for
  a `numeric`.

### 8.15 aa: few tests of writers at once, and of a failure of sm

**Fixed 2027-01-02 (was P3).** aa had no test of several threads
that write, and only `sm_begin()` could be made to fail.

- **Many writers**: `test_concurrent.cc` runs 5,000 transactions
  in 4 threads. They change roles, memberships, owners and ACLs
  at random, and some abort. Each commit's changes go to a model
  in the order of the commits. The state in memory, `pg_global`
  read anew, and the state after a restart are the model's. This
  test reaches issue 1.137.
- **Each call of sm fails in turn**: `test_faults.cc` wraps 16
  functions of sm (`sm_wrap.cc`). It fails each call of a commit,
  an abort, a load and a draw of an oid. Nobody then has a
  privilege that they did not have both before and after, and
  `pg_global` is as the state in memory.
- **`sm_commit()` fails** with a role and an entry both changed:
  neither changes.
- **Two sessions make one row**: a membership, or a role of one
  name. The second fails with `AA_ERR_CONFLICT`.
- **`aa_objects_stale()`**: before and after another session's
  change, a revoke before the database's commit, and an abort.
- **The cases that no test reached**: the last oid, a `pg_global`
  that lacks a table, more than 4,096 masks of both kinds,
  `aa_can_set_role()` for the role itself and for a superuser, a
  temporary object's ACL, and a role reached in two ways.

The tests find 28 of 29 mutations of aa. The last changes nothing
that a caller can see: it keeps the commit order after a failed
`aa_commit()`, and the `aa_abort()` that must follow releases it.
The thread, address and undefined-behavior sanitizers find
nothing.

### 8.16 ty: two decimal overflow tests use invalid operands

**Fixed 2027-01-01 (was P3), reproduced at `aa02be71`.** With
`f = 1`, `gen_dec_edges()` in
[`gen_vectors.py`](ty/test/gen_vectors.py) multiplied `maxv + 1`
by `-1`. The first operand already exceeded the
[type's limit](ty/include/ty_decimal.h#L15). These were the only
products in `vectors.txt` exactly one past the limit in
magnitude for `d64` and `d128`.

**Fix.** They are `10^16 * -10` and `10^35 * -10` now, and both
give `TY_ERR_RANGE`. No other vector changed. No operand of a
decimal vector is past its type's limit.

### 8.17 fx: the reference loop evaluates an unused calculation

**Fixed 2027-01-02 (was P3).** Reproduced at `430f07d2` after `bbbcc1f6`.
Run from `fx/` to reproduce.

```sh
FX_PIPE_SEED=1769213 FX_PIPE_DRAWS=1 build/test_fx -tc='random: pipelines against the loop'
```

In [`test_random.cc`](fx/test/test_random.cc), `random_calc()`
chooses a second operand before it chooses a cast. The cast
reads only `c0`, but `needed_calcs()` also marks `c2` as used.
The loop adds 5 to `c0` for `c2` and expects an overflow.
The executor skips `c2` and returns the correct result.

**Fix.** A `WIDEN` has no second operand, in `random_calc()`.
The other operations of one operand had none. The draw above
passes now.

### 8.18 fx: a different seed can fail the coverage check

**Fixed 2027-01-02 (was P3).** Reproduced at `430f07d2` after `bbbcc1f6`.
Run from `fx/` to reproduce.

```sh
FX_PIPE_SEED=526 FX_PIPE_DRAWS=800 build/test_fx -tc='random: pipelines against the loop'
```

All 800 draws agree with the reference loop. Only three
runs give a sum overflow. The check in
[`test_random.cc`](fx/test/test_random.cc) requires at least
six for any 800 draws.

**Fix.** The coverage checks run only with the default seed and
number of draws. The results are checked for every seed.

### 8.19 ty: two floating-point tests accept zero for a wrong result

**Fixed 2027-01-02.** Reproduced at `ed7130a0` after `14a5b131`.
Two tests of issue 8.14 in
[`test_float.cc`](ty/test/test_float.cc) passed with a zero in
place of the right result.

- **The cube root of `5e-324`**, about `1.7e-108`. The default
  scale of `doctest::Approx` allows an absolute error of `1e-15`
  near zero. Its scale is now 0.
- **The last regression merge**, whose `sxx`, `syy` and `sxy` are
  infinite. The tolerance was infinite too. `check_regr()` now
  applies it to a finite number alone.

Each of these zeros now fails its test, and so does an infinity
of the wrong sign.

### 8.20 dg: sqldiff accepts a wrong sign in an exact aggregate

**Fixed 2027-01-02 (was P3).** With seed `20270102`, query 9949
selects `max(n)` and `stddev(n)`. A maximum of `-9946.640` in
place of `9946.640` passed: the tolerance for the deviation was
given to each numeric column of the query, and opposite values
have equal squares.

**Fix.** [`sqldiff.py`](dg/test/sqldiff.py) knows the expression
of each column, and gives a tolerance only to the column that
needs it. A filter's text gives none.

- The squares are compared for `stddev` alone, not for a
  variance.
- A negative deviation or variance is always a difference.

**Tests.** [`sqldiff_test.py`](dg/test/sqldiff_test.py), a stage
of dg's `make test`, needs no server: it gives the answers of the
three tables. A wrong sign or digit of the maximum, and a wrong
sign of the deviation, are each found.

### 8.21 dg: sqldiff misses SQLSTATE differences in aggregates and DISTINCT

**Fixed 2027-01-02 (was P3).** With seed `20270102`, query 9267
selects `distinct split_part(ct, 'a', 0)::float4`, which fails on
all three tables. Another SQLSTATE on the column store alone was
not found. When all three fail on many rows, the codes can differ
by design, as each store can meet another row first. Only queries
of plain rows were run again for single rows.

**Fix.** Each query of a table, of any shape, has a place for the
condition that names a row. If it fails on all three, it is run
again for the same four rows on each, and the SQLSTATE is
compared.

**Tests.** `sqldiff_test.py` makes 3,000 queries. For each that
reads a table, it lets the column store alone give another
SQLSTATE, and the run finds it.

**Not covered**: an SQLSTATE that only some rows give, if none of
the four has it. Of 20,000 queries from seed `821`, 1,355 failed
on all three tables, and for 461 of them none of the four rows
failed. An overflow of a sum over many rows is one such case.

### 8.22 dg: sqldiff generates invalid pattern expressions

**Fixed 2027-01-02 (was P3).** Of 20,000 queries from seed
`20270102`, 142 had a pattern that is no SQL, and PostgreSQL 18
refused them with `42601`. digres did too, so the comparison
passed and tested nothing.

- In 82, `regexp_replace` kept the choice `['[a-c]+'|'^.']`, as
  the bracket in the first pattern hid it.
- In 60, the first choice of a pattern for `LIKE` was no text at
  all. It is now the empty pattern, `''`.

**Fix.** Both choices are made. A query that PostgreSQL refuses
with a code of class 42 (a syntax error, or no such column,
operator or type) is now a difference, so an invalid form fails
the run. None of the 20,000 queries is invalid now.

**Tests.** `sqldiff_test.py` looks for a choice that is left, for
a `LIKE` with no pattern, and for each pattern. It also gives the
run an invalid query, which fails it.

A seed's queries are not those of before: query `K` of an older
seed needs the older script.

### 8.23 sm1 lacks a stress test of writers beside constant sweeps

**Open (P3).** Found 2027-01-02, by asking how issue 1.91 (a
committed row can read as aborted) passed every test. By
reading, no test that is kept runs writers beside sweeps of
`CF:txn` in a loop.

- **What found the bug with no hook was not kept.** It was a run
  by hand: 200 writers, a sweep with no pause, a commit cache of
  2 entries and a `ts_lease` of 7. It lost 523 rows in 50,434
  tries. With the default lease, no run lost a row
  ([`MVCC_BUG.md`](MVCC_BUG.md#42-threads-with-no-hook) §4.2).
- **The test with a hook** in
  [`test_chain.cc`](sm/sm1/test/test_chain.cc) runs the sweep at
  the one point where the bug was. It cannot find a race at
  another point.
- **The scenario `e06`** runs writers beside compaction, but no
  sweep. Its writers only add to three counters.
- **The loss is silent.** An unknown `xid` means "aborted", so a
  reader raises no error. Only a check of the rows can find it.

**What closes it.** A job of `nightly.sh` that runs sm1 with many
writers, a sweep with no pause, a small commit cache and a short
lease.

1. Each writer updates and deletes keys of its own. It commits,
   aborts, or rolls back to a savepoint, at random.
2. A model keeps what each key must have. Each writer reads its
   keys after each transaction, and compares them.
3. Readers with an older snapshot check that their rows stay the
   same.
4. It runs on a versioned and on a chained store.
5. A failure prints its seed and its settings. The threads make
   each run differ, so the seed gives the same work, not the same
   order.

**Check of the test.** Undo the fix of issue 1.91: the test must
fail within the time of the job.
