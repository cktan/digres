# GC: the Garbage Collector

The Garbage Collector reclaims what no snapshot can see: dead
versions, tombstones, the column families of dropped stores, and
status records no version needs. It rides on RocksDB compaction,
and one worker thread a database does what a compaction cannot.
Its code is `sm1/src/gc.cc`. Its queues and counters are in
`db_t` (`sm1/src/db.h`). `chain_report()` and `chain_repair()`
are in `sm1/src/chain.cc`, and `xct_drop_committed_records()` is
in `sm1/src/xct.cc`.

---

## 1. Design

### 1.1 What is garbage

| Garbage | Who finds it | Who removes it |
| --- | --- | --- |
| a version of an aborted or crashed transaction | the compaction filter | the filter (§4.1) |
| a committed version superseded by a newer one every live snapshot sees | the filter | the filter (§4.1) |
| a tombstone every live snapshot sees, and what it covers | the filter | the worker's SingleDeletes (§5) |
| a chained key's newest version, left by a dead transaction | the filter | the worker's repair (§4.2) |
| a chained key's older version no snapshot reaches | the filter | the filter (§4.2) |
| a dropped store's column family | `sm1::rmstore`'s commit | the worker's `DropColumnFamily` (§6) |
| a COMMITTED or ABORTED record no version needs | the worker, by the size of `CF:txn` | the sweep (§8) |

A **version** is one entry in a key's MVCC chain (ROWSTORE.md). A
**tombstone** is a version that records a delete. A **stamp** is
the `commit_ts` that the filter writes into a version's header in
place of its `xid`.

The filter is a RocksDB compaction filter. Compaction already
visits every key, so collection adds no pass of its own. There is
no vacuum thread for versions. The dead entries of a B-tree Index
are not this module's: BTREEINDEX.md's btree reaper removes them
(§13 has it beside the row reaper).

### 1.2 Why a version carries a stamp

A stamped version answers visibility with no status lookup. So
over time most versions need neither the commit cache nor
`CF:txn`, and these are consulted mainly for the recent tail. The
stamp is also what lets the sweep delete a status record (§8).

### 1.3 What riding on compaction costs

- **Space is not reclaimed promptly.** A workload that writes and
  aborts heavily and triggers no compaction holds dead versions.
  The operational answer is `sm1::compact`, which is SQL's
  VACUUM.
- **Stamping is not prompt.** The filter runs only where
  compaction goes, and no task stamps on a schedule of its own. A
  new version starts at the top of the tree and is compacted
  soon, so for ordinary writes the gap is short. A version in a
  file at the bottom of the tree is reached only by the sweep's
  pass. A bulk load's ingested files land there, so their rows
  lean on the commit cache and `CF:txn` for a long time, and a
  load's dead versions wait for that pass
  ([`BULKLOAD.md`](BULKLOAD.md)).
- **Records linger.** Below a million records nothing is swept. A
  database with modest traffic keeps every commit record, tens of
  megabytes at most.
- **Collection inherits compaction's cost.** DBMGR.md assesses
  moving that work to another machine.

---

## 2. A worked example

A key `k` in a plain store has three committed versions. Reader R
holds snapshot 85.

```
T1: insert(k, "a")    commit_ts 70
T2: update(k, "b")    commit_ts 80
R:  begin             snapshot 85
T3: erase(k)          commit_ts 90
```

The watermark is 85. A compaction meets the versions newest
first:

| Version | Rule | Result |
| --- | --- | --- |
| tombstone, 90 | committed above the watermark | kept as it is |
| `"b"`, 80 | the newest at or below the watermark | kept, stamped 80 |
| `"a"`, 70 | older than that | dropped |

R ends, and no snapshot is left. The watermark is `visible_ts`,
say
95. A second compaction:

| Version | Rule | Result |
| --- | --- | --- |
| tombstone, 90 | the newest at or below the watermark, and a tombstone | kept, stamped 90, queued for purge |
| `"b"`, 80 | older than that | dropped |

The worker then writes a SingleDelete of each version from the
tombstone's key to `k | FF×12`. That removes the tombstone, and
every older version in a file the compaction never saw. The
status records of T1, T2 and T3 stay in `CF:txn` until a sweep.

---

## 3. The watermark

`gc_watermark` is the oldest registered snapshot, or `visible_ts`
if none is registered (`db_watermark()`). `sm1::gc_watermark`
gives it to a level above. A version committed at or below it is
seen by every snapshot.

A snapshot is registered in `db_t::snapshots`, a multiset, in
these cases:

- `sm1::begin`, at every isolation level (`db_take_snapshot()`);
- a restored prepared transaction, at open
  (`db_register_snapshot()`).

A prepared transaction keeps the registration its session made. A
transaction releases its snapshot when it ends. A cursor's
snapshot is never older than its transaction's begin snapshot, so
the begin snapshots suffice. A session set with
`sm1::set_no_transaction` has no snapshot and holds nothing back.

Rules:

- **No snapshot lands below a watermark in use.** Taking a
  snapshot and registering it happen under `snap_mu`, the mutex
  the watermark is read under.
- **The watermark never moves backwards.** A new snapshot is
  `visible_ts`, which is at or above every snapshot already
  counted.
- **A read-committed transaction counts at its begin snapshot for
  its whole life,** between statements too, because its writes
  are checked against that snapshot (ROWSTORE.md). If the
  watermark passed it, the purge could remove a delete committed
  after `sm1::begin`. A later write of that key would no longer
  meet a commit after its snapshot, and the check would pass
  without the re-read. So an idle open transaction holds back GC,
  as in any MVCC engine.

**The stuck-snapshot warning.** Each registered snapshot records
when it was taken. Each GC run warns once about a snapshot older
than `stuck_warn_secs`, 60 seconds. That is the operator's signal
for the classic MVCC trap: an idle transaction, a forgotten
cursor, or a transaction in doubt.

---

## 4. The compaction filter

Each store CF has its own factory, `gc_factory_t`, which knows
the CF's storeid for the queues. It makes one `gc_filter_t` for
each compaction, and RocksDB gives each compaction thread its own
instance, so the state for each key needs no lock. The filter
judges against the watermark at the compaction's start.

`Filter()` looks at the key's class byte (DBMGR.md):

- Class `0x04`, a page: keep it as it is. A page is no version,
  and holds no xid.
- Class `0x01` or `0x02`: go to `filter_chained()` (§4.2).
- Class `0x00`: apply §4.1.

### 4.1 Versioned keys

The filter sees a key's versions newest first. For each version:

1. If the value does not decode, keep it, and count a doubt
   (§4.3).
2. If it is unstamped, resolve its writer (`xct_status()`,
   DBMGR.md).
3. If the writer is dead, drop the version.
4. If the writer is in flight, keep the version as it is.
5. If the status lookup failed, keep it, and count a doubt.
6. If it committed above the watermark, keep it as it is. Some
   live snapshot may not see it yet.
7. If a newer version of the userkey at or below the watermark
   was already seen, drop it. Every live snapshot sees that newer
   one.
8. Note this version as the userkey's newest at or below the
   watermark.
9. If it is a tombstone, queue `(storeid, version key)` for
   purge, and wake the worker. Keep the tombstone.
10. If it is unstamped, stamp it: flags with `version_stamped`
    set, `commit_ts`, then the payload.

Past step 6, a version is committed at or below the watermark, so
only those are purged or stamped. A move's tombstone keeps its
`version_moved` flag when stamped, and is purged as any tombstone
(ROWSTORE.md).

The in-flight step must come before them. Compaction runs at any
time, over versions of running transactions too, and such a
version has no `commit_ts`. A stamp there would make readers skip
status resolution and see an uncommitted write, and it would
outlive an abort.

### 4.2 Chained keys

`filter_chained()` judges a chained store's keys (ROWSTORE.md). A
chained key's newest version is CURR, class `0x01`. Its older
ones are OLD, class `0x02`, reached through the chain. An OLD
entry's **displacer** is the transaction that replaced it. Each
entry's `displaced` field holds that xid, then the `commit_ts`
once stamped (`chain_displaced_stamped`). An **unlinked** entry
(`chain_unlinked`) is one no chain reaches any more. Its
`displaced` field holds the timestamp it was unlinked at.

For a CURR version:

1. If the value does not decode, keep it, and count a doubt.
2. Find the writer's fate, from the stamp or `xct_status()`.
3. If the writer is dead, keep the version, and report the key
   (`chain_report()`). The worker puts back the version before
   it.
4. If the writer is in flight, keep it.
5. If the status lookup failed, keep it, and count a doubt.
6. If it committed above the watermark, keep it.
7. If it is a tombstone, drop it. No purge is queued.
8. Stamp it, and set its `prev` to 0. A version that has its
   stamp already loses its `prev` too.

Step 8 cuts the link because every snapshot sees this version,
so no reader follows its `prev`. With the link, a read would
queue the key for the row reaper, which writes the whole row
again (§13.5). The entries behind the cut link go by the OLD
rule. They can wait longer for it: CURR and OLD are apart in key
order, so a compaction can rewrite one and not the other. The
reaper does not find an entry behind a cut link.

Step 7 differs from §4.1 because a chained key has one RocksDB
key for its newest version. When a filter drops a key, RocksDB
writes a delete over it, so no older entry of that key comes
back. A versioned key's older versions are other RocksDB keys.
The chain behind a dropped CURR tombstone goes by the OLD rule.

For an OLD entry:

1. If the value does not decode, keep it, and count a doubt.
2. If it is unlinked, drop it once the watermark has reached its
   timestamp. A reader on its way to it is older than that
   timestamp.
3. Find the displacer's fate, from the stamp or `xct_status()`.
4. If the displacer is dead or in flight, keep the entry, and
   stamp its own writer if that committed. A dead displacer's
   version still points to the entry until the repair unlinks it.
5. If the displacer committed at or below the watermark, drop the
   entry. No snapshot needs it, nor anything older in its chain.
6. Else keep it. Stamp the displacer's `commit_ts`, and its own
   writer's if that committed, so the sweep may delete their
   records.

A failed status lookup in steps 3 to 6 keeps the entry, and
counts a doubt.

**What queues a key.** Two callers queue a chained key whose
newest version is dead (`chain_report()`): the filter, in step 3
above, and a reader. A reader that passes a dead CURR version
queues its key. The point read, the batch read and the cursor do
it, but not for a temporary store. A reader finds the writer
dead only when its snapshot is past the version's `wts`. A
version above every snapshot is passed with no lookup, and
waits until a later commit moves the snapshots past it. Both
callers use the hint queue (§4.6).

**The repair.** `chain_repair()` runs on the worker. For each
queued key:

1. Skip the key if its store is gone.
2. Take the key's write latch, so no write of it comes between.
3. Call `chain_restore()` with the dead xid (ROWSTORE.md). It
   puts back the newest version not written by that xid, and
   unlinks the old entries passed. A key queued twice finds
   nothing to do.

A failure is logged. The next compaction that meets the version
reports it again.

### 4.3 Doubt

A version the filter cannot judge is kept untouched: an
undecodable value, or a failed status lookup. Keeping a version
is always safe. The filter counts it in `gc_filter_errors`, which
forbids a sweep from trusting its pass (§8.2), and reports the
count once a compaction, when the filter is destroyed.

### 4.4 Before the database is open

Compactions can start inside `DB::Open`, before the handles and
the active table the filter reads exist. So until `gc_ready` is
set, the factory hands out `keep_all_filter_t`, which keeps
everything. `db_open()` sets `gc_ready` after recovery
(DBMGR.md).

### 4.5 Temporary stores

A temporary store's CF is in the temporary instance, and has this
same filter. It reads the watermark and commit cache of the
database that made it. Its purges and repairs write with no log,
as any of its writes does (`store_write_options()`). DBMGR.md
gives the order a database closes in, which waits out such a
compaction.

### 4.6 The hint queues

The filter and readers queue what they find and cannot do: a
dead chained version to put back (`repairs`, §4.2), a tombstone
to purge (`purges`, §5). A queue is a hint, so it may not grow
without bound. A key it drops is found again by the next
compaction that meets it, or by the next reader. Both queues are
a `hint_queue_t` (`sm1/src/hintq.h`) with a lock of its own.

A record is the store, the writer's xid (0 for a purge) and the
key. A queue holds:

- one buffer of 32 MB, made by the first push. Untouched pages
  cost no memory.
- a 1-bit Bloom filter with one hash function, over the store
  and the key: 2^23 bits, 1 MB.

To push a key:

1. Hash the store and the key, and load the filter's word. If the
   bit is set, stop.
2. Set the bit with an atomic `fetch_or`. If another caller set
   it first, stop.
3. Under the queue's mutex, make the buffer if none exists.
4. If the record does not fit, clear the bit and stop.
5. Append the record.

To take the queue, the worker does this, once in each run:

1. Under the queue's mutex, hand the buffer to the worker and
   leave none.
2. In the same hold, clear every bit of the filter. A push that
   set its bit before this appends to the next buffer.
3. Read the records without the lock.

A key met again after a take is queued again, and its second
repair or purge finds nothing to do. A push that set its bit just
before a take appends to the next buffer with its bit cleared: a
second push of the key then queues it again, in the same batch.
That is harmless too. One hash function is what
makes the clear safe: with two or more, clearing a bit could
hide another key (BTREEINDEX.md §9.4). Two keys that share a bit
are one: the second is not queued, and the next compaction or
reader meets it again. A dead version has no mark in the data to
find it by, as a btree leaf has, so this is the only backstop.

---

## 5. The tombstone purge

**Why the filter cannot drop a tombstone.** A tombstone every
live snapshot sees is never superseded, so §4.1 keeps it forever,
one record for each deleted key. The filter cannot drop it, not
even at the bottommost level. RocksDB picks compaction inputs by
its own key, the full version key. So older versions of the
userkey may sit in an adjacent file or another subcompaction this
filter never sees, and dropping the tombstone would resurrect
them.

**The purge.** The worker drains the queue (`purge_one()`):

1. Read the versions in `[tombstone, class | userkey | FF×12)`,
   with no snapshot: the tombstone and every older version of
   the key still there. A later write of the key has a larger
   `wts`, sorts before the tombstone, and survives.
2. Write a SingleDelete of each, in one batch, at low priority
   (`WriteOptions::low_pri`): when compaction is behind, RocksDB
   slows the purge, not the sessions' writes.

- A store already gone is skipped.
- A failed purge is logged. The tombstone stays, and the next
  compaction that meets it queues it again.
- A SingleDelete does not affect RocksDB snapshots taken before
  it: a pin's or a cursor's iterator keeps what it sees.

**Every deletion of a version key is a SingleDelete**
([`PURGE_PLAN.md`](PURGE_PLAN.md)). A version key is written
once: its `wts` is a new timestamp for each write. So a
SingleDelete and its Put go together at the first compaction that
meets both, at any level, where a Delete must reach the bottom
level. RocksDB's contract forbids a Delete and a SingleDelete of
one key, and enforces it (`enforce_single_del_contracts`): a
compaction that meets both fails. So:

- The filter removes a version key with `Decision::kPurge`,
  which RocksDB turns into a SingleDelete (`FilterV2()`). A
  chained key, CURR or OLD, is written more than once, and is
  removed with `kRemove`, a Delete.
- A savepoint's rollback erases its version by a SingleDelete.
- The purge erases by SingleDelete. A version the filter erases
  meanwhile gets two; RocksDB's compaction skips the first.

**The queue holds a key about once** (§4.6). Each compaction
that meets a tombstone before its purge queues it again; a mass
delete's level-0 files are met by many, and a queue that kept
every one held each key about 25 times. The filter of the queue
stops a key already queued. It is a best effort, not a promise:
a key that shares a bit with a queued one is dropped, and a push
that races a take can queue a key twice. The worker empties the
queue and the filter together, so a key met again after that is
queued again. A second purge of a key reads no version, as the
first erased them, and writes nothing. The queue is bounded: a
full buffer drops the key.

**The queue is volatile.** An entry lost to a crash is queued
again by the next compaction that meets the tombstone.

**One key's versions a purge.** The range ends with the key's
oldest version. A range across keys would cover every version of
any key between them: live rows the filter never saw, as they may
sit in files outside the compaction.

**Range tombstones are not free.** Each is one that
`RangeDelAggregator` must consider on reads that overlap it, and
RocksDB warns that many in a memtable degrade reads. The purge
writes none. A loaded store's rollback and a dropped index write
some, so a store CF's memtable is flushed once it holds
`store_max_range_deletions` (1,000) of them: RocksDB's
`memtable_max_range_deletions`, set on every store CF.

**Warning: a store CF must have no `row_cache`.** `DeleteRange`,
which a loaded store's rollback and a dropped index use, returns
`Status::NotSupported()` with one.

---

## 6. Store drops

`sm1::rmstore` deletes the store's catalog row (DBMGR.md). The
tombstone carries no storeid. So commit queues the storeids in
`T.dropped` with its `commit_ts` (`gc_queue_drops()`). Once the
watermark reaches that commit, the worker calls
`db_drop_store_cf()`. An older snapshot reads the store through
the same storeid until then.

**A drop under the caller's lock goes at its commit.** With
`locked`, `sm1::rmstore` takes the caller's promise that nothing
reads the store from then on. sm3's `DROP TABLE`, `TRUNCATE` and
rewrite make it: the table-oid lock X keeps every reader out
until the commit, and a reader after it reads the table's
definition at the newest state, so it finds no table, or the new
store (CATALOG.md §2.2). Then:

1. The commit hands the store to the entry point's session
   (`committed_drops`), with the flag its handle sets once its
   files are deleted, then queues it as any drop. The flag is
   taken first: the queue may drop the store before step 3.
2. sm3 calls `sm1::finish_drops` after the commit, outside the
   catalog's mutex.
3. `finish_drops` takes X on the store, in a transaction of its
   own for the lock, and drops the CF. The commit let go of the
   drop's X, and the store is registered until this drop, so a GC
   run may have taken IX on it to repair or purge a key
   (`gc_store_try`): X waits for that run's writes, and a run
   after finds the store gone. Without it, the run's write met a
   dropped CF, and RocksDB failed the whole write group, a commit
   record's with it, which aborts the process.
   If an interrupt ends the wait for X, `finish_drops` leaves the
   store to the queue: the GC worker drops it in its next run,
   before that run writes to any store.
4. `finish_drops` lets go of X, and waits until the handle's last
   copy is destroyed: RocksDB has then deleted its files. The wait
   has a limit (below).
5. The queue's entry later finds the store gone.

A crash between the commit and step 3 leaves a CF with no
catalog row, which the orphan sweep drops at the next open: the
catalog row's delete, in the commit's batch, is the drop's
durable record. An older snapshot that reads the store through
sm1 alone, with no lock, finds its CF missing (`SM_ERR_CORRUPT`):
the caller broke its promise.

- **The queue is volatile.** An entry lost to a crash is caught
  by the orphan sweep at the next open (DBMGR.md).
- **A prepared drop** commits from its record's `dropped` list,
  after a restart too.
- **A temporary store** is dropped at commit, as no other session
  can read it. Its entry in the queue then finds it gone.
- **A store made and aborted** is dropped by the abort or the
  rollback, and never reaches this queue.

`db_drop_store_cf()` takes the store out of `db_t::stores` under
`store_mu`, and then drops the CF with no lock held (DBMGR.md
§7.6). A failed drop is logged, and the orphan sweep catches the
CF. Two threads can drop one store: the GC worker, and
`finish_drops`. The second finds no store and drops nothing.
`finish_drops` then waits for the `gone` flag below.

**When the files go.** RocksDB keeps a dropped CF's files until
its last handle is destroyed, and the last copy of `store_t`
destroys it. The thread that destroys it deletes the files
(`ColumnFamilyHandleImpl`'s destructor), and `cf_owner_t` then
sets its `gone` flag, which `finish_drops` waits for. A copy is
held for a moment only:

- **A session's `store_handles` entry** holds the handle within a
  transaction, and only weakly between transactions and after a
  rollback to a savepoint (DBMGR.md §7.6). So a session that let go
  of its locks keeps no files.
- **The `CF:txn` sweep** takes each store's handle only while it
  compacts that store. A store dropped meanwhile is passed over.
- **Statistics, the GC worker and the reapers** hold a copy for
  one call or one pass. A drop under its X waits for the reapers'
  and the GC worker's IX anyway (LOCKMGR.md §2.3).

**The wait has an end.** The caller can hold what a copy's holder
waits for: digres holds aa's commit order across the call. So
`finish_drops` goes on without the files after 10 seconds, which
it logs, or at an interrupt that stops the caller
(`sm_should_stop()`). The drop stands, and the files go with the
last copy.

**Buffer pool frames.** A drop does not walk the frames. A
dropped store's frames age out. No frame can be mistaken for
another store's, as a storeid is never reused (BUFMGR.md).

**File sets.** `db_drop_store_cf()` also removes the store's
directory of file sets, `colstore/<storeid>`, outside `store_mu`
([`COLSTORE.md`](COLSTORE.md#45-file-sets) §4.5). A crash between
the drop and the removal leaves a directory with no store, which
the next open removes
([`COLSTORE.md`](COLSTORE.md#13-durability-and-gc-of-files) §13).

### 6.1 The files of a file set

A file set's key (class `0x05`) is judged by the filter as a class
`0x00` key is. A pending file set's key (class `0x06`) is no
version, and the filter keeps it as it is, as a page.

GC deletes a file set's files at one point: **its erase is at or
below the watermark.** The filter queues the tombstone for the
purge, as any tombstone. `purge_one()` does these steps:

1. Unlink the files. If one cannot be unlinked, stop: the
   tombstone stays, and the next compaction queues it again.
2. Delete the key's versions.

The unlink comes first, so a crash between the two leaves no file
that no key names. A dead put needs nothing of GC: an abort or a
rollback to a savepoint unlinks the files its transaction wrote,
from the transaction's list, and after a crash the open unlinks
them by their pending keys
([`COLSTORE.md`](COLSTORE.md#13-durability-and-gc-of-files) §13).

---

## 7. The GC worker

One thread a database (`gc_main()`) runs `gc_run_once()` when
woken, and at least once a second. `db_open()` starts it, and
`~db_t` stops it first of all. Three events wake it:

- **The filter queues a purge.**
- **A commit queues a drop** (`gc_queue_drops()`).
- **The watermark passes a queued drop.** `db_release_snapshot()`
  compares the new watermark with `drops_next`, the oldest
  `commit_ts` in `drops`. The dropping transaction's own
  snapshot is the usual one: it ends after the commit queues
  the drop.

The last two are kicks (`gc_kick()`): they set `gc_kicked` under
`gc_mu`. The worker clears the flag before each run, and does not
sleep while it is set. So a kick during a run starts another run
at once, and is not lost.

A run does these steps, under `gc_run_mu`, one run at a time:

1. Take the watermark once, for the whole run.
2. Take, under `gc_mu`, the drops the watermark has passed.
3. Drop each of those stores (§6).
4. Take the queued purges and repairs (§4.6).
5. Put back the chained keys compaction found dead (§4.2).
6. Purge the queued tombstones (§5).
7. Release the IX on the stores that the run repaired or purged
   ([`LOCKMGR.md`](LOCKMGR.md) §2.3).
8. Free the SSI nodes the watermark has passed (`ssi_cleanup()`,
   XCTMGR.md).
9. Warn about stuck snapshots (§3).
10. Finish a pending `CF:txn` sweep, or start one past its
   threshold (§8).

Drops come first, so that the rest of the run does not delay the
space. A purge or a repair of a store dropped in step 3 finds its
CF gone, and is passed over. A queued drop still waits for the
run in progress, and for a sweep's compaction pass (§8.6). A
session that drops a store in `finish_drops()` (§6) waits for X
on it. So the run releases its IX before the sweep, which can be
long.

The worker does not flush after a batch of purges. It runs at
least once a second, so a delete-heavy workload would flush every
store it touched about once a second, however few range
tombstones it wrote. That is dozens of tiny level-0 files a
minute, which keep level-0 compaction busy and can stall writes.
The flush also waits, and it would hold the rest of the run
behind it.

Tests call `gc_run_once()` directly, to run GC synchronously.

---

## 8. The `CF:txn` sweep

A COMMITTED record can go once every surviving version of its
transaction carries a stamp. §6.6 of DBMGR.md, step 0, then
answers for them. The sweep guarantees that condition. An ABORTED
record exists only for a prepared transaction that aborted. It
can go at any time: step 4 of that rule gives the same answer
without it. The sweep deletes every one. It never deletes a
PREPARED record.

### 8.1 The argument

1. Record `W0`, the watermark. Then run a full compaction pass
   over every store CF, memtables first.
2. Every committed version with `commit_ts <= W0` was first
   written before the pass began. The filter visited it with a
   watermark at or above `W0`. So it was dropped or stamped.
3. A copy of such a version may go in after the pass, where no
   filter is sure to visit it. So whoever makes a copy stamps it
   (the rule below).
4. Once the pass completes, and every iterator created before it
   began has been released, drop the COMMITTED records with
   `commit_ts <= W0`. An older iterator can still read unstamped
   copies from before the pass.

**A copy carries its stamp.** A chained store copies a version
that is there already: an update moves CURR to OLD, a rollback
puts OLD back in CURR, and the row reaper writes CURR again. The
rule has two parts:

- The copy of a committed version is stamped with its writer's
  `commit_ts`.
- That `commit_ts` comes from a status found in the read epoch in
  which the version was read. After the epoch, the status record
  may be gone, and the same question gets the answer "dead". So
  `chain_write()` keeps what `chain_latest()` found, and
  `chain_restore()` and the row reaper hold an epoch.

Only its own writer copies a version not yet committed. That
writer then commits above `W0`, so its record stays. A versioned
store writes each version once, and copies none.

**The watermark at the pass's start matters.** A version with
`W0 < commit_ts <= gc_watermark_now` may have been kept
unstamped. Dropping its record would make it resolve as dead.

### 8.2 The steps

`sweep_txn_locked()` runs with `gc_run_mu` held, and returns the
records deleted, 0 while pending, or -1:

1. With no sweep pending, return 0 unless asked to start.
2. Record `W0`, and the count of `gc_filter_errors`.
3. Take every store from `db_t::stores`. That includes temporary
   stores and chained stores.
4. Run `CompactRange` on each, with `kForce` and
   `exclusive_manual_compaction`. `gc_stop()` cancels it, so a
   close does not wait for the pass.
5. If a compaction was canceled, return -1. If it failed, log it,
   and return -1.
6. If `gc_filter_errors` moved, return -1. A version stayed
   unstamped and still needs its own record.
7. Keep `W0`, flip the read epoch (§8.3), and mark the sweep
   pending.
8. If the old epoch still has readers, return 0. A later run goes
   on from here.
9. End the sweep, and delete the records in one batch
   (`xct_drop_committed_records()`).

An abandoned sweep deletes nothing, and a later run may start
another. The sweep's state is volatile. A crash loses a pending
sweep, and nothing else, as the records stay.

### 8.3 Read epochs

Step 4 of §8.1, the delete, uses two read-epoch counters,
`db_t::readers[2]`, chosen by the low bit of `db_t::read_epoch`.

A reader enters before it opens an iterator (`db_read_enter()`):

1. Load the epoch.
2. Count itself in that epoch's slot.
3. Load the epoch again. If it moved, leave the slot, and go to
   step 1.

It leaves once it is done resolving what it read
(`db_read_leave()`). A status must not be asked for again after
that: keep the answer. The readers are a point read, a write's
existence check, a chained or batch read, and a cursor for its
whole life.

After the pass, the sweep flips the epoch. The records go once
the old slot drains. A reader that enters after the flip opens
its iterator on the pass's output, and sees only stamped versions
at or below `W0`. Two slots suffice, as a second flip waits for
the sweep to end.

- **The wait is not inline.** The sweep stays pending, and the
  worker finishes it on a later run. So a long-open cursor delays
  the sweep without stalling purges or drops.
- **An iterator kept past its call** must not serve a read in a
  later epoch. A pin's iterator is reused only in the epoch it
  was opened in (`reusable()`, `rawpin_t::reuse_t`). A batch
  read's kept iterator is refreshed inside the call's epoch,
  which makes it as a new one.

### 8.4 Two RocksDB behaviours

Step 2 of §8.1 rests on these:

- **The pass must reach the bottommost level.** A cold SST that
  no ordinary compaction has touched in weeks still holds
  versions that need a stamp.
  `CompactRangeOptions::bottommost_level_compaction` defaults to
  `kIfHaveCompactionFilter`, which covers this only because a
  filter is installed. The sweep passes `kForce` explicitly, so a
  later change to the filter cannot silently invalidate it.
- **The filter must see every version.** Compaction filters
  ignore snapshots: `IgnoreSnapshots()` is fixed at `true`, and
  the filter does not override it. So an open reader cannot cause
  an entry to be skipped and left unstamped. The pass also runs
  as an exclusive manual compaction, so no automatic compaction
  that began under an older watermark writes unstamped output
  alongside it.

`sm1::compact` does not meet these rules: it uses
`kForceOptimized`, is not exclusive, and covers one store. It
reclaims space, and no record may go because of it.

### 8.5 The trigger

The pass rewrites L0 through L6 of every store CF, so its cost
grows with the number of stores and with data volume. So the
trigger is the size of `CF:txn`, the space the sweep reclaims,
and not a timer. A database that commits rarely never pays for
it. Each GC run reads RocksDB's estimate,
`rocksdb.estimate-num-keys`, and starts a sweep past
`db_t::txn_sweep_records`, one million records.

### 8.6 The pass under a production load: open

Nothing here is decided or built. As built, the pass has these
costs beyond its I/O:

- **It stalls writes.** `exclusive_manual_compaction` means no
  other compaction runs at the same time, across the whole
  instance. While the pass works through the stores, a busy store
  gets no automatic compaction. Its level-0 files pile up to
  RocksDB's slowdown and then its stop trigger, and writes stall.
- **It trades badly.** One million records are tens of megabytes.
  To reclaim them, the pass rewrites every store, which may be
  terabytes.
- **It blocks the worker.** `CompactRange` runs inside
  `gc_run_once()` and waits. Purges, drops and stuck-snapshot
  warnings wait behind the whole pass. Only the wait for old
  readers is off the worker.
- **It backs off by growth.** A pass that is abandoned, or an
  old snapshot that keeps `W0` low, leaves records behind. The
  pass sets `sweep_floor` to the records it left. The next pass
  starts only when `CF:txn` holds `txn_sweep_records` more than
  that.

The options:

- **(a) Trim the pass.** Trigger on `CF:txn`'s size relative to
  the stores' data, and run the pass off the worker. This is
  contained, but the exclusive stall and the full rewrite remain.
- **(b) Compact only the files that need it.** A RocksDB
  `TablePropertiesCollector` on every store CF records, for each
  SST, whether it holds unstamped versions and of which xids. It
  marks such a file for compaction (`NeedCompact()`), so
  RocksDB's own background compaction rewrites it and the filter
  stamps it. The sweep flushes the memtables and reads the live
  files' properties. It drops the records at or below `W0` once
  no live file holds an unstamped version of a transaction
  committed at or below `W0`. The read-epoch wait stays. The
  argument for soundness: the filter never removes a stamp, so a
  compaction whose inputs hold no such version outputs none, and
  files created after the check are made from files it saw. A
  stamped cold file is never rewritten, and nothing runs
  exclusively. It is also the way to stamp sooner on purpose,
  after a bulk load or a restart. Still to settle: what the
  property holds (a count, an xid range, or the xids), and the
  argument, written as carefully as §8.1 step 2.

(b) is the fix. (a) is what to do first if the stall bites before
(b) is built.

---

## 9. Implementation

State in `db_t`:

| Field | Guarded by | Use |
| --- | --- | --- |
| `snapshots`, `snap_since`, `snap_warned` | `snap_mu` | §3 |
| `gc_ready` | atomic | §4.4 |
| `watermark_cache` | atomic; stored under `snap_mu` | §13.5 |
| `gc_thread`, `gc_cv`, `gc_kicked`, `gc_tick` | `gc_mu` | §7; tests lengthen `gc_tick` |
| `gc_stopping` | atomic; stored under `gc_mu` | §7; cancels a sweep's compaction (§8.2) |
| `purges`, `repairs` | their own mutex | `hint_queue_t` (§4.6) |
| `drops` | `gc_mu` | a multimap from `commit_ts` to storeid |
| `drops_next` | atomic; stored under `gc_mu` | the oldest `commit_ts` in `drops`, for the kick (§7) |
| `gc_run_mu` | itself | one GC run at a time; `gc_sweep_txn()`, the sweep for tests, takes it too, unless its caller holds it. Taken before a key's latch |
| `read_epoch`, `readers[2]` | atomic | §8.3 |
| `sweep_pending`, `sweep_w0`, `sweep_epoch` | `gc_run_mu` | §8.2 |
| `gc_filter_errors` | atomic | §4.3 |

`stuck_warn_secs` and `txn_sweep_records` are fields with fixed
values, which tests lower. Nobody waits on the worker, so it logs
its failures (DBMGR.md).

---

## 10. Cases

| Case | What happens |
| --- | --- |
| TOAST, LSM Index entry | versioned keys: §4.1 and §5 apply |
| B-tree Index page | class `0x04`: kept; a tree holds no xid, so the sweep is unaffected |
| update A to B to A | three versions; §4.1 keeps the newest at or below the watermark |
| delete, then reinsert | the insert sorts before the tombstone: the purge spares it |
| abort | no record: dead. A versioned key's versions are dropped. A chained key is not repaired by the abort: readers pass the dead version by the chain, the next write overwrites it, and §4.2 repairs the rest |
| savepoint rollback | deletes its versions, and repairs a chained key's (XCTMGR.md): nothing is left for GC |
| crash | as an abort; the queues are lost and refill; a pending sweep is lost |
| 2PC across a restart | versions in flight, snapshot pinned, record kept; a commit after queues its drops |
| old RR snapshot | holds the watermark: versions stay, and no purge or drop passes it |
| RC re-read | the begin snapshot holds the watermark for the transaction's life |
| SSI | nodes stay until the watermark passes their end |
| open cursor | its transaction's snapshot holds the watermark; it holds a read epoch for its life |
| a commit whose WAL sync is not done | its xid is active: in flight to the filter |
| commit cache entry of a swept record | still true, and nothing asks for it |
| DROP, TRUNCATE, an ALTER's rewrite | the old store goes by §6 |
| temporary store | the filter applies; the pass covers it; a drop at commit is immediate |
| bulk load, committed | stamped by the sweep's pass; read by status until then |
| bulk load, rolled back | a store the transaction made goes whole; else the heap files' versions wait for the pass |
| keyless (`_id`) table | no difference |

---

## 11. Rejected

- **Truncating `CF:txn` on a timer.** It loses committed data in
  cold SST files: an unstamped version with no record resolves as
  dead. A record goes only after a full pass, and after every
  older iterator has gone, with the watermark from the pass's
  start (§8.1).
- **Dropping bottommost tombstones in the filter, by
  `CompactionFilter::Context::is_bottommost_level`.** No such
  field exists. The struct carries `is_full_compaction`,
  `is_manual_compaction`, `input_start_level`,
  `column_family_id`, `reason` and `input_table_properties`. The
  flag would not help: compaction inputs are chosen by full
  version key, so older versions can sit in an SST the filter
  never sees (§5).
- **Presuming a version with `xid < min_uncompacted_xid` and no
  entry in an aborted set is committed.** That is unsafe. It
  resurrects the versions of crashed transactions, which by
  construction leave no status record anywhere. That absence is
  the abort, and it is what makes recovery free of an undo pass.
- **Letting ordinary compaction do the stamping.** It never
  promises to visit every file, so no record could ever be
  dropped. Dropping one anyway is the timer's error above.
- **Compacting one key range at a time.** It can be made sound:
  fix `W0` once for the cycle, and make each range's compaction
  exclusive and bottommost. It shortens each exclusive window,
  but it is still a rewrite of every store, spread out.
- **Merging adjacent purged keys into one range.** It takes live
  rows (§5).
- **A flush after each batch of purges.** Tiny level-0 files and
  write stalls (§7).
- **Stamping an in-flight version.** Readers would see an
  uncommitted write (§4.1).

---

## 12. Tests

Paths are relative to `sm1/`.

- **`test/test_gc.cc`.** Versions stay in commit order. A
  read-committed write past a newer commit survives compaction. A
  long-running reader keeps what it can see, and space is
  reclaimed after it. A running transaction's versions survive a
  forced compaction, unstamped, and go after it aborts.
  Tombstones are purged for each key, sparing live neighbours and
  a re-insert. Range tombstones flush by count. An idle
  read-committed transaction holds back the purge. A dropped
  store's CF goes once no snapshot sees it. A run drops stores
  first; the end of the last snapshot that sees a drop, and a
  kick during a run, run the worker at once. A drop under the
  caller's lock deletes its files before `finish_drops` returns,
  past an idle session's cache and an older snapshot, and one
  rolled back to a savepoint stays. Such a drop does not wait for
  a sweep, but waits for one the GC has begun. A drop that stalls
  in RocksDB holds up no lookup or creation of another store. The
  sweep deletes
  records only once every version is stamped, leaves every
  committed row readable, keeps records a snapshot may need, and
  starts past its threshold. A cursor from before the pass holds
  it back, and a pin's iterator from before it is not sought
  again.
- **`test/test_hintq.cc`.** The hint queue hands back what was
  pushed, holds a key once until it is taken, drops a key when
  full, and loses no accepted key when four threads push while
  another takes.
- **`test/test_chain.cc`.** Compaction reports a dead chained
  version, and GC puts it back. A point read, a batch read and a
  cursor each queue a dead version they pass, and GC puts it
  back with no compaction. GC harvests what no snapshot of a
  chained store needs. GC drops unlinked OLD entries, and the
  sweep keeps chained reads right. A sweep between a write's read
  and its copy loses no row, whether the write commits, aborts or
  is rolled back. A rollback stamps both copies of the version it
  puts back, or fails if it cannot read the status.
- **`test/test_2pc.cc`.** A prepared drop commits by gid after a
  restart, and its CF goes once the watermark passes.
- **`test/test_temp.cc`.** With a commit cache of one entry, the
  sweep stamps a temporary store's versions before it deletes
  their records.
- **`rel`.** `(compact table)` drives `sm1::compact`.
- **`mvcc`.** None: the scenario driver cannot force a
  compaction.

---

## 13. The reapers

**Status: the btree reaper and the row reaper are built, run by
one pool of threads (§13.5). A writer reaps nothing (§13.4).**

A **reaper** removes garbage that a compaction does not reach. A
reader or a writer notices the garbage and queues a hint. A
worker removes the garbage from the queue. A hint may be lost, so
each reaper has a backstop. Two reapers exist or are planned:

| | Btree reaper | Row reaper |
| --- | --- | --- |
| Status | built | built |
| Garbage | dead entries of a leaf, and in-doubt bits | OLD entries behind a settled CURR |
| Noticed by | a reader or a writer of the leaf | a reader of the key |
| Queue | `reap_queue_t`: 262,144 slots of 32 bytes, a 1-bit filter | `hint_queue_t` (§4.6) |
| Worker | the reapers' threads (BTREEINDEX.md §9.9), and `VACUUM` | the reapers' threads |
| Backstop | the in-doubt bit in the page; `VACUUM` | the compaction filter (§4.2) |
| Document | BTREEINDEX.md §9 | this section |

The version filter (§4) is not a reaper. It rides on compaction
and has no queue of its own.

### 13.1 The btree reaper

[`BTREEINDEX.md`](BTREEINDEX.md#9-reaping-vacuum-and-the-btree-reaper)
§9 is the design of record. In short:

1. A reader or a writer that finds a leaf not all visible queues
   it (BTREEINDEX.md §9.5). It sets a bit of the queue's filter
   first, so a leaf is queued once.
2. The btree reaper thread takes a leaf from the queue
   (BTREEINDEX.md §9.6). It clears the leaf's filter bit as it
   takes it.
3. It reads the rows of the entries with the in-doubt bit set,
   with no latch held on the leaf.
4. It pins the leaf exclusively, and judges those entries again.
5. It removes the dead entries, and clears the bit of each entry
   settled and live. An entry not settled keeps its bit.
6. It sets the leaf all visible when no bit is left, and writes
   the leaf once.

The queue is a hint. The in-doubt bit is in the page, so a leaf
lost from the queue stays marked, and its next reader or writer
queues it again (BTREEINDEX.md §9.4). `VACUUM` reaps the leaves
on the queue (BTREEINDEX.md §9.2). The btree reaper does not
judge an entry itself: the entry's row decides, and
`sm2::rel_read_settled` says whether the row is settled.

### 13.2 Why OLD needs a reaper

Only a compaction removes an OLD entry (§4.2). A flush does not,
and neither does a restart. Measured on 2026-11-09, on the debug
build, one chained store of 100,000 keys, each written once and
updated four times:

| Stage | OLD entries | SST files |
| --- | --- | --- |
| After the writes | 400,000 | 3 |
| After a flush, and after a reopen | 400,000 | 4 |
| After a forced `CompactRange` of the store | 0 | 1 |

The forced compaction took 614 ms for 21 MB. A file no
compaction picks keeps its garbage. Not measured: how much a
large store holds under RocksDB's own compactions.

### 13.3 When an OLD entry is garbage

A **settled** CURR version is committed, with a `commit_ts` at or
below the watermark W. Every snapshot that is registered, or will
register, is at or above W. So every snapshot sees a settled CURR
version and stops there (ROWSTORE.md §5.3, step 5). Nothing
behind it is reached: every OLD entry on its chain is garbage.
The same holds for a settled tombstone.

The argument has four parts:

1. A snapshot is taken and registered under `snap_mu`, and W is
   read under it. So no snapshot lands below a W in use
   (`db.h`).
2. A reader at a snapshot at or above W sees a settled version,
   as its `commit_ts` is at or below W.
3. A reader that read an earlier CURR, and not the settled one,
   cannot be on its way into the chain behind the settled
   version. It read before the writer of the settled version
   wrote. Its snapshot was taken before that write, so the
   settled version committed after the snapshot, with a
   `commit_ts` above it. W is at or below that snapshot, so the
   `commit_ts` is above W, and the version is not settled.
4. A writer that replaces the settled version and then aborts
   does not change this. The repair puts the settled version back
   from the copy the writer made in OLD, and it never reads
   further back (§4.2).

So the rule that an unlinked entry waits for the watermark
(ROWSTORE.md §3.5) does not apply. That rule guards a reader on
its way to the live version behind a dead one. Behind a settled
version no reader can be on its way (part 3). The reaper deletes
the entries with a `Delete`, not a `SingleDelete`: an OLD key is
written more than once, as the repair flags it (§5).

### 13.4 Reaping by the writer

**Not to be built, for now** (decided 2026-11-08). A writer reaps
nothing: the reapers' threads (§13.5) and the compaction
filter remove the OLD entries. The writer's reap costs one Get
and one `Delete` on every update. It saves I/O only while the
copy it deletes is still in the memtable: the flush then writes a
tombstone in place of the row. A copy already flushed costs a
tombstone that RocksDB carries down the levels, where the filter
would have dropped the copy for nothing. The design is kept for a
measure that may call for it.

A writer of a key already reads CURR. It would decide in the same
write, with no queue.

1. Find the CURR version H, as `chain_write()` does.
2. If H is dead, or in flight, stop. The existing rules apply
   (ROWSTORE.md §4.2).
3. Resolve H's writer (`stamp_copy()`). If H committed above W,
   stop.
4. Walk the chain behind H: Get the OLD entry named by `H.prev`,
   then the one named by its `prev`, until `prev` is 0 or an id
   is missing. Keep the ids.
5. Move H to OLD, as now, with `prev` set to 0.
   The chain behind the copy is cut.
6. Add a `Delete` of each id from step 4 to the same
   `WriteBatch`. The new CURR names the copy as its `prev`.

The batch is atomic: CURR, the copy and the deletes land
together. After the write the chain of the key is the new CURR,
and one OLD entry, the copy of H. While no snapshot is held
back, the OLD entries of a key stay one.

The walk costs one Get for each OLD entry behind H. After the
first reap there is one. The next write reaps the copy: its
`prev` is 0, as step 5 made it, and the walk reads it to learn
that. A flag in the CURR version could say that its `prev` entry
ends the chain, which would save that Get (§13.7).

If a snapshot holds W back, H is not settled, and nothing is
reaped. The chain grows for the snapshot that needs it. When
the snapshot ends, the next write of the key reaps the whole
chain at once.

### 13.5 Reaping by the reapers' threads

A writer reaps nothing (§13.4). Each update leaves one OLD entry,
and a key updated while a snapshot was held keeps a long chain.
The row reaper reaps the keys that readers queue.

**The threads.** A database has one pool of reaper threads, in
sm3, which run the btree reaper's passes and the row reaper's
(BTREEINDEX.md §9.9). The first thread, each second, asks sm1
whether keys wait (`sm1::row_reaps_pending()`), with no session.
If keys wait, it opens a session and runs the row pass
(`sm1::row_reap_pass()`), after the btree pass. The other threads
run btree passes alone. The GC worker keeps its own queues, the
repairs and the purges (§4.6), and its sweep; it does not reap.

**Only under a catalog.** The pool is sm3's, made as a catalog
attaches. A database that sm1 opens with no catalog gets no row
pass: the compaction filter alone removes its OLD entries. In
digres every database has a catalog.

**No session between passes.** A pass opens a session only when
keys wait, and closes it at the end, so the pool never keeps the
db reaper (DBMGR.md §5.2) from closing a database left idle.

To queue a key:

1. A reader that sees a key's CURR version, with a `prev` other
   than 0, finds when CURR committed: from its stamp, or from the
   status of its writer, which the visibility test has read
   already. A version the reader wrote has no such time. A
   tombstone counts. A temporary store queues nothing.
2. If CURR committed after `watermark_cache`, the reader stops.
   The cache is a copy of W in a `std::atomic<uint64_t>`.
   `db_take_snapshot()`, `db_register_snapshot()` and
   `db_release_snapshot()` store it under `snap_mu`. The reader
   loads it with no mutex. It may be stale, and is never above
   W, as W never moves backwards. So a stale cache can miss a key
   that just settled, and never queues one that is not settled.
3. The key goes to a `hint_queue_t` of its own, `reaps` (§4.6).
   A key already queued stops the push, and a full queue drops
   it. Either way the next read queues it again.

A key that is written and never read again is not queued: the
compaction filter removes its OLD entries.

The pass judges again, as a key may be rewritten after the push.
A row pass, `sm1::row_reap_pass()`:

1. Take the queue (`hint_queue_t::take()`).
2. Read W once for the batch.
3. Begin a read-only transaction, unless one is active, for the
   stores' locks.
4. At a store's first key, take IX on the store
   (`sm1::store_work_begin`, LOCKMGR.md §2.3). Skip every key of
   a store whose drop or create holds X, or whose drop committed:
   a write to a dropped column family stops every write of the
   database.
5. For each key, take the key's write latch, and read CURR again.
   If CURR is gone, has a `prev` of 0, or is not settled at W,
   skip the key: a key not yet settled is queued again by a later
   read.
6. Walk the chain from `prev`, and collect the ids, until `prev`
   is 0 or an id is missing. The compaction filter can drop an
   OLD entry before it cuts the `prev` that names it, so the walk
   is right only because no id is used again (ROWSTORE.md §3.5).
7. Write one `WriteBatch`: a `Delete` of each id, and CURR again
   with `prev` set to 0, stamped with its writer's `commit_ts`.
   Then let go of the latch. Unstamped, the copy could outlive
   its writer's status record: a `CF:txn` sweep that stamped the
   stored CURR deletes the record (§1), as for any copy a write
   makes (`stamp_copy()`).
8. A pool's detach ends a pass after the key it is on.
9. End the transaction begun in step 3, and the IX with it.

Step 7 writes the row again, its whole payload. Without it, a
reader would find the same `prev` on the next read and queue the
key again for ever. The cost is a copy of the row once for each
reaped key. A writer's reap has no such cost, as its write
replaces CURR anyway.

### 13.6 What a reaper does not do

- **It does not replace the filter.** The filter still drops
  each OLD entry a compaction meets that no snapshot needs: one
  unlinked, or displaced by a version committed at or below W
  (§4.2). A restart or a lost hint leaves entries only for it.
- **It does not repair.** A dead CURR version is the repair's
  (§4.2). The reaper stops at a version that is not settled.
- **It does not judge a snapshot.** It reads W once, as a
  compaction does, and skips a key it cannot judge.

### 13.7 To settle

- **Whether a writer queues the key it updates.** It would reach
  a key that nobody reads again, for a push on every update and
  no read. It touches the path of an update, so it needs a
  measure, and the user's approval, as the writer's reap did.
- **The reader's push.** The reader loads the cached W (§13.5),
  one relaxed atomic load, on each read of a key with a `prev`.
  It hashes the key and loads a word of the queue's filter only
  for a settled key.
- **Whether the threads' reap is needed.** We compared the
  [`tpcb-like` runs](../bench/results/20270101-reaper-tpcb.md)
  with 64 clients on 2027-01-01. In the 60-second runs,
  disabling row hints raised median throughput by 2.5% and cut
  median CPU time per transaction by 2.5%. Median device writes
  stayed at 1.29 KB per transaction.

  Each build also ran once for 5 minutes, so these differences
  can be noise. With hints off, throughput was 3.4% higher, and
  device writes were 2.16 KB per transaction instead of 2.24.
  The database measured 913 MB with hints on and 930 MB with
  hints off. We still need to measure a read-heavy mix
  ([`MIN_OLD_WTS_PLAN.md`](../MIN_OLD_WTS_PLAN.md)).
- **A budget on a busy system.** Each reaped key writes its row
  again, and a row pass takes the whole queue. The btree reaper
  bounds a busy system's pass to 100 pages a second
  (`btree_reaper_budget()`); the row reaper may need a bound of
  its own, set from a measure.

### 13.8 Tests

Built:

- **sm1** (`test_chain.cc`): a reader queues a key and a pass
  reaps it, with no OLD entry left; a held snapshot keeps its
  chain until it ends; a key with no chain, a reader's own write
  and a temporary store are not queued; a writer that aborts
  after a reap puts the reaped version back; `stop` ends a pass;
  the CURR written again is stamped with its commit_ts; a
  `CF:txn` sweep run inside a reap, by the debug build's
  `g_reap_hook`, then an empty commit cache, leaves the row
  readable. Writers, readers, a repeatable read reader and a
  reaper thread on the same keys: every read is a committed
  value, a held snapshot's reads stay, and a last pass leaves no
  OLD entry. `make tsan` runs it under the thread sanitizer.
  For the filter's cut (§4.2): a settled row, stamped or not,
  loses its `prev`, and a read of it queues nothing; the `prev`
  stays for a snapshot, a running writer and a repair; and
  compactions run beside writers, aborts, a snapshot and passes.
- **mvcc**: `g03`, by the driver's verb `reap`: a pass spares a
  chain a snapshot needs, and cuts it once the snapshot ends.
- **sm3** (`test_tree.cc`): the pool's thread runs the row pass,
  under the thread sanitizer too (`make tsan`).

Not built:

- A crash during a pass loses nothing: each key's batch is
  atomic.
- A detach stops and joins the threads while a pass runs, and
  loses nothing a later open needs.
- The scratch test of §13.2, kept as a test: OLD entries after
  many updates.
