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
