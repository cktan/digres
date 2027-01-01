# Plan to reap OLD versions without rewriting CURR

**Goal.** Delete obsolete versions without writing the
current row again. Use `min_old_wts` to keep readers from
queuing work that the row reaper has already done.

This plan applies to sm1 at `ad05715a`. Keep the current
commit path, stamps, compaction filter and `CF:txn` sweep.
It needs no [commit bitmap](MVCC_IMPROVEMENT.md) or change
to the disk format.

## What changes

An update copies the current row from `CURR` to `OLD`.
The new `CURR.prev` holds the write timestamp (`wts`) of
the update that made the copy. This is the ID in the
[OLD key](sm/ROWSTORE.md). The copied row has its own,
earlier `wts` in its value.

The [row reaper](sm/GC.md#135-reaping-by-the-reapers-threads)
deletes obsolete entries and writes the full current row
again to clear `prev` and stamp the row. This costs one
row write per successful reap. One reap can remove several
versions. Some updates never lead to a reap.

Compaction already removes OLD entries without clearing
`prev`. The engine never reuses an OLD ID. A missing entry
ends the chain. Use the same rule after a reap.

| Operation | Current reaper | Proposed reaper |
| --- | --- | --- |
| Read and check CURR under the latch | Yes | Yes |
| Walk OLD and delete obsolete entries | Yes | Yes |
| Rewrite CURR and stamp it | Yes | No |
| First OLD entry already gone | Rewrite CURR | Skip the write |
| Refresh the bound | None | One seek per store visited per pass |

## Use the bound only for reaper hints

Let `min_old_wts` be a conservative lower bound on the IDs
of OLD entries in one chained store. Zero means unknown.
A reader can skip a hint when `prev < min_old_wts`.
Equality still permits a hint.

Suppose the store has OLD IDs 40 and 90. The reaper deletes
40 and the bound advances to 90. A reader of a row with
`prev = 40` skips the hint. A reader with `prev = 90` still
checks whether the row is eligible.

**Never use this bound to decide visibility, skip an OLD
lookup during a version walk, delete a version or retire a
transaction record.** An older cursor can still have a
different view of the store. A lost hint only delays cleanup.
Compaction remains the backstop.

## Implementation

### Change the row pass

1. Keep the store lock, key latch and read epoch in
   [`reap_one()`](sm/sm1/src/chain.cc).
2. Read CURR again. Require its writer to have committed at
   or below the pass's watermark `W`. This is the oldest
   registered snapshot, or the published timestamp if
   there are no snapshots.
3. Follow `prev` until zero or the first missing OLD entry.
   Abandon the batch on a read or decode error.
4. Submit one batch of ordinary `Delete` operations for
   the OLD keys found. Omit the `Put` of CURR.
5. Skip an empty batch. Count a key as reaped only if the
   batch with its deletes succeeded. Document this in
   [`row_reap_pass()`](sm/sm1/include/sm1.h).

The reaper no longer copies CURR. It cannot overwrite a
stamp that a concurrent sweep installed. Keep the
[copy rule](MVCC_BUG.md#5-the-fix) for updates, rollback
and repair. Until compaction stamps CURR, later reads may
need to resolve its writer again.

### Refresh the bound after the pass

Keep a zero-initialized atomic `min_old_wts` in the shared
[`cf_owner_t`](sm/sm1/src/db.h). All copies of a store
handle share it. A new handle starts at zero on reopen.
No log record or recovery pass is necessary.

1. Capture `W` before opening any iterator for the refresh.
   Reuse the watermark from the start of the row pass.
2. After processing the hints, visit each live chained
   store the pass locked. Include stores where every
   lookup missed. Keep the store lock through the seek.
3. Open a fresh RocksDB iterator with total order seek.
   Limit it to the OLD key range, `[0x02, 0x03)`.
4. Seek to `0x02`. Check the iterator status and validate
   the first key before decoding its big-endian ID.
5. If the range is empty, use `W`. Otherwise use the
   smaller of `W` and the first OLD ID.
6. Publish the candidate only if it raises the bound.
   Use an atomic maximum so overlapping passes cannot
   move it backwards. On error, retain the prior bound
   and report the error.

A writer can allocate an ID before the seek and publish
the OLD key afterwards. Its registered begin snapshot
precedes that ID and holds `W` below it. A later writer
also gets an ID above the captured `W`. The cap covers
both cases, even when the iterator finds no OLD entry.
The first key can include an unlinked version. Keep it
in the minimum.

Use the existing worker schedule. An idle store needs
no seek. When compaction advances the minimum, the next
stale hint triggers a refresh.

### Filter hints on reads

1. Keep the `prev == 0` fast path in `chain_note_reap()`.
2. Skip the hint if `prev < min_old_wts`. Keep the current
   watermark and temporary store checks for other keys.
3. Use the shared bound for point and batch reads. A
   [cursor](sm/sm1/src/session.h) can copy the bound once
   at open to avoid a store lookup per row. A stale low
   value only permits extra hints.

## Correctness checks

1. Extend [the chain tests](sm/sm1/test/test_chain.cc).
   Compare raw CURR bytes before and after an isolated
   reap. Check that OLD is empty and the latest row reads
   correctly. Repeat the read and expect no new hint.
2. Test `prev` below, equal to and above the bound. Cover
   an empty range, a missing first entry, two stores and
   a failed seek. A repeated miss must submit no write.
3. Pause a writer after it takes a `wts` and before its
   batch lands. Refresh the bound. Verify that the new
   entry remains eligible after commit.
4. Hold an old snapshot across an update and a row pass.
   Check point reads and scans before and after releasing
   the snapshot. Cover rollback, abort repair and reopen.
5. Preserve the sweep race test. A sweep can delete OLD
   before the reaper walks it. Allow zero reaped keys in
   that case. Finish the sweep, evict the commit cache
   and verify the row still reads correctly.
6. Check the sm3 worker and concurrent store drops.
   Update the [GC](sm/GC.md) and [row store](sm/ROWSTORE.md)
   descriptions. Run the debug sm, aa and dg suites.
   Keep the existing isolation expectations unchanged.

## Measure the tradeoff

**One cold OLD entry can pin the bound for the whole
store.** If ID 10 survives, deleting ID 90 leaves a row
with `prev = 90` that readers can queue on every pass.
The reaper can repeatedly read CURR and miss in OLD.
The seek can also cross many deletion markers.

1. Compare the current reaper with the prototype on the
   same machine using optimized builds.
2. Run [rowstore](bench/rowstore/README.md) updates with
   and without secondary indexes. Include narrow and wide
   rows. Repeat point and range reads on the updated data.
   A fresh read-only base misses the stale pointers.
3. Repeat with one untouched OLD entry below all the hot
   keys. Include a run where compaction removes it.
4. Count CURR bytes written by the reaper, OLD deletes,
   hints, empty walks, refresh time and status lookups.
   Measure device bytes per update, throughput, p99 latency
   and the amount of OLD data left behind.

Proceed only if the reaper writes no CURR records, all
visibility checks pass and the reduction in device writes
justifies the measured read cost. If repeated hints dominate
with a pinned bound, keep the current reaper.

## Review: objections and a counter-proposal

This review read the plan against the code, on 2027-01-01. It
ran no test and no benchmark. Each statement about cost below
is an argument from the code, not a measurement.

**Verdict.** The plan is safe. Omit the rewrite of CURR, as
the plan says. Do not build `min_old_wts`. Clear `prev` in the
compaction filter, and keep a small cache of the OLD IDs that
are known to be gone.

### What is correct

- **A `prev` that names a missing entry is safe.** An ID is
  never used again. Each walk of a chain already treats a
  missing entry as the end.
- **The cap at `W` is safe.** The begin snapshot of a writer
  in flight holds `W` below the ID of its OLD entry.
- **Scenario `g03` needs no change**, from a reading of it.

### Objections

#### A pinned bound is the normal case

The plan treats one cold OLD entry as a special case to
measure. It is the usual state of a store:

- Only a key that a reader meets goes to the queue. So the
  bound is the oldest entry that no reader met and no
  compaction dropped.
- Most update workloads always have such an entry.
- Each settled row with a `prev` above it goes to the queue
  again, in each pass in which a reader meets it.

#### The stale `prev` values accumulate on disk

Today a reap clears `prev` once. With the plan, only the next
update of the row replaces it. The filter stamps CURR, and
keeps `prev` (`filter_chained()` in
[`gc.cc`](sm/sm1/src/gc.cc)).

The bound is 0 after a reopen, and low when it is pinned. A
scan of many updated rows can then fill the queue, which holds
32 MB, or about 800,000 keys. The effects are:

- Each key costs a latch, a read of CURR and a failed lookup
  in OLD.
- A full queue drops the hints that are useful.
- The pass holds a snapshot, which holds back `W`.
- The pass holds IX on each store it meets, so a drop of the
  store waits.

#### The refresh seeks from the wrong key

The reaper deletes the low IDs first. A seek to `0x02` crosses
the deletion markers of all of them, in each pass, until
compaction removes them.

If the bound is built, seek to `old_key(min_old_wts)`. No live
entry is below the bound, so the result is the same. Each
marker is then crossed about once.

#### The benefit is not estimated

A pass runs about once a second. If a reader meets a row soon
after its update, the rewrite often lands in the memtable that
holds the update. The flush then writes CURR once, with or
without the rewrite. The saving is mostly in the WAL.

The larger saving is for a row that is first read after the
flush. The plan does not say how common that is.
[`GC.md`](sm/GC.md#137-to-settle) §13.7 also asks if the row
reaper is necessary at all. That question comes first.

### Counter-proposal

| | `min_old_wts` | Filter and cache |
| --- | --- | --- |
| Rewrite of CURR by the reaper | None | None |
| Seek per store per pass | One | None |
| One cold OLD entry | Disables the bound above it | No effect |
| Stale `prev` on disk | Until the next update | Until compaction |
| State in memory | 8 bytes a store | A fixed array a database |
| Worst case | A pinned bound | More reaped rows than slots |

#### Clear `prev` in the compaction filter

In `filter_chained()`, when a CURR version is committed at or
below the watermark and is not a tombstone:

1. Stamp it, as now.
2. Set `prev` to 0.
3. Return the changed value if either field changed.

This adds no write of its own, as the compaction writes the
file again in any case. The cost is one encoding of the row,
once, for each row that has a `prev`.

It is safe for these reasons:

- Each snapshot sees a settled CURR version and stops there.
  No reader goes behind it.
- The filter drops an OLD entry by the fate of its displacer.
  It does not follow the chain.
- The conflict check of a sealed version gives the same answer
  for a `prev` of 0 as for a missing entry
  (`chain_under_commit_ts()`).

One effect needs a check. An OLD entry that is still on disk
when `prev` is cleared is out of the reaper's reach, and waits
for its own compaction. This is rare for the newest OLD entry.
It is in the same batch as its CURR, so both normally reach
the same file in level 0, and the same compaction.

#### Keep a cache of the IDs that are gone

Each database has one array of atomic 64-bit IDs. Its size is
a power of two. A slot holds one OLD ID, or 0. One counter
gives the IDs of a database, so an ID needs no store with it.

The reaper, for each key:

1. Read CURR and walk the chain, as the plan says.
2. Write the batch of deletes, if it is not empty.
3. Store `head.prev` in its slot, after the batch succeeded or
   the first lookup found no entry.

The reader, in `chain_note_reap()`:

1. Stop if `prev` is 0, or if CURR is not settled, as now.
2. Load the slot of `prev`. Stop if it holds `prev`.
3. Push the key, as now.

The cache is a hint, like the queue. The rule of the plan
holds for it too: never use it to decide visibility, to skip
an OLD lookup or to delete a version. Two IDs in one slot cost
one more hint and one failed lookup. An empty cache after a
reopen costs one failed lookup for each key.

The limit is a scan of more reaped rows than the cache has
slots, before compaction clears them. One million slots use
8 MB. Set the size from a measurement.

### Corrections to the plan's text

- **`prev` is not always the `wts` of the update.** A write
  over a dead CURR uses the ID of the existing OLD entry again
  (`nv.prev = c.at` in [`chain_write()`](sm/sm1/src/chain.cc)).
  This does not break the bound, as that entry is on disk
  throughout.
- **Three existing tests must change.** They are in
  [`test_chain.cc`](sm/sm1/test/test_chain.cc), and assert
  that `prev` is 0 after a reap:
  - "the row reaper cuts the chain behind a settled CURR a
    reader saw";
  - "the row reaper writes CURR again stamped with its
    commit_ts", which also asserts the stamp;
  - "an id of an old version is not used again after a
    reopen", which also expects a count of 1. An empty batch
    gives 0.
- **No test covers repeated hints under a pinned bound.** Add
  one: keep an unread OLD entry, reap a row above it, read the
  row again, and count the hints.
- **The decision rule has no number.** Set the limits before
  the run: the least reduction in device bytes per update, and
  the most increase in p99 read latency.

### Proposed order of work

1. **Measure the reaper's share.** Count the CURR bytes it
   writes, as a part of the WAL bytes and of the flushed
   bytes. Stop here if the share is small.
2. **Clear `prev` in the filter.** Verify that a compaction
   leaves `prev` at 0 on a settled row, and keeps it on a row
   that a snapshot still needs.
3. **Omit the rewrite, and add the cache.** Verify that a row
   read again after its reap gives no new hint, also with an
   older unread OLD entry in the store.
4. **Measure again**, against the limits set before the run.
