# Can sm1 advance commit_xid by tracking aborts?

**Rejected.** An abort list cannot prove that the last
reference to an aborted writer is gone. A crash can leave
versions without an abort record. Tracking every write
would add work to every successful transaction.

The [bitmap proposal](MVCC_IMPROVEMENT.md) gives
`commit_xid` a strict meaning. Every surviving reference
through that ID must name a commit visible to every live
snapshot. An exception list below that boundary would change
the read path and the meaning of the boundary.

## What each scheme must read

Separate the cost of retiring a commit record from the cost
of retiring its bit. Only the latter needs a proof about
aborted versions.

| Scheme | Work after commit | Cold rows | Cost on an old read |
| --- | --- | --- | --- |
| Current stamp sweep | Force compaction before dropping status | Read stores and rewrite surviving data | Read the stamp if present |
| Bitmap, fixed prefix | Convert eligible status records in batches | No row pass | Resolve the ID in metadata above the prefix |
| Bitmap, full scan | Also scan physical versions to advance the prefix | Read all stores on each pass | Compare with the prefix, then resolve higher IDs |
| Bitmap, file minima | Collect minima during flush and compaction | Revisit files with missing or stale minima as needed | Same as full scan |
| Bitmap, abort tracking | Check outcomes and prove cleanup for blocking IDs | No row pass for a proven clean interval | Same as full scan |

The bitmap requires no post-commit read of each row.
A full prefix scan can read the same cold row many times.
Ordinary compaction can stamp a row before the current
sweep runs. Neither design implies exactly one extra disk
I/O per row.

For one million consecutive commits with one write timestamp
each, the bitmap spans about 1,465 blocks, or 375 kB of
values.
If a separate cold store holds 1 TB, moving the commits to
bits needs zero reads of that store. A full prefix scan
still visits the store. These are logical sizes. A bitmap
block can incur several writes as commits become eligible.

## What survives an abort

I ran a diagnostic against the debug build of sm1 at
`ad05715a`. I stopped background garbage collection (GC)
on each open. I used a fresh database for each case.

1. Commit rows `b` and `c` in a chained store.
2. In one transaction, insert `a` with two index entries in
   a versioned store. Use one `chain_insert` batch.
3. Update `b` twice and delete `c`.
4. End the transaction as shown in the table.
5. Count the writer ID in both stores with raw RocksDB
   iterators. Read the status in `CF:txn` directly.

| Outcome for writer 7 | Status after the operation | Watermark | References |
| --- | --- | ---: | ---: |
| Ordinary abort | Absent | 6 | 9 |
| Sync the write-ahead log (WAL), exit without abort, reopen | Absent | 1,000,001 | 9 |
| Prepare, sync, exit, reopen | Prepared | 6 | 9 |
| Abort the restored prepared transaction | Aborted | 1,000,001 | 9 |

The [allocator](sm/sm1/src/db.cc) resumes beyond its
persisted lease on reopen. The crash case puts writer 7 far
below the watermark with no record of its outcome. A rule
that assumes success for every ID missing from an abort
list would expose `a` and hide `c`.

I then ran the same sequence for all three abort cases.

1. Commit an unrelated key to advance the watermark.
2. Verify that only the original values of `b` and `c` are
   visible among the five test keys.
3. Run `gc_run_once` to repair the dead heads the reads
   reported.
4. Commit another key and force compaction of both stores.

| References to writer 7 | After first advance | After repair | After compaction |
| --- | ---: | ---: | ---: |
| Current row writers in `CURR` | 3 | 0 | 0 |
| Linked prior writers in `OLD` | 1 | 0 | 0 |
| Displacers in `OLD` | 3 | 0 | 0 |
| Unlinked writers in `OLD` | 0 | 1 | 0 |
| Index entries | 2 | 2 | 0 |
| **Total** | **9** | **3** | **0** |

Nine fields occupied eight records. The first update to
`b` became an old version when the same writer updated it
again. That record named writer 7 as both writer and
displacer. A displacer identifies the transaction that
replaced an old version.

An unlinked version can still serve a reader that started
down the chain before repair. Its displacement field now
holds the unlink time. Once older readers drain, the bytes
can remain without blocking the prefix if GC can prove
the version is unreachable. The two index entries still
need a visibility decision even then.

As a control, I rolled back the six writes to a savepoint
and committed. One unlinked writer field remained. Its
writer had committed. A physical count alone cannot decide
whether a reference blocks the prefix.

Four runs with two separate versioned inserts gave the
same reference counts as the batched entries. This probe
tests sm1 with a process exit and synced WAL. It measures
neither power loss nor throughput.

## Rejected shortcut for clean intervals

Let `W` be the [oldest snapshot](sm/sm1/src/gc.cc), or
the published timestamp if no snapshot remains. Each
[writer](sm/sm1/src/xct.cc) registers its begin snapshot
before it takes an ID. It keeps the registration through
the transaction, even at read committed. Prepare transfers
the registration to the prepared owner.

Thus a live writer has `xid > W`, even in the interval
between allocation and entry in the active table. But a
writer with ID 86 can commit at 110 while a reader holds
snapshot 100. The watermark alone cannot certify ID 86.

The study evaluated this rule for a new database. Use only
IDs above the durable prefix. Omit a limit if none exists.

```text
A = first aborted writer that may still have a reference
L = first writer with commit_ts > W, in xid order
G = first ID for which outcome tracking may be incomplete

candidate = min(W, A - 1, L - 1, G - 1)
```

1. On every writer abort, lower the in-memory minimum `A`
   before releasing the snapshot. Include failed commits,
   automatic aborts and prepared aborts.
2. If tracking loses coverage, set `G` at the start of
   the uncertain range before releasing the snapshot.
3. Capture `W`, `A` and `G` together under the snapshot
   mutex.
4. Find `L` while processing exact status records. Cover
   all IDs through `W`. A partial batch cannot prove absence.
5. Advance only through a fully observed interval. Sync
   the prefix and prior decisions to the WAL before
   discarding any covered bits. Keep the bits above it.

Every referenced ID in the interval has finished. Tracking
excludes aborts there, and the exact records exclude late
commits. Unused counter values have no references. Thus
this shortcut needs no row scan for that interval.

I checked the formula in a small model with four possible
writer IDs and five watermarks. The model excluded live
writers below or at the watermark and stable commits above
it. It included lost aborts, cleared references and unused
IDs. All 15,961 assignments kept the prefix below the first
unsafe reference. Removing any one limit gave a counterexample.
This checks the bound only. The model assumes that GC sees
the inputs in the required order.

**After a restart**, restore the durable prefix. Treat
the remaining range through the old lease as uncertain
unless durable evidence covers it. Keep exact records and
positive bits there. Restore prepared writers before GC.
Apply the same conservative rule to an existing database
on upgrade. Never infer success from a missing status.

A single minimum loses the next abort behind it. Recompute
it with a complete proof before clearing it, or keep an
ordered set of possible aborts. Neither structure locates
the last reference. An unresolved abort or a gap can hold
the prefix indefinitely.

## Can GC clean up only the aborted writes?

The [savepoint list](sm/sm1/src/access.cc) held zero entries
in all three abort cases. The control held six entries and
charged 342 bytes. This build uses 56 bytes per entry plus
the key length for accounting. With 16-byte keys, one
million entries cost 68.7 MiB by that rule. The default
[64 MiB cap](sm/include/sm_options.h) discards the list
after 932,067 such entries. A transaction can keep writing.

| What to track | What it buys | What it still costs |
| --- | --- | --- |
| Aborted IDs in memory | Skip clean intervals | Recovery loses coverage and one abort can pin the prefix |
| Durable intent per writer | Identify unfinished writers after restart | Record intent by the first durable write, including file ingestion. Still need locations |
| Complete write list | Find candidate keys directly | Capture each write, handle overflow and retain the list across prepare and crashes |
| Unresolved IDs per SST file | Find candidate files during normal flush and compaction | Record more than one minimum, cover memtables and revisit candidate files |

A sorted string table (SST) can contain both a writer and
a displacer for one record. A file summary must cover both.
If a file lists only 83 as its minimum, GC has to revisit
it when 83 clears to find out whether it also contains 86.

For a file with a complete set of unresolved IDs, GC can
check each ID against the status records and bitmap. It
can skip the file if all IDs now resolve to stable commits.
After a crash, the same check can flag an ID with no
outcome. This trades metadata per file for fewer row reads.
An incomplete set must force a scan or block advancement.

For targeted cleanup, use the following proof obligations.

1. Cover chained keys, versioned entries, the catalog,
   temporary stores, [bulk loads](sm/sm1/src/load.cc) and
   [file sets](sm/sm1/src/fileset.cc). A prepared lock
   list cannot enumerate every physical version.
2. Recheck ownership under the [chain latch][chain] before
   repair. A later writer can already have replaced a head.
3. Remove only the aborted versions in versioned stores.
   Recovery must tolerate repeated cleanup after a crash.
4. Make the cleanup durable and prevent copies from
   restoring an aborted reference. Drain older readers.
5. Verify complete coverage before retiring the abort.
   Keep the bits on any error or missing evidence.

[chain]: sm/sm1/src/chain.cc

## How often does the shortcut help?

Assume independent aborts with probability `p` per writing
transaction. With one write timestamp per transaction and
rare aborts, about 683 writers share a 2,048-ID block.
The chance of a clean block is about `(1 - p)^683`.
The expected run before the first abort is `(1 - p) / p`.

| Abort rate | Clean blocks | Mean successes before an abort | Raw 8-byte abort IDs per billion attempts |
| ---: | ---: | ---: | ---: |
| 0.01% | 93.4% | 9,999 | 0.8 MB |
| 0.1% | 50.5% | 999 | 8 MB |
| 1% | 0.10% | 99 | 80 MB |

At 1,000 attempts per second and 0.1% aborts, expect the
first abort in about one second. If it leaves a cold index
entry, even later clean blocks cannot cross that gap.
The percentages model workloads. The probe did not measure
a production abort rate.

For comparison, dense bitmap values cost about 375 MB per
billion one-write commits. A stalled prefix at 1,000 such
commits per second adds about 11.8 GB per year. These
figures exclude keys, WAL, compression and storage overhead.

## Decision

Keep the commit bitmap and the strict `commit_xid` prefix.
Use a full scan as the reference for evaluating per-file
minima. If GC cannot prove the next range safe, retain
its bits and leave the prefix unchanged.
