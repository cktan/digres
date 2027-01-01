# MVCC improvement: a commit bitmap and a committed prefix

Design proposal for `sm1` at `ad05715a`.

## Recommendation

**Prototype the bitmap with `commit_xid` fixed at zero.**
Measure whether avoiding forced compaction justifies the
extra lookups before implementing prefix advancement.

Keep an exact commit timestamp only while a snapshot can
distinguish the commit from an earlier one. Then keep one
bit for the transaction. In the full design, the garbage
collector advances `commit_xid` and discards the bits it covers.

**For a surviving version with `xid <= commit_xid`, assume
its writer committed before or at every live snapshot.**
The common read of an old row needs one comparison. It
needs no status lookup, bitmap read or change to the row.

The prefix covers references that can still reach a reader.
It does not claim that every transaction in history committed.

| What the version carries | How to resolve it |
| --- | --- |
| An existing stamp | Use the exact commit timestamp in the header. |
| An `xid` at or below `commit_xid` | Assume committed. |
| An `xid` above the prefix with a set bit | Assume committed. |
| An `xid` with a recent commit record | Compare its exact timestamp with the snapshot. |
| A running or prepared writer | Preserve the existing rules for own writes and other writers. |
| No evidence of a commit or an active writer | Treat the version as dead. |

## Why change the sweep

In [multi-version concurrency control](sm/MVCC_OVERVIEW.md)
(MVCC), a transaction writes versions under its ID (`xid`).
Commit writes one status record with the commit timestamp
(`commit_ts`) in the RocksDB column family `CF:txn`.

A **stamp** replaces a version's `xid` with its `commit_ts`.
Commit does not rewrite each row. Ordinary compaction can
stamp a version while it rewrites the row for other reasons.

The [status sweep](sm/GC.md#8-the-cftxn-sweep) forces a full
compaction of every store before it reclaims commit records.
The initial threshold is one million records. A busy small
store can trigger a rewrite of a cold store that holds 1 TB
to reclaim about 25 MB of logical transaction records.

The bitmap lets us reclaim those records without a pass over
the rows. The prefix makes old reads cheap and lets us reclaim
bitmap space. The two operations can proceed independently.

## First prototype

1. Keep the commit path and group commit unchanged.
2. Replace the forced sweep with batched moves from
   `CF:txn` to the bitmap. Leave ordinary compaction on.
3. Let ordinary compaction stamp eligible versions while
   their exact commit timestamps remain available.
4. Cache bitmap blocks in memory. Recheck a clear bit
   against the latest block before declaring a writer dead.
5. Keep `commit_xid = 0` and retain all bitmap blocks.
   Skip prefix scans and per-file minima.

This prototype needs no row scan to retire commit records.
Bitmap storage grows with the span of writer IDs. Reads of
unstamped versions may need a lookup even for old commits.

## Two boundaries

The garbage collector (GC) tracks two different limits.

| Boundary | Unit | What it proves |
| --- | --- | --- |
| `W`, the GC watermark | Snapshot timestamp | Every live snapshot sees commits with `commit_ts <= W`. |
| `commit_xid`, the inclusive prefix | Writer ID | Every surviving reference through this ID names a writer whose commit every live snapshot sees. |

Use [`db_watermark()`](sm/sm1/src/gc.cc) for `W`. It returns
the oldest registered snapshot, or the published timestamp
when none remains. A prepared transaction pins its snapshot.

**Neither `W` nor the largest committed `xid` proves a
safe prefix.** A writer takes its ID at its first write. Writers
can commit out of order. An abort or a crash can leave
versions in the store with no status record.

### Example

Suppose `commit_xid = 79` and `W = 100`.

| Writer | Outcome | What a reader at 100 does |
| --- | --- | --- |
| 80 | Committed at 90 | Accept the writer by bit 80. |
| 83 | Aborted, with a version still in the store | Skip that version. |
| 86 | Committed at 110 | Use the exact record and skip that version. |
| 105 | Prepared with snapshot 100 | Treat the writer as in flight. |

If GC certifies the range through 82, the prefix can reach
82. It must stop before 83 while the aborted version remains.
Otherwise an old insert can reappear or an aborted delete can
hide a committed row.

After GC removes that version and earlier readers release
their copies, the prefix can pass 83. It can pass 86 only
once `W >= 110`. Writer 105 pins `W` at 100 until it resolves.
These steps assume no other unresolved references.

## Bitmap layout

Store the bitmaps in a separate RocksDB column family in the
same database. Each record covers 2,048 consecutive IDs.
The value holds 2,048 bits, or 256 bytes. A 2 KiB value would
cover 16,384 IDs and use a different key calculation.

```text
key   = xid // 2048
range = [key * 2048, (key + 1) * 2048)
bit   = xid % 2048
byte  = bit // 8
mask  = 1 << (bit % 8)
```

Encode the key as an unsigned 64-bit integer in big-endian
order. ID 2,047 uses the high bit of byte 255 in record 0.
ID 2,048 uses the low bit of byte 0 in record 1.

A set bit means the writer committed at or below the
watermark when GC set the bit. A clear bit alone says
nothing. A recent commit, a prepared writer, an abort and
an unused counter value can all have a clear bit.

## Move an exact record to the bitmap

Use one GC worker per database to update the bitmaps.
Keep commit publication and group commit unchanged.

1. Capture `W` at the start of the pass.
2. Select only `COMMITTED` records with `commit_ts <= W`.
   Retire records already covered by the durable prefix
   directly. Do not recreate blocks for them.
3. Group the selected IDs by bitmap key.
4. Read each current bitmap, using zeros for a new block.
5. Set the selected bits without clearing any existing bit.
6. Put the bitmap and delete only the selected records in
   one RocksDB `WriteBatch` per block. Log the batch in the
   write-ahead log (WAL).

A late commit can set a bit in an older block. Never delete
a range of exact records just because its IDs are old.
An old prepared writer can remain in that range for days.

A crash must leave either the exact record or its set bit.
A failed bitmap read must stop the move. Treat a malformed
block as corruption. Keep the existing durable decisions for
two-phase commit until recovery can resolve them safely.

## Resolve an unstamped version

Preserve the existing checks for own writes, sequence numbers
and write timestamps. Apply the following rules to another
writer while holding the read epoch that protects the version.

1. If `xid <= commit_xid`, return committed for all snapshots.
2. Check the active table and commit cache as today.
3. Look up the exact record in `CF:txn`.
4. If absent, read the bitmap from the latest database state.
5. If the bit is set, return committed for all snapshots.
6. Recheck the prefix before treating a missing bit as dead.
   GC may have retired the block during this lookup.

Read the exact record before the bitmap. With the reverse
order, a move between reads could make both look absent.
Never reuse a stale clear bit or a cached miss across a move.
Propagate lookup errors instead of treating them as absence.

The prefix check and bitmap retirement must share a
publication protocol. A reader that observes a deleted block
must also observe the prefix that covers it. A simple first
implementation can read the durable prefix on a bitmap miss
before returning dead.

## Advance `commit_xid` safely

**This is the hard part.** A gap in the bitmap cannot tell
an unused ID from an aborted writer with a surviving row.
[GC's rejected shortcut](sm/GC.md#11-rejected) explains why
an abort list alone misses writers lost in a crash.
The [abort study](MVCC_ABORT_STUDY.md) also found that
repair left two index entries and one unlinked version.
Use a full scan or per-file minima to check what remains.

Start at zero. Let the bitmap grow whenever the proof below
is unavailable. A slow prefix costs space and lookups.
Advancing it too far corrupts visibility.

Before publishing a candidate `C`, establish all of these
conditions for the interval `(commit_xid, C]`.

- No running or prepared writer can install another version
  under an ID in the interval. Cover IDs allocated before
  registration in the active table.
- Every surviving writer reference in the interval has a
  set bit or an exact commit at or below `W`. Include the
  transaction that displaced an OLD version. A dead displacer
  must never appear to have committed.
- Repairs, rollbacks and concurrent writes cannot put back
  an uncertified reference. No reader or iterator can still
  resolve an older copy of one.
- Recovery cannot restore a removed reference after a crash.
  The cleanup must be durable before the prefix advances.

### Why the minimum in `OLD` is insufficient

A chained row keeps its newest version in `CURR` and earlier
versions in `OLD`. Suppose writer 83 inserts a new key and
aborts. The insert leaves a dead version in `CURR`. The key
has no earlier version, so it has no entry in `OLD`.

If the smallest writer ID in `OLD` is 120, using 119 as the
prefix makes the aborted insert visible. Scanning only `CURR`
also misses references in `OLD`, including the ID of the
transaction that displaced a version.

### The bound for a scan or a file minimum

Call an ID unresolved if a version can still refer to it
and we cannot prove its writer committed at or below `W`.
This includes a known abort while its version survives.
A set bit proves the commit even if the row has no stamp.

Let `H` be the published timestamp at the start of the pass.
The allocator must issue all new IDs above `H`. Include any
ID that a writer took before it registered as active.

Let `U` be the smallest unresolved ID. If there is none,
use `H` as the candidate. Otherwise use the inclusive bound

```text
C = min(H, U - 1)
```

Advance only if `C > commit_xid` and the safety conditions
above hold. Underestimating `U` delays reclamation.
Overestimating it can expose an aborted version.

### Method A. Scan every store

Use a quiescent database to establish the reference result.
Read the physical versions. A normal MVCC scan hides the
aborted versions that must hold back the prefix.

1. Stop admission. Defer the pass if prepared writers remain.
2. Drain transactions, readers and writers.
3. Finish pending repairs and pause maintenance.
4. Capture `H` and `W`.
5. Scan `CURR` and `OLD` in every chained store.
6. Include versioned keys, the catalog, file sets and
   temporary stores.
7. Check each writer and displacer ID above the prefix.
   Skip fields that already hold timestamps.
8. Compute `C` from the smallest unresolved ID found.
   Abandon the pass on any read or decode error.
9. Publish the prefix as described below before resuming work.

This method needs no file metadata. It reads all stores,
including cold data, and pauses normal work. Use it to check
the online method on the same database state.

### Method B. Keep a minimum per SST file

A sorted string table (SST) is an immutable RocksDB file.
At flush and compaction, record the smallest unresolved ID
in each output file. Include the same references as the
full scan. A file with no unresolved IDs contributes no
limit. A missing property gives no such guarantee.

1. Capture `H` and `W`.
2. Take the minimum over all live SST files in all stores.
   Inspect files with missing properties or defer the pass.
3. Include mutable and immutable memtables. If their minima
   are unavailable, flush them and include the output files.
4. Include active and prepared writers and IDs awaiting
   registration. Account for copies still in flight.
5. Compute `C` from the minimum across all these sources.
6. Check for gaps in coverage during flush, compaction or
   repair. Retry if any source could have escaped the check.
7. Drain earlier readers before publishing the prefix.

**A file minimum can become stale.** Suppose an SST records
83 as unresolved. Writer 83 later commits and its bit is set.
The file may also contain unresolved writer 86. Ignoring the
file after checking 83 would miss 86.

Revisit only the files that hold back the prefix. Scan each
such file to recompute its minimum, or let compaction produce
fresh properties. Cache a new minimum by immutable file
identity. An aborted version still blocks advancement until
cleanup removes it.

This method saves reads of cold files with useful summaries.
It adds work at flush and compaction. The online protocol
still needs a proof that the inventory covers concurrent
changes. Until then, keep the bits and the previous prefix.
See [selective compaction][selective] for a related design.

[selective]: sm/GC.md#86-the-pass-under-a-production-load-open

### Publish the prefix and retire bitmaps

1. Persist the new prefix in `CF:meta` after durable cleanup.
2. Publish it to readers before deleting covered bitmaps.
3. Delete a block only if its last ID is within the prefix.
   For key `k`, the last ID is `k * 2048 + 2047`.
4. Keep the block that straddles the boundary.

A crash after publication can leave redundant bitmap blocks.
Recovery reads the durable prefix before resolving any writer.
Older binaries must reject the new database format.

## Where the exact timestamp matters

Return a distinct result for a commit that every snapshot
sees. Do not manufacture a `commit_ts` from the ID, the
watermark or zero. Zero already has other meanings in
[`chain.cc`](sm/sm1/src/chain.cc).

| Consumer | Rule for a bit or the prefix |
| --- | --- |
| [Visibility](sm/sm1/src/access.cc) | The writer passes the snapshot check. Tombstones, own writes and version order still decide the row. |
| [Write conflicts](sm/sm1/src/chain.cc) | The commit cannot be newer than the writer's registered snapshot. Keep the separate check under a sealed version. |
| [Serializable snapshot isolation](sm/sm1/src/ssi.cc) | This writer cannot be concurrent by the reader's snapshot test. Keep exact timestamps for live dependency tracking and recent stamped versions. |
| [GC](sm/sm1/src/gc.cc) | Resolve both writer and displacer. A filter with an older captured watermark must keep a version if it cannot prove it safe to drop. |
| [Recovery](sm/sm1/src/recover.cc) | Restore prepared transactions from exact records. Consult the bitmap and prefix before deciding that a catalog writer died. |

Keep existing stamps authoritative. A previous sweep may
already have deleted the corresponding records. Keep the
[copy rule](MVCC_BUG.md#5-the-fix) whenever the exact
timestamp is available. When only a bit or the prefix proves
the commit, retain the `xid` on the copy. Update the current
assertions and the row reaper to accept that case.

## Space and cost

The [allocator](sm/XCTMGR.md#21-one-counter) shares a counter
among IDs, write timestamps and commit timestamps. With
`n` write timestamps per transaction, a dense span costs
about `(n + 2) / 8` bytes per commit in bitmap values.
An unused range needs no block. A single set bit in a
sparse block still costs 256 bytes.

| One billion writing transactions | Logical bytes retained before prefix reclamation |
| --- | ---: |
| Current 8-byte keys and 17-byte records, if kept | 25 GB |
| Exact timestamps alone, without an index | 8 GB |
| Bitmap with one write timestamp per transaction | 375 MB |
| Bitmap with ten write timestamps per transaction | 1.5 GB |

These examples use decimal units and assume no aborts or
lease gaps. Bitmap figures exclude keys, WAL, compression
and RocksDB overhead. Each complete block reclaimed saves
256 bytes of bitmap data and its key.

A stalled prefix can leave the bitmap growing indefinitely.
A long snapshot can also delay conversion of exact records.
Measure both backlogs separately. A bitmap update rewrites
the block, so count updates per block as well as disk space.

## How to decide

1. Compare today's sweep with a bitmap and a fixed zero
   prefix. This isolates the cost of the bitmap.
2. Run optimized builds through several sweep thresholds.
   Use a large cold store beside a small busy store.
3. Measure device bytes per logical byte, write stalls,
   throughput and p99 commit latency. Check point reads,
   range reads and cold scans after the move to bits.
4. Record bitmap reads, cache misses, lookup costs,
   recovery time and metadata growth by transaction size.
5. Run the debug isolation and recovery suites. Force a crash
   before and after each metadata transition.

Test IDs 2,047 and 2,048, partial blocks, late commits,
aborted inserts and deletes, savepoint rollback, prepared
restarts and readers that hold old copies. Compare every
answer with the exact records before discarding them.

Reject any design that can expose an aborted version.
If the bitmap improves sustained writes, use the measured
read cost and bitmap growth to decide whether to advance
the prefix.

If we implement per-file minima, compare the result with
a full scan at the same cutoff. The online prefix may lag
but must never exceed the safe prefix from the scan.
