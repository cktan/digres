# Improving the Row Store

Design proposal, 2026-12-30. Reviewed at `f85131c3`.
[ROWSTORE.md](ROWSTORE.md) describes the current design.

## Recommendation

Keep the newest row at its primary key. First measure how
often a secondary scan can avoid fetching the row. The
largest measured read gap occurs when 100 adjacent index
entries name 100 scattered rows.

For a frequent range query, test a covering index. This
index stores all columns the query needs. Use the same SQL
for both runs. Charge the index for every extra byte and
every update to a column it includes.

| Priority | Investigation | Decision criterion |
| --- | --- | --- |
| First | Cover a secondary range | The mixed workload improves within the space budget |
| Next | Measure old versions per read | Long chains account for slow reads under real snapshots |
| Next | Separate write waits from lock waits | A change improves throughput and tail latency under contention |

The first experiment needs no engine change. The other
two need evidence before we change the storage design.

## What the design must preserve

- The primary key names the row. A hidden `_id` names a row
  when the table has no primary key.
- The current version (`CURR`) can belong to a writer that
  has yet to commit. It also acts as the writer's lock.
- A reader follows `prev` to older versions (`OLD`) until
  it finds a visible version or exhausts the chain. A
  visible delete ends the search.
- A write must install the new head and preserve the old
  version atomically. Recovery must leave each link valid.
- An index entry has its own visibility rules. A scan must
  use the same view for the entry and any row it fetches.
- An open cursor must retain its view across later writes.
  The [garbage collector](GC.md) must keep every version
  that a live view can still reach and need.

## Where secondary reads lose time

The [latest row store run](../bench/results/20261231-rowstore.md)
used release build `aa62cf48` and PostgreSQL 18.6. Each ratio
divides digres throughput by PostgreSQL throughput. The figures
use the median of three 60-second runs.

| Query | 1 client | 16 clients | 64 clients |
| --- | ---: | ---: | ---: |
| Primary key (`read-pk`) | 0.91 | 1.10 | 1.31 |
| Secondary key (`read-sk`) | 0.60 | 0.79 | 0.91 |
| Secondary range with row values (`read-range`) | 0.45 | 0.61 | 0.66 |
| Secondary range with count alone (`read-ionly`) | 0.71 | 0.92 | 1.06 |

The count alone omits two sums and the call to `length`.
The last two rows cannot tell us how much coverage saves.

[chain.cc](sm1/src/chain.cc) already tries iterator steps
for nearby keys. It uses RocksDB's `MultiGet` to fetch a
batch of scattered keys.
The [workload](../bench/rowstore/README.md)
permutes the secondary key, so index order gives little
help in finding the next row.

A separate [profile](../bench/results/20261230-multiget.md)
used five million rows in memory on another machine.
`MultiGet` took 65% of query CPU. The scan in digres and
the surrounding code in sm took 7% together. Even a warm
cache leaves the work of searching blocks for each key.

Keep the decision on [issue 2.23](../ISSUE.md) about
patching RocksDB. The project already reduced the index
restart interval to four. A larger batch still searches
for each scattered key. It can also waste work when a
query stops early.

### Compare the same aggregate with two indexes

An [LSM index](LSMINDEX.md) stores the included columns
in the entry value. The scan can check visibility there.
A key that loses information during encoding can still
require a row read. Count actual row reads even if the
plan says `Index Only Scan`.

I ran this check on a local debug build. The plain index
gave a sequential scan on this small table. The covering
index gave an index-only scan. Both queries returned
`(100, 498950, 6400)`. This checks plan choice and results.
It gives no timing comparison for scattered lookups.

```sql
-- Check coverage for the same range and aggregate.
-- 1. Build a table with a permuted secondary key.
CREATE TABLE t(id int PRIMARY KEY, k1 int, n int, filler text);
INSERT INTO t SELECT i, i*7919%10000, i, repeat('x',64)
FROM generate_series(1,10000) AS g(i);
-- 2. Inspect the plan with the plain index.
CREATE INDEX plain ON t(k1);
ANALYZE t;
EXPLAIN (COSTS OFF)
SELECT count(*), sum(n), sum(length(filler)) FROM t
WHERE k1 BETWEEN 101 AND 200;
-- 3. Check the result with the plain index.
SELECT count(*), sum(n), sum(length(filler)) FROM t
WHERE k1 BETWEEN 101 AND 200;
-- 4. Replace the index and inspect the new plan.
DROP INDEX plain;
CREATE INDEX cover ON t(k1) INCLUDE (n,filler);
ANALYZE t;
EXPLAIN (COSTS OFF)
SELECT count(*), sum(n), sum(length(filler)) FROM t
WHERE k1 BETWEEN 101 AND 200;
-- 5. Check the result with the covering index.
SELECT count(*), sum(n), sum(length(filler)) FROM t
WHERE k1 BETWEEN 101 AND 200;
```

### Measure the price of coverage

The benchmark has ten million rows and 100 bytes of
`filler` per row. Copying that column alone adds one
billion bytes of logical payload before compression.
Updating `n` now changes the index value even when the
key stays fixed. Old snapshots can retain both values.

1. Restore the same ten million rows for each index.
2. Replace only the index on `k1` in the covered case.
3. Run `ANALYZE` and record both plans.
4. Run `read-range` with identical ranges on each copy.
5. Repeat with inserts, updates to `n` and changes to `k1`.
6. Measure the production mix at 1, 16 and 64 clients.
7. Record row fetches, throughput and p99 latency.
8. Compare bytes written and disk use after compaction.

If the plain plan scans the table, report that separately.
Use a diagnostic run with a secondary scan to isolate the
cost of row fetches. Keep normal planner settings for the
workload decision.

If the large value costs too much, test `INCLUDE (n)` for
queries that need only the count and sum of `n`. That
index cannot cover the original sum of lengths.

## Bound the cost of old snapshots

Each `get_old` in [chain.cc](sm1/src/chain.cc) needs the
identifier from the previous version. Batching current
keys cannot remove this dependency. A snapshot that spans
many updates to one key can pay for each intervening
version. The read baseline does not measure this case.

1. Hold a repeatable read snapshot after reading a row.
2. Commit 1, 10, 100 and 1,000 updates in separate trials.
3. Read the row from the old view and a fresh view.
4. Record chain depth, time per read and retained bytes.
5. Release the snapshot and measure space after compaction.

Use sampled counters in a diagnostic build. Separate
aborted heads from committed history. Check the values
through both the primary key and the covering index.
Repeat with a delete and a new insert of the same key.

If many rows need one older version each, prototype a
batch of independent OLD lookups. Keep the original row
order and snapshot. A batch needs more pinned memory and
cannot shorten a single deep chain.

If deep chains dominate, first identify the sessions that
hold back reclamation. Expose snapshot age and retained
history before adding links to skip versions. Extra links
cost space on updates and complicate recovery and cleanup.
Never drop a version solely because a snapshot is old.

## Separate write waits from lock waits

The [full row store run](../bench/results/20261231-rowstore.md)
at `aa62cf48` (after `allow_concurrent_memtable_write=false`,
`e8adc1db`) supersedes the earlier write runs (`5849b275`).
digres is ahead or even on all 21 write cases. At 64 clients,
inserts with three secondary indexes ran at 1.15 times
PostgreSQL's rate, `simple-update` ran at 1.06 times, `pk`
`update` ran at 1.05 times, and `tpcb-like` ran at 0.99 times
(up from 0.83 on `5849b275`).

A [single run](../bench/results/20261230-tpcb64.md) at
`4f2b5142` found about 2.7 ms inside RocksDB writes per
7.7 ms transaction. The branch update took 2.01 ms.
These intervals can overlap. Adding them would count
some time twice. The profile does not establish how much
a faster write would save.

1. Vary the number of branches while holding load fixed.
2. Record waits for a row separately from time as its owner.
3. Measure RocksDB write time within each ownership interval.
4. Record commit sync time and transaction p99 latency.
5. Compare the same runs with the simple update workload.

If a few branches dominate waits, focus on work between
the branch update and lock release. If writes dominate
even with many branches, profile write groups again.
Keep the existing batch for eligible inserts. Delaying
a row write until commit would change when other writers
can see its lock.

## How to decide

- Use the same machine and release build for each pair.
  Alternate the order and report the spread across runs.
  Require a gain larger than the variation between runs.
- Keep primary lookups and short range queries as controls.
  Check both warm data and a data set larger than the cache.
- Verify old and new values across rollback, savepoints
  and restart. Include an open cursor and a NULL value.
  Keep the common path for rows without NULLs simple.
- Use the isolation scenarios and the chain, cursor and
  recovery tests listed in [ROWSTORE.md](ROWSTORE.md).
  Reject any change that alters visible rows or lock order
  without a separate review of the concurrency protocol.
