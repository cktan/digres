# Approximate planner statistics for the row store

Study of digres and sm at `8730d7ad`. The experiments used
private release binaries. The [measurements][trials] cover
258 analyses in 43 groups. No production code changed.
The [implementation plan](ROWSTORE_STATS_PLAN.md) lists
the proposed changes and how to evaluate each one.

[trials]: bench/results/rowstore-stats-8730d7ad.csv

## Recommendation

**Stop the primary-key sampler's search earlier.** Try a
16 KiB stopping threshold for ANALYZE alone. Keep the 8 KiB
sample slots. This cut median analysis time by 80% on narrow
integer keys and 88% on wider rows in this study. It adds
no work to inserts, updates, commits or query planning.

**Separate live rows from storage bytes.** A same-width
update made a 100,000-row table look like 319,001 rows.
After deletes, ANALYZE and compaction, 50,000 rows looked
like 5,984. A rough count of inserts minus deletes would
give the planner a better signal.

**Reuse a sample when the loader already sees every row.**
Test this first on loads into empty tables. A uniform
sample improved estimates for clustered values and avoided
a second heap read. The extra load cost matters. Do not
maintain a sample or sketches on every ordinary write.

The goal is to avoid errors large enough to change a plan.
A few percent of error in a row count is usually a better
trade than another scan. The trials measured estimates
and collection costs. They did not measure plan speedups.

## What the planner uses today

A row store table has one sm1 store. The rows, secondary
indexes and out-of-line values occupy different key ranges.
The primary key orders the rows. A table without a primary
key uses a generated row number, `_id`.

| Input | Where it comes from | When it costs work |
| --- | --- | --- |
| Live rows and average row width | One [sample of visible rows](sm/sm3/src/analyze/sample.cc) | ANALYZE |
| Null fraction, width, distinct count, common values and frequencies, histogram, correlation | [Scalar estimates](sm/sm3/src/analyze/estimate.cc) over the same retained tuples | Decode, encode and sort each column in memory |
| Index entries | Table rows times the fraction that qualifies | [Partial and expression indexes](sm/sm3/src/analyze/analyze.cc) evaluate the sample again |
| Heap and index pages | [Live size estimates](sm/sm3/src/table/table.cc) for files and unflushed writes | ANALYZE and planner cache misses |
| Current row estimate | [Growth since ANALYZE](dg/src/backend/access/sm/smstore.c#L7318) | Planner cache misses |

[SQL ANALYZE](dg/src/backend/commands/vacuum.c) calls sm3
through [smstore](dg/src/backend/access/sm/smstore.c#L7834)
and [sm](sm/src/sm.cc). VACUUM ANALYZE compacts first.
There is one target per table. This path has no automatic
refresh or selection of individual columns.

A table lock permits writers. An exclusive lock on the
table's statistics key serializes analyzers. The caller's
transaction sees its own writes and its new statistics.
[Catalog code](sm/sm3/src/catalog/ddl.cc#L940) writes a
table record and one record per column or expression with
statistics. Commit publishes the result in memory. The
first lookup after reopen can read the catalog.

[digres](dg/STATISTICS.md) makes PostgreSQL statistics
tuples from these records. A session caches them by catalog
epoch. It also keeps table and index size estimates for up
to 10 seconds within that epoch. A cache hit needs no heap
scan. A never-analyzed table gets a ten-page estimate.

The [planner](dg/src/backend/optimizer/util/plancat.c#L427)
scales index entries with the table estimate. A primary
key adds no separate storage. An LSM index uses its own
key range. A B-tree uses its pages. The planner does not
use `sm_tbl_probes` to cost LSM lookups.

Correlation also affects [row fetching][scatter]. sm3
treats rows as scattered if the absolute correlation of
the leading index key with storage order is below 0.5.
A replacement sampler must preserve that order.

[scatter]: sm/sm3/src/table/table.cc#L3093

## Where ANALYZE spends work

At target 100 the reservoir keeps up to 30,000 tuples.
A reservoir is a fixed-size random sample of the rows
offered to it. Neighboring rows enter the draw together
when the sampler reads runs. The final draw cannot recover
values from runs the sampler missed.

- **Primary key.** The sampler estimates the current rows'
  bytes and draws up to 30 pilot slots of 8 KiB. It aims
  to read three times the target sample, with a margin.
  The pilot estimates a budget of ten times the sample.
  When that budget covers the table, it discards the pilot
  and scans the table. The budget is approximate.
- **Generated ID.** The sampler probes up to 300 IDs to
  estimate row width and density. It draws runs of about
  512 bytes and adds runs if gaps leave it short. It scales
  the live fraction by the last ID issued. If the budget
  covers all slots, it scans the whole ID range.
- **Columns.** The sampler sorts the retained rows back
  into storage order. Each column traverses those tuples
  in memory. Wide values over 1 KiB and external values
  count toward width but stay out of the sorted lists.
  The scalar estimator treats them as distinct candidates.
- **Indexes.** Ordinary indexes need no entry scan.
  Each index with a predicate or expression decodes the
  sampled rows again. It can fetch referenced external
  values. Several such indexes can repeat those reads.

On a compacted 100,000-row integer table, the keyed path
returned 117,572 rows through its cursors to count 100,000.
The generated-ID path returned 100,599. These counts include
pilot work and cursor lookahead. Each path retained 30,000.

Skip the pilot when a full scan is already certain. Examples
include at most 30 keyed slots or an ID limit well within
the budget. Preserve the boundary rounding and sample
metadata. For expression indexes, test decoding a sampled
row once for all evaluators if profiling shows a cost.

## Primary keys and size probes

[sm2](sm/sm2/src/rel/rel.cc#L1352) finds slot boundaries
by bisecting the encoded key space. Each split asks
[sm1](sm/sm1/src/chain.cc#L1905) for the size of both
halves. Each call consults RocksDB about files and
memtables. The sampler measures each chosen span again.

The default search stops at 4 KiB or 256 halvings.
A file's estimate can stay on one side of a split down
to a very small key interval. In that case further splits
cost CPU and add little information.

I changed only the stopping size for these trials. Each
cell gives median milliseconds in `sm_tbl_analyze` and
median calls to `chain_approxsize`, rounded.

| Key and payload | 4 KiB today | 8 KiB | 16 KiB | 32 KiB |
| --- | ---: | ---: | ---: | ---: |
| Integer, narrow | 273 / 234,696 | 55 / 4,161 | 56 / 3,204 | 53 / 2,250 |
| Integer, 64 more text bytes | 847 / 833,117 | 797 / 790,084 | 98 / 11,928 | 90 / 8,867 |
| Text, shared prefix | 80 / 9,181 | 69 / 8,021 | 75 / 7,567 | 78 / 3,966 |

At 16 KiB the largest total row error across the 18 trials
was 2.1%. Individual predicates were much less reliable.
At 32 KiB the median estimate for one narrow-table range
rose to 7,930 for 6,000 rows. The small extra time saving
does not justify choosing 32 KiB on this evidence.

**Size calls are not disk reads.** On the first narrow
analysis, RocksDB reported 704 block reads at 4 KiB and
647 at 16 KiB. The text case went from 815 to 1,064.
A block read can hit the OS cache. The main win here is
fewer calls. The measurement does not show a proportional
reduction in device I/O.

Pass a sampling threshold through the ANALYZE path only.
[Other scans](dg/src/backend/access/sm/smstore.c#L4525)
share the key finder. Keep their defaults. Check sparse
keys, long prefixes, concurrent flushes, variable widths
and tables larger than the cache before changing defaults.

## Why bytes mislead the planner

The [heap size](sm/sm2/src/rel/rel.cc#L1450) includes
old versions for planning. [sm1](sm/sm1/src/stats.cc)
estimates raw file bytes from file properties. It counts
unflushed writes by relation. A single update writes a new
current version and can copy the previous version to OLD.

```text
estimated pages = ceil((disk + mem * compression) / 8192)
estimated rows  = analyzed rows * (raw + mem) now
                                / (raw + mem) at ANALYZE
```

For a generated ID, digres caps growth by IDs issued since
ANALYZE when the sequence has not moved backwards. If the
last analysis found no file bytes, it can use the ID ratio.
Neither rule measures how many rows a delete removed.

I loaded two tables with 100,000 pairs of integers. Only
one had a primary key. I used a fresh connection for each
EXPLAIN to bypass the size cache. Each stage began with
the previous stage's data.

| Stage | Live rows | Primary key estimate | Generated ID estimate |
| --- | ---: | ---: | ---: |
| VACUUM then ANALYZE | 100,000 | 100,000 | 100,000 |
| Add 1 to column n in every row | 100,000 | 319,001 | 100,000 |
| Delete the first half | 50,000 | 417,871 | 100,000 |
| ANALYZE | 50,000 | 50,000 | 50,000 |
| VACUUM alone | 50,000 | 5,984 | 17,892 |

The last estimate depends on when cleanup runs. A repeat
gave 6,132 for the generated-ID table. Compaction can
shrink the bytes while the population stays fixed.
Even a perfect sample cannot fix this scaling rule.

Excluding OLD from file sizes alone would leave a second
source of error. For a keyed sample, sm3 already excludes
OLD from file bytes. The whole heap's memtable count still
includes copies to OLD. The sampled key spans measure CURR
alone. The two measurements can diverge during updates.

### A cheap approximate count

1. Keep the sampled row estimate as the baseline. Keep
   bytes for page costs. Cache both as today.
2. Accumulate successful inserts and deletes per table
   in a local batch. Add the loader's row total once.
   Ordinary updates, including key moves, have zero net
   effect. Count changed rows separately only if needed
   to schedule a refresh.
3. Publish the net change once per touched table at the
   end of a successful transaction. Avoid a shared atomic
   increment, lock or log record on each row.
4. At ANALYZE, associate the sample with the observed
   counter near the sample snapshot. Subtract this baseline
   on later reads. Preserve changes during publication.
   Accept small errors from overlap, rollback or restart.
5. On truncate or store replacement, discard the old
   baseline. On restart, use the last published estimate
   until a refresh. Keep a fallback for a table with
   no statistics. Never use this estimate for SQL results.

This is a proposal. A handle-local counter still costs work
on writes. Test multirow statements and short transactions.
Use the existing [session hooks](sm/sm3/src/catalog/session.cc)
where convenient. Avoid a durable count, a new recovery
protocol or an undo log for statistics. A cheap first
comparison is to freeze the last estimate on update-only
workloads. Freezing it for all workloads misses growth.

## Distribution matters more than sample size

The next table uses 600,000 rows. Two columns each contain
6,000 values, each repeated 100 times. One stores equal
values together. The other cycles through all values.
The equality predicate selects 100 rows in either case.

| Sampler | Target | Clustered distinct | Scattered distinct | Estimated rows for clustered equality | sm ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Current primary key | 100 | 1,258 | 6,001 | 455 | 309 |
| Current generated ID | 100 | 1,666 | 5,996 | 332 | 47 |
| Generated ID, single draws | 100 | 6,003 | 5,996 | 100 | 71 |
| Generated ID, single draws | 10 | 6,000 | 5,958 | 100 | 9 |
| Primary key, sequential reservoir | 100 | 6,005 | 5,997 | 100 | 120 |

These are separate runs from the threshold trials. The
sequential reservoir read all rows as a comparison.
Single draws at target 100 touched 2,490 blocks on the
first pass, versus 1,403 for runs. Shorter runs trade
locality for coverage. Target 10 kept only 3,000 tuples.
It was already warm and cannot represent a cold scan.

[The estimator](sm/sm3/src/analyze/estimate.cc#L239)
uses the number of values seen once to infer how many it
missed. A run inside one cluster creates many repeats and
few singletons. The estimator concludes that few values
remain unseen. Increasing the target can still sample too
few independent locations.

Do not lower the target globally. At target 10 the keyed
sampler sometimes predicted one row for a range of 6,000.
Try a small number of dispersed draws for highly clustered
columns before adding a permanent sketch.

### Correlated predicates

The test also used two identical columns with 100 values.
The planner estimated about 60 rows for `k=7 AND twin=7`.
The actual count was 6,000. Even a sequential reservoir
left this error. The planner combined two marginal
frequencies as if the predicates were independent.

If this affects plans, estimate selected column pairs
from the same reservoir. A small joint frequency table
or a dependency estimate needs no extra heap scan.
[PostgreSQL's examples][pairs] show the distinction.
digres would also need catalog and planner support.
Avoid collecting all pairs on wide tables.

[pairs]: https://www.postgresql.org/docs/18/multivariate-statistics-examples.html

## Can the loader eliminate the next heap scan?

Yes, for a fresh load. [sm3](sm/sm3/src/table/table.cc#L1422)
already checks for an empty table under an exclusive lock.
[sm2](sm/sm2/src/rel/rel.cc#L1113) already has the encoded
key and tuple. A loader can keep a random sample while those
bytes pass through it.

I tested this with a private loader and the existing scalar
estimator. All trials used fresh tables. The sample held
30,000 keys and tuples. Two optional HyperLogLog (HLL)
sketches counted distinct values over the entire load.

| Layout and method | Load ms | ANALYZE ms | Combined ms | Rows fetched by ANALYZE | Clustered distinct |
| --- | ---: | ---: | ---: | ---: | ---: |
| Primary key, current | 411 | 343 | 754 | 109,193 | 1,309 |
| Primary key, sample on load | 458 | 37 | 495 | 0 | 5,999 |
| Primary key, HLL and current sampler | 471 | 312 | 781 | 104,055 | 5,682 |
| Primary key, sample and HLL on load | 495 | 38 | 533 | 0 | 5,966 |
| Generated ID, current | 418 | 55 | 472 | 38,094 | 1,683 |
| Generated ID, sample on load | 435 | 33 | 471 | 0 | 5,999 |
| Generated ID, HLL and current sampler | 457 | 50 | 506 | 38,094 | 5,682 |
| Generated ID, sample and HLL on load | 479 | 35 | 510 | 0 | 5,964 |

Combined time is the median of paired sums. Each trial
ran VACUUM between load and ANALYZE. Its time is excluded.
The baseline uses the current 4 KiB search. Once the
search is cheaper, the gain from avoiding it will shrink.
Do not add the two improvements together.

The sample saved 34% overall on the keyed test and broke
even without a primary key. It raised keyed load time by
about 12%. The prototype did no extra heap reads at
ANALYZE, but it still measured sizes, sorted values and
wrote the catalog. It reused data on the same connection
with no intervening DML. It did not implement cache
invalidation, persistence or concurrent publication.

### A narrow design for reuse

1. Start with an opt-in load into an empty store. Count
   accepted rows and retain a sample within a byte budget.
   A 30,000-row sample at 1 KiB per row takes about 29 MiB
   before keys and allocation overhead.
2. Preserve the whole row for the draw. Sort retained keys
   into storage order for correlation. Discard the sample
   if it cannot fit. Skipping wide rows biases the draw.
3. Prefer computing the final statistics once at the end
   of an explicit load with analysis requested. Publish
   them through the existing transactional catalog.
4. If the load falls back to ordinary inserts or the
   definition changes, discard incomplete state. Use the
   ordinary sampler. Keep row data out of a durable cache.

For repeated maintenance, first skip work on tables with
little activity. A rough change count can prioritize a
refresh. Keep explicit ANALYZE available to force a fresh
sample. Do not refresh from an arbitrary query scan that
can have a filter, a limit or an older snapshot.

## Where sketches help

- **Distinct values.** The existing [ty HLL](ty/include/ty_hll.h)
  at width 10 uses 1,024 registers, at most 641 packed bytes
  and about 3.25% nominal standard error. It helped the
  clustered column with today's sampler. Adding it to the
  uniform sample cost more and helped little in these runs.
  Hash non-null values using the column's equality rules.
  A sketch over a sample counts only the sample's values.
- **Deletes and updates.** HLL merges register maxima.
  A delete cannot tell it which rank to restore. A union
  of file sketches can include old versions, dead keys
  and deleted values. Prefer sketches from complete loads
  or rebuild selected columns on a later refresh.
- **Ranges.** A [KLL sketch][kll] estimates quantiles with
  error in rank. Even one percentage point of rank error
  spans 6,000 rows here. It cannot by itself preserve
  rare predicates, common values or physical correlation.
- **Maintained samples.** [Random pairing][rp] can maintain
  a bounded sample across inserts and deletes. It requires
  tracking changes on ordinary writes. Try the simpler
  load-only approach first.

[kll]: https://datasketches.apache.org/docs/KLL/KLLAccuracyAndSize.html
[rp]: https://research.ibm.com/publications/maintaining-bounded-size-sample-synopses-of-evolving-datasets

## How to reproduce the study

Use a release build on the same machine for all variants.
I built with `make -C dg release -j4` on Linux AArch64.
I used a private Unix socket and one client. For the
sampling tests, load the following table. Repeat without
the primary key for the generated-ID case.

```sql
CREATE TABLE t (
    id int PRIMARY KEY, clustered int, scattered int,
    k int, twin int
);
INSERT INTO t
SELECT i, (i-1)/100, (i-1)%6000, i%100, i%100
FROM generate_series(1,600000) i;
VACUUM t;
SET default_statistics_target = 100;
ANALYZE VERBOSE t;
SELECT attname, n_distinct FROM pg_stats('t');
EXPLAIN SELECT * FROM t WHERE clustered = 113;
EXPLAIN SELECT * FROM t WHERE scattered = 113;
EXPLAIN SELECT * FROM t WHERE clustered BETWEEN 100 AND 159;
EXPLAIN SELECT * FROM t WHERE k = 7 AND twin = 7;
```

1. Compare estimates with counts. All six runs of each
   method use the same data. Report medians. The current
   sampler takes a fresh seed on each ANALYZE.
2. For the threshold study, vary `leaf_bytes` in sm2.
   For wide rows append two 32-character MD5 strings.
   For text keys use `tenant_12345_` and eight digits.
3. For single draws set `run_bytes = 1` in sm3. For the
   sequential control, offer every visible row to one
   reservoir. Restore key order before estimation.
4. For the load trials, intercept the heap stream at
   `sm1::load_put`. Use Algorithm R on accepted rows.
   Supply the sample at `sm3::sample_table`. For HLL,
   hash the two encoded integer columns with
   `ty_chunk_key_hash` and use the upper 32 bits.
5. Count successful `tbl_scannxt` calls, including pilot
   rows and lookahead. Count `chain_approxsize` calls.
   Use RocksDB's thread-local block counters. Time
   `sm_tbl_analyze` with a monotonic clock. For the load
   study use client statement times instead.

These are instrumented release builds with linker wrappers.
Caches warm across repeated analyses. The load trials
used six fresh tables per variant and varied their order.
The results do not establish cold-device throughput or
the cost under concurrent OLTP.

In the CSV, `pk` means an integer primary key and `heap`
means a generated ID. The threshold trials call the integer
case `narrow`. The field `cursor_rows` counts rows fetched
at analysis time. The field `rows_offered` counts input to
the reservoir, including rows offered during a load. A
blank cell means the trial did not measure that quantity.

## What to validate before adopting a change

- Compare estimates to actual rows for equality, ranges,
  joins, groups and partial indexes. Count changes to plans
  and time the queries where the chosen plan changes.
- Check [estimate drift](dg/test/estimate_drift.sh) with
  updates and VACUUM added to the existing cases. Include
  a long snapshot, a bulk append and a restart.
- Track analysis time, device reads, load time and p99
  write latency separately. Keep approximate statistics
  out of visibility, constraints and result computation.
