# Improving row store reads and writes at an 80/20 mix

**Goal.** Reduce both CPU time per read and device bytes per
write with 80% reads and 20% writes. Include the cost of
background work and its effect on later reads.

**Status.** Deferred for `tpcb-like` (2027-01-01): read the
findings below first. The plan's 80/20 mix is not measured.
The alternatives below have no benchmark results.

## Findings, 2027-01-01

These come from one experiment and from reading the code at
`8929618f`. Each point says which.

### The reaper does not help `tpcb-like` (measured)

Readers were stopped from queuing row hints, so no row pass
ran. Medians of three 60 s runs, with the full figures in
[the results][reaper-run].

| clients | tps, reaper on | tps, hints off | CPU a transaction |
| --: | --: | --: | --- |
| 16 | 7,736 | 7,849 | 3% less with hints off |
| 64 | 10,387 | 10,642 | 2.5% less with hints off |

- Device bytes a transaction were 1.29 KB on both at 64
  clients.
- The database after 300 s was about the same size (930 MB
  without the reaper, 913 MB with it).
- The reaper rewrote 0.07 rows a transaction at 64 clients.
- So no change to the reaper can gain much here. Hint
  suppression (`min_old_wts`, the cache) removes only a part of
  what "hints off" removes.

### Where hints come from (from the code)

- A read of a version that the reader wrote queues nothing. So
  the `select` of `tpcb-like` never queues.
- The hints therefore come from the reads inside `UPDATE`. The
  writer replaces the row, so the rewrite has no reader. This
  was not traced hint by hint.
- A possible small fix: the reads of `UPDATE` and `DELETE`
  queue no hint. It is not built and not measured. Its gain on
  `tpcb-like` is at most the "hints off" gain.

### `prev` and the second write (from the code)

- An updated row is written twice: the new version to `CURR`,
  and the old version to `OLD`. The cause is that `CURR` has
  one fixed key for each row, so an update overwrites it.
- Moving `prev` out of `CURR` does not remove the copy. A
  separate record adds a third write.
- On a normal update `prev` equals the `wts` of `CURR`, as the
  `OLD` id is the `wts` of the write. So `prev` need not be
  stored. That saves 8 bytes a version, under 4% of the bytes
  of `tpcb-like` (estimate). A write over a dead version is the
  exception, and must copy the older entry to the new id.
- [Versioned keys](sm/ROWSTORE.md#34-a-versioned-key)
  (`key ‖ ~wts`) remove the second write: a version never
  moves. The cost is a seek in place of a `Get`, slower scans
  and a 12-byte tail on each key. The effect on `tpcb-like` is
  not measured. This is the next question to study if the goal
  is less write amplification.

### An 80% read mix (expectation, not measured)

- Keep the chained layout. Versioned keys would put a seek on
  the 80% to save a copy on the 20%.
- The reaper can pay there, if a rewritten version is read
  again before its next update. Reads of a hot set may do so.
  Uniform reads of 10 million rows likely do not.
- First compare the reaper on and off, with uniform and with
  hot access.

## What the current reaper buys

In a [chained store][rowstore], CURR holds the newest version
of a row. Its `prev` field names the preceding version in OLD.
Zero ends the chain. A missing OLD entry also ends the chain
because sm1 never assigns its ID to a different entry.

An ordinary update copies CURR to OLD. The update's write
timestamp (`wts`) becomes the OLD ID. The copy retains its
own earlier `wts`. A write over a dead CURR can point to an
existing OLD entry instead. In that case `prev` can differ
from the new version's `wts`.

A version is **settled** when its writer committed at or
below the watermark `W`. This is the oldest registered
snapshot, or the published timestamp if none exists.

A reader that sees a settled CURR with a nonzero `prev` can
queue the key. The [row reaper][reaper] checks CURR again
under the key latch. It can delete several OLD entries in
one pass. It also rewrites the entire current row, even if
the first OLD entry is already gone.

| Work done by the reaper | Benefit for later reads |
| --- | --- |
| Delete obsolete OLD entries | Less retained data. A reader that already sees CURR never follows the link anyway. |
| Stamp CURR with its commit time | A reader can decide visibility from the header. |
| Clear `prev` | The reader stops at the zero check, before loading the watermark or queuing a hint. |

For an unstamped committed row, [`xct_status()`][status]
takes `txn_mu` even on a commit cache hit. A miss can also
require a RocksDB lookup in `CF:txn`. A cache of reaped IDs
cannot supply the commit time.

The first read that queues a key pays the original cost.
The rewrite helps subsequent reads of that version. Wide
rows cost more to rewrite. An update before the next read
can leave the rewrite with no read benefit.

## Decide where to store `prev`

Require a reader that sees CURR to return the row without
fetching a separate link. Preserve snapshot visibility,
conflict checks, rollback, repair, recovery and safe
retirement of transaction records. Keep the current commit
path. None of these options needs a [commit bitmap][bitmap].

| Layout | Potential saving | Cost to account for |
| --- | --- | --- |
| Keep `prev` in CURR | Direct access to the chain on an update or historical read | Clearing eight bytes in a separate Put rewrites the full row. |
| Move CURR's link to a PREV record | Clear the link without rewriting CURR | An update must preserve the previous link. A historical read needs another lookup. |

A separate index over OLD could let cleanup read small
records instead of row payloads. Either layout could use
one. Count its maintenance cost on updates and cleanup.

**A separate link must belong to the version the reader
saw.** A point reader can fetch CURR, race with an update,
then fetch the replacement's PREV. An atomic write batch
alone cannot keep those two reads together. Demonstrate a
consistent read or validate the version and retry. Cover
dead writers and rollback before relying on any implicit ID.

Charge each extra lookup and write to every operation that
requires it, including updates the reaper never visits.
Measure the cost of resolving an unstamped CURR separately.
Moving the link alone leaves that cost in place.

## Clear obsolete links during compaction

**Built for the inline link** (2027-01-02, [issue
2.32][issue]). It applies with or without a reaper. Before, the
[filter][filter] stamped a settled CURR and left `prev` intact.
Compaction could remove OLD first. A later read could then cause
an empty walk and another full write of CURR. A move of the link
out of CURR would replace this.

- **Inline link.** Clear `prev` when the filter keeps a
  settled CURR. Encode the row once if either the stamp
  or the link changes. Include rows that already have a
  stamp. Keep the rules for tombstones and unsettled rows.
- **Separate link.** Establish when compaction can safely
  discard the matching link while preserving every path
  an older snapshot or repair can still need.

If compaction clears the link first, later reads skip the
hint. A queued hint that finds a zero link stops after the
CURR lookup. OLD entries outside that compaction can remain
until their own compaction. The filter judges each OLD
entry by its displacer. Measure how long such entries stay.

## Decide when a row pass is worthwhile

First measure how much of the WAL and flushed data comes
from CURR rewrites. If the share is small, prioritize the
cost of reads over avoiding those writes.

Compare the current reaper with compaction alone. Disable
both the row pass and its hints in the latter run. Measure
how quickly OLD grows and how often readers must resolve
a writer before compaction stamps CURR.

If rewrites account for substantial work, test the following
changes independently. Keep the current format for these
experiments with an inline link.

### Skip hints for versions that have changed

A reader queues a key. The pass can encounter a different
settled version of that key. The original read gives no
evidence that anyone will read the newer version again.

If this happens often, put the observed `wts` in the unused
field of the [row hint][queue]. Compare it with CURR under
the existing latch. Skip a mismatch. Keep all settlement
checks. This needs no larger record or extra lookup.

The queue suppresses duplicates by key. It can suppress a
hint for the newer version too. Check for extra status
lookups and longer chains on frequently updated keys.

### Delete OLD without rewriting CURR

1. **Recheck the head.** Keep the store lock, key latch
   and read epoch in [`reap_one()`][chain]. Require CURR
   to be settled at the pass's watermark.
2. **Collect the deletes.** Follow `prev` to zero or the
   first missing entry. Abandon the batch on a read or
   decode error.
3. **Write only OLD deletes.** Submit one batch of ordinary
   `Delete` operations. Skip an empty batch. Count a key as
   reaped only after a nonempty batch succeeds. Document
   that count in [`row_reap_pass()`][api].

This saves the CURR Put. Until compaction or another write,
readers can encounter an unstamped row and queue the same
missing link on every pass. Repeated misses can fill the
queue, delay useful hints and hold store locks longer.

### Suppress repeated hints

**Use either mechanism only to suppress hints.** Never use
one to decide visibility, skip a lookup in a version walk,
delete a version or retire a transaction record. An older
cursor can still have a different view. A lost hint delays
cleanup. Compaction remains the backstop.

| Mechanism | Reader skips the hint when | Main limitation |
| --- | --- | --- |
| Lower bound per store | `prev < min_old_wts` | One cold OLD entry can pin the bound for the entire store. |
| Cache per database | The selected slot contains the exact OLD ID | Collisions and large scans can cause repeated misses. |

**Lower bound.** `min_old_wts` is a conservative lower bound
on OLD IDs. Equality still permits a hint. If ID 10 remains,
deleting ID 90 leaves `prev = 90` eligible on every pass.

1. **Capture the watermark.** Use `W` from the start of the
   pass. Keep a shared atomic bound in [`cf_owner_t`][owner].
   Start at zero on reopen.
2. **Seek after the pass.** Visit each live chained store
   the pass locked, including stores with only misses.
   Keep the store lock. Use a fresh total order iterator
   over `[0x02, 0x03)`. Seek from the current bound to avoid
   crossing earlier deletion markers again.
3. **Advance the bound.** Check iterator status and validate
   the first key. Include unlinked entries. Use the smaller
   of its ID and `W`, or `W` for an empty range. Publish an
   atomic maximum. On error, report it and keep the bound.

A writer can reserve an ID before the seek and publish it
afterwards. Its begin snapshot holds `W` below that ID.
The cap also covers writers that start after the pass begins.

**Cache.** Use a fixed array of atomic OLD IDs. Index it by
a hash of `head.prev`. Record the ID after a successful
delete batch or a confirmed miss on the first lookup.
A collision replaces the prior ID. Start empty on reopen.
A million 64-bit slots take about 8 MB per database. Size
the cache from measurements of reuse and memory cost.

## Measure the 80/20 workload

Four reads per write across a database say little about
how often a particular version is read after a reap.
Consider 20 updates to different rows. Assume all 20
versions settle and survive the next pass.

| Timing of the 80 reads | Reads that can benefit from the rewrite |
| --- | ---: |
| Four per row before the pass | 0 |
| One per row before the pass and three after | Up to 60 |

1. **Establish the baseline.** Interleave [point reads][read]
   and [updates][write] on one table with weights 4 and 1.
   Start with one row per transaction and updates to an
   unindexed column. Report inserts, deletes and indexed
   updates separately. Use the [rowstore suite][bench]
   settings and optimized builds on the same machine.
2. **Trace version reuse.** Sample keys from update to
   update. Count reads before and after the reap, rewrites
   with no later read, changed heads and empty walks.
   Count how often compaction reaches CURR first.
3. **Vary access patterns.** Compare uniform access, a
   shared hot set and disjoint read and write sets. Cover
   narrow and wide rows, secondary indexes and concurrent
   clients. Repeat scans after updates and after reopen.
   Include a pinned minimum and a scan larger than the
   cache.
4. **Isolate each change.** Keep the same data, key
   distribution and offered load. After the layout decision,
   test compaction with the current reaper first. Hold the
   filter constant when comparing reaper policies.
5. **Account for background work.** Record CPU time and
   p50 and p99 latency separately for reads and writes.
   Track mixed throughput, background CPU time, hints,
   status lookups, cache misses and retained OLD bytes.
   Measure device bytes per write through the final drain.
   Report WAL and flush bytes separately. A flush can
   combine an update and a reap in the same memtable.

**Decision rule.** Set minimum gains and latency limits
before the run. Repeat trials to distinguish gains from
variation. Require lower read CPU time and fewer device
bytes per write for a win on both sides. Report any
tradeoff explicitly. Reject apparent gains from a growing
backlog of OLD data.

## Correctness checks for future changes

1. **Protect older snapshots.** Hold a snapshot across an
   update, a row pass and compaction. Check point reads,
   scans and conflicts on sealed versions before and after
   release. Cover rollback, abort repair and restart.
2. **Check the chosen layout.** Race a reader with another
   update. Verify that a cleared link produces no hint.
   Preserve the [reopen test][tests] for a stale link to a
   missing OLD ID even if compaction now clears the link.
3. **Check a delete-only pass.** Compare raw CURR bytes
   before and after the pass. Check that an empty walk
   writes nothing. Preserve the [copy rule][copy] for
   updates, rollback and repair. Race the pass with a
   `CF:txn` sweep. If the sweep removes OLD first, the
   pass can report zero reaped keys. Finish the sweep,
   evict the commit cache and verify the row still reads
   correctly.
4. **Check hint suppression.** Cover equality at the bound,
   two stores, an empty range and a failed seek. Pause a
   writer between allocating an ID and publishing it.
   Check cache collisions, eviction and failed deletes.
5. **Check integration.** Exercise the sm3 worker and store
   drops. Run the debug sm, aa and dg suites. Preserve the
   isolation scenarios and their expected results.

[reaper-run]: bench/results/20270101-reaper-tpcb.md
[issue]: ISSUE.md#232-clear-obsolete-prev-links-during-compaction
[rowstore]: sm/ROWSTORE.md
[reaper]: sm/GC.md#135-reaping-by-the-reapers-threads
[status]: sm/sm1/src/xct.cc
[bitmap]: MVCC_IMPROVEMENT.md
[filter]: sm/sm1/src/gc.cc
[queue]: sm/sm1/src/hintq.cc
[chain]: sm/sm1/src/chain.cc
[api]: sm/sm1/include/sm1.h
[owner]: sm/sm1/src/db.h
[read]: bench/rowstore/one-table/read-pk.sql
[write]: bench/rowstore/one-table/update.sql
[bench]: bench/rowstore/README.md
[tests]: sm/sm1/test/test_chain.cc
[copy]: MVCC_BUG.md#5-the-fix
