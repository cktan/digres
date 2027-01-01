# Improving the Column Store

Design proposal, 2026-12-30. Reviewed at `f85131c3`.
[COLSTORE.md](COLSTORE.md) describes the current design.
[COLSTORE_REVIEW.md](COLSTORE_REVIEW.md) records the earlier
study and its measurements.

## Recommendation

Keep immutable column files, versioned metadata in RocksDB
and the delta store. Start with a point lookup for a row
group version. It removes two table-wide metadata scans
from a successful compaction without changing the format.

For query performance, start with grouped queries that
use `HAVING`. Keep aggregation in FX, the columnar executor,
and evaluate the final condition in digres. This change
can proceed independently of storage work.

Defer a new file format until measurements show how much
time goes to metadata, file access and decoding separately.

| Order | Change | Evidence of success |
| --- | --- | --- |
| 1 (done) | Read one group version by key | Compaction visits no unrelated group keys (`sm1::fileset_get`, 2026-12-31) |
| 2 (done) | Read scan metadata in batches | Memory stays bounded as group count grows (2026-12-31) |
| 3 | Extend FX and count visible rows | More queries avoid row execution with identical results |
| 4 | Improve maintenance and estimates | Shorter queues and fewer plan errors on changing data |
| 5 | Parallelize selected aggregates | Lower latency under a fixed memory budget |
| 6 | Evaluate packed segments | Fewer file operations justify the cost of rewrites |

**Correctness (fixed 2026-12-30).** An implicit `ON UPDATE`
assignment could leave a stored generated column stale in
both stores; see [the generated column issue][generated]
(dg issue 137, fixed 2026-12-30).

## What the design must preserve

A row group (RG) holds a batch of rows in immutable files.
A column group (CG) holds one column of one RG. The delta
store holds rows that have yet to move into RGs. A seal
moves a batch from the delta store into an RG.

- A scan sees each visible row once. Its RG versions,
  deletes and delta rows use the same statement snapshot.
- An update preserves the row's `_id`. A physical location
  can change when a worker rewrites a group.
- A commit publishes a replacement with the removal of
  its predecessor. Older snapshots can still read the old
  files. Recovery discards unpublished files.
- Statistics may estimate cost. Only a bound that proves
  a group cannot match may exclude it from execution.

## Where the work grows

### Compaction reads the entire table's metadata twice

**Done 2026-12-31** (`sm1::fileset_get()`; see
[the compaction issue][compact]).

The sealer knew the table, RG and version before it started.
Before `fileset_get()`, [rg_plan()](sm3/src/colstore/sealer.cc)
listed every visible file set to choose a job, and after taking
the RG lock [rg_job_t::begin()](sm3/src/colstore/colstore.cc)
listed them again through `col_meta_seen()`. The second check is
necessary because the first version can disappear.

[fileset_list()](sm1/src/fileset.cc) copies each visible
payload into a vector. With R groups and K successful
compactions at a stable group count, these two calls copy
2 × K × R payloads.

| Visible groups | Jobs | Payload copies in the two lists |
| ---: | ---: | ---: |
| 1,000 | 1,000 | 2 million |
| 10,000 | 10,000 | 200 million |
| 100,000 | 100,000 | 20 billion |

These are operation counts derived from code. Cache hits,
older versions and payload sizes determine the actual cost.

**Proposed change.** Add an sm1 lookup for the exact
`(storeid, rg_id, ver)` key. Reuse the visibility rules of
`fileset_list()`, including the first read of a statement,
the caller's own writes and tombstones.

1. Read the target in the planning view.
2. Acquire the existing exclusive RG lock without waiting.
3. Read the target again in the latest view under the lock.
4. Abandon a job whose version has gone.

Keep the list API for operations that need every group.
The point lookup also helps a writer whose row moved after
its snapshot. See [the compaction issue][compact].

**Validation.** Count keys visited for one target while
increasing unrelated groups. Compare point reads with the
list under old and new snapshots. Retire the target between
the reads. Verify that no job rewrites the wrong version.

### A selective scan pays before it can prune

**Done 2026-12-31**, by a resume after a logical key; see
[the selective scan issue][scan].

[col_scan_open()](sm3/src/colstore/colstore.cc) retains
all visible RG payloads before `advance_rgs()` tests the
bounds. A zone map records a column's range in a group.
It can save a CG read, but the scan has already copied the
metadata. Even a query with `LIMIT 1` pays that cost.
See [the selective scan issue][scan].

**Proposed change.** Read visible metadata in bounded
batches, in key order. Bound the bytes as well as the
number of groups. Allow one oversized entry to make
progress. Test zone maps before fetching equality filters,
as the current scan does.

Compare two implementations before choosing one.

| Approach | Benefit | Cost |
| --- | --- | --- |
| Keep an iterator open | Sequential access and fewer seeks | A long query can retain RocksDB resources |
| Resume after a logical key | Release the iterator between batches | More seeks and careful handling of version boundaries |

A resume must use the original view and skip the entire
previous logical key. A fresh snapshot per batch can lose
or duplicate a row during a seal. Preserve the snapshot
until the delta scan finishes.

**Validation.** Compare first-row time, peak metadata bytes
and full-scan throughput. Cover an early close, a rescan,
a filter that rejects all groups and concurrent compaction.
Test a batch boundary inside a run of old versions.

## Where queries leave FX

The following plans came from a debug server with 40,000
rows. These results establish plan selection only.

```sql
-- Check which changes to an aggregate move it out of FX.
-- 1. Load ordered keys and 100 groups.
-- 2. Collect statistics.
-- 3. Compare the aggregate plans.
CREATE TABLE facts (k int, g int, v int)
  WITH (storage = columnar);
INSERT INTO facts
  SELECT i, i % 100, i % 23 FROM generate_series(1,40000) s(i);
ANALYZE facts;
EXPLAIN SELECT g, sum(v) FROM facts GROUP BY g;
EXPLAIN SELECT g, sum(v) FROM facts GROUP BY g
  HAVING sum(v) > 3000;
EXPLAIN SELECT count(*) FROM facts;
EXPLAIN SELECT sum(v::bigint) FROM facts;
```

| Query | Observed plan |
| --- | --- |
| Grouped sum | FX column store aggregate |
| Same sum with HAVING | Sequential scan and hash aggregate |
| Count all rows | Sequential scan and aggregate |
| Sum after cast to bigint | Sequential scan and aggregate |

[The planner hook](../dg/src/backend/access/sm/fx_scan.c)
declines a remaining `havingQual`. It also declines a
single-table plan with no input column. The earlier
[query study](COLSTORE_REVIEW.md#31-most-queries-do-not-reach-fx)
measured 147 ms for one grouped query and 839 ms with
`HAVING count(*) > 0`. Those times describe that workload.
They do not predict the gain for the example above.

### Keep final conditions above FX

Start with a grouped query whose keys and aggregates FX
already supports. Include aggregates used only by
`HAVING` in the FX output. Give digres the final condition
and projection. Charge for both in the planner.

Test a condition that discards all groups, a null sum,
an aggregate absent from the select list and a spill.
Compare results with a row plan. Retain the fallback for
unsupported expressions. A cast to bigint changes the
required sum type and overflow rules. Treat it separately.

### Count visible rows without reading column values

For an unfiltered `count(*)` on one eligible table, sum
the visible RG row counts minus their visible delete
counts. Count visible delta rows in the same snapshot.
Use the normal scan when row security, sampling or a
predicate requires it.

A delta-heavy table may still require substantial work.
Planner estimates and sealer counters cannot give an exact
answer. Check empty tables, uncommitted local changes,
rollback, old snapshots and a seal during the count.

## Maintenance and planning

### Base compaction on the actual group size

[sealer_count_deletes()](sm3/src/colstore/sealer.cc)
queues work at one fifth of the configured row limit.
The worker and scan use the actual version's row count.
With the release default of 10,000, a 400-row group needs
80 deletes to qualify. It cannot reach the commit trigger
of 2,000. A later scan can discover it.

Carry the version's row count from the delete path if
available. Avoid another metadata read per delete. Retire
counters with their versions. Test byte-limited groups,
bulk-load tails, rollback and restart. See
[the existing sealer issue][sealer].

One worker per catalog handles seals, rewrites and cleanup.
Measure the age of the oldest job of each kind and the
bytes waiting to seal. If rewrites delay seals, schedule
bounded turns for each kind. Preserve cleanup progress
under sustained writes.

### Refresh statistics when data changes

[ANALYZE](COLSTORE.md#121-analyze) counts delta rows but
omits their values from column statistics. A table with
only delta rows has no column statistics. Repeating the
same analysis cannot correct this gap.

1. Sample delta values when they dominate the table.
2. Combine samples in proportion to visible row counts.
3. Try a refresh after the first seal or after changes
   affect 10% of the last analyzed row count.
4. Coalesce requests and limit background work.

Treat 10% as a starting point. Count updates and deletes
as changes even when the table size stays constant.
Avoid counting the same rows again when a seal moves them.
Measure planning errors, catalog invalidations and delay
to foreground writes before enabling automatic refresh.

### Cost the groups that survive pruning

[scan_cost()](../dg/src/backend/access/sm/fx_scan.c)
uses projected widths and charges for every group. A range
on sorted data can touch one group. The same range on
shuffled data can touch every group.

Estimate the fraction of groups touched from a bounded
sample of zone maps. Charge separately for metadata,
compressed bytes read, rows decoded and rows returned.
Use the same assumptions for competing scan paths.
Cap planning work so a short query avoids a second scan
of the table's metadata.

## When to add parallelism or change the format

**Parallel execution.** Begin with integer counts and sums.
Assign disjoint groups to workers under one snapshot. Give
the delta scan one owner. Combine partial states with the
same overflow checks as serial execution. Share a query
memory budget across workers and propagate cancellation
to every spill file. Compare one query with several
concurrent queries before choosing the worker limit.

**Packed segments.** The earlier review counted 3,900
files for 98 MB. If opening files still dominates, compare
the current layout with several RGs in one immutable file.
Keep a separate offset and zone map per CG so projections
and pruning remain effective.

Packing can require copying unrelated groups on rewrite.
Measure bytes rewritten per changed row, space retained
by old snapshots and recovery time. Test a crash before
publication and a reader that spans publication. Decide
how to read existing tables before adopting a new format.

## How to decide

Use a release build on one machine for timing. Record the
revision, storage device, memory budget and cache state.
Use the debug suites for correctness. The estimates above
do not replace measurements.

| Experiment | Vary | Record |
| --- | --- | --- |
| One compaction | Unrelated RG count and table width | Keys visited, bytes copied, lock duration |
| First match and full scan | Projection, RG count, match position | First-row latency, memory, throughput |
| Grouped query | HAVING, group count, memory budget | Plan, elapsed time, spill bytes |
| Mixed writes and reads | Row width, delete fraction, skew | Queue age, delta bytes, p95 write latency |
| Range scan | Sorted and shuffled copies of identical rows | Estimated and actual groups read, planning time |
| Parallel query | Workers and concurrent clients | Throughput, p95 latency, peak memory |

Accept the point lookup when it preserves visibility and
visits no unrelated group keys. Use the measurements to
choose the next investment.

[generated]: ../ISSUE.md#dg-issue-137-on-update-leaves-a-stored-generated-column-stale
[compact]: ../ISSUE.md#225-compaction-lists-every-row-group-twice-for-one-target
[scan]: ../ISSUE.md#226-a-selective-scan-copies-all-row-group-metadata-before-pruning
[sealer]: ../ISSUE.md#29-sealer-misses-wide-row-rgs-on-commit-and-retains-retired-entries
