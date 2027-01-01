# Approximate planner statistics for the column store

**Keep the existing sketches. Sample the delta store.**
ANALYZE already reads each visible delta row. On an
8,000-row table it estimated 40 matches for 7,200 rows.
Keeping 300 rows from that scan raised the median estimate
to 7,093. It required no second scan.

This study covers sm and digres at `8730d7ad`. It includes
[224 measurements][data] from a private release build.
The [plan](COLSTORE_STATS_PLAN.md) separates the changes
that can ship independently. No production code changed.

[data]: bench/results/colstore-stats-8730d7ad.csv

## Findings

- A sealed row group already stores approximate statistics.
  ANALYZE reads no column files. Its main inputs are the
  metadata, delete markers, statistics keys and delta rows.
- A table can have the right row count and a badly wrong
  filter estimate. A value present only in the delta got
  an estimate of 1 for 9,000 matches.
- A single metadata pass halved group visits. Elapsed
  times varied in both directions. Expect a small saving
  at this scale.
- Lowering the target reduces the work after sampling.
  It does not reduce the number of statistics keys read.
- An exact count or a larger per-column sketch cannot
  fix missing delta values, stale keys after deletes or
  dependence between columns.

## How a table gets its statistics

### When sm writes a row group

A row group is a set of rows stored together in column
files. The delta store holds rows in ordinary tuples until
sm seals them into groups. An update to a sealed row hides
the old row and puts the replacement in the delta.

1. [`rg_build_flush`][col] writes a statistics key for
   each group version in the same transaction as the
   group. Bulk load, seal, group compaction and table
   rewrite all use this path. Retiring a version also
   retires its statistics key.
2. [`ty_chunk_build`][chunk] builds a HyperLogLog (HLL)
   sketch for the number of distinct non-null values
   in a column. It uses the high 32 bits of the hash of
   the canonical key. The stored sketches exclude `_id`.
3. `draw_rows` saves random rows in group order. A full
   release group has 10,000 rows and saves 30. A group
   can fill at 128 MiB first. Smaller groups save a
   proportional share with random rounding and a minimum
   of one. Very small groups can get too much weight.
4. The key holds the sketches and sampled values together.
   It uses a separate key space from the group metadata
   and filters. Ordinary scans need no statistics key.

The [HLL implementation][hll] uses 1,024 registers at
this precision. The nominal standard error is 3.25%.
The packed sketch takes at most 641 bytes per column per
group. A few distinct keys can use much less. A value in
the annex contributes the hash of its full key.

The [original study][old] reported a 1.2% increase in bulk
load instructions. Its analysis time fell from 288–301 ms
to 39–44 ms. Those are earlier measurements on a different
fixture. We already get that benefit in the current code.

### When digres runs ANALYZE

1. [`smstore_analyze`][host] passes the table and
   `default_statistics_target` to sm. VACUUM ANALYZE
   first compacts the store. There is no automatic
   refresh of the table's column statistics at a seal.
2. [`analyze_table`][analyze] calls [`tbl_size`][table].
   It sizes the delta and calls `col_bytes` to list all
   visible groups. It decodes each group's metadata and
   sums the column files and annex. It then takes the
   lock that serializes analyses of the table.
3. [`sample_columnar`][sample] lists the groups again.
   It reads each version's delete marker. It skips fully
   dead groups. For each remaining group it reads the
   statistics key, merges the sketches and offers the
   surviving stored rows to a random reservoir.
4. The sampler scans the delta once. It counts the rows
   and sums their tuple lengths. It discards their values.
   It estimates the sealed width from the stored rows.
5. [`columnar_values`][analyze] decodes the retained
   packed rows one column at a time. The [estimator][est]
   uses the sealed population for column statistics. It
   computes null fraction, width, distinct count, common
   values, histogram and correlation as applicable.
6. `cat_put_stats` writes the table's statistics in the
   statement's transaction. A later planner can read
   them through `sm_tbl_stats`. The catalog epoch lets
   sessions discard stale cache entries.

The group list in the sampler, deletes and delta scan share
one snapshot. A seal must never split those reads. See the
[concurrent seal issue][issues] under `at_one_snapshot`.

The sampler sets `rows_read` to the total live population.
A report of a million rows here does not mean a million
tuples were fetched. Count cursor returns and group keys
to measure the work.

The reservoir holds up to `300 * target` rows. At target
100 it takes 1,000 full groups to supply 30,000 rows.
Raising the target cannot recover values missing from the
stored rows. A group version keeps the same random rows
until sm replaces it.

### What the planner sees between analyses

[`column_store_rows`][host] uses the last analysis and
current size. Let `S` count sealed rows including hidden
versions. Let `N` be the current row ID limit. The delta
size includes raw file bytes and memory.

```text
id_limit   = analyzed_live + N - analyzed_N
byte_limit = S + (delta_raw + delta_mem) / analyzed_avg_width
rows       = max(0.8 * S, min(id_limit, byte_limit))
```

The byte limit drops out for zero average width. The floor
reflects the usual compaction threshold of one fifth dead.
An insert consumes a row ID. An update keeps its ID.
Deletes, unused IDs and old delta versions can leave the
estimate high. An average width from older rows can also
give a poor limit for new rows.

Pages come from disk bytes plus memory scaled by the
estimated compression ratio. A session can reuse a size
estimate for 10 seconds while its catalog epoch holds.
On a miss the planner calls `sm_tbl_size`. It still lists
the groups even if the last ANALYZE just did so.

[`smstore_statistic_tuple`][host] supplies the column
statistics. A negative `n_distinct` is a fraction of the
table population. If only sealed rows contributed, the
planner can apply that fraction to a larger population.

## What the experiments found

### A few delta values can change the plan estimate

Each entry gives the median EXPLAIN row estimate over
seven trials. The last column gives the measured count.
The two sample methods used identical draws.

| Predicate and layout | Current | Sample | Sample + HLL | Actual |
| --- | ---: | ---: | ---: | ---: |
| 90% common, delta only | 40 | 7,093 | 7,093 | 7,200 |
| New value in the tail, mixed | 1 | 9,000 | 9,000 | 9,000 |
| 1,000 keys, delta only | 40 | 9 | 8 | 8 |
| 1,000 keys, mixed | 10 | 13 | 18 | 19 |

The delta-only tables had 8,000 rows and no entries in
`pg_stats` for the current method. Their table counts were
correct. The planner used its default equality estimate.
A sample of 300 gave 6,773 to 7,360 for the common value.

The mixed tables had 10,000 sealed rows and 9,000 delta
rows. The current method used 30 sealed rows. The trial
added 27 delta rows. Each source in the new-value case
held one constant. The exact answer follows from that
construction. It is not a general accuracy guarantee.

The mixed table with 1,000 keys shows why the population
matters. The sealed sketch estimated 1,031 keys. That
exceeded 10% of 10,000, so sm stored a fraction of 0.1031.
Applied to 19,000 rows, it implies about 1,959 keys.
The combined sketch still counted 1,031. This time sm
stored the count directly.

The sample alone gave 1 to 25 matches across seven draws.
The combined sketch gave 18 every time. To form the union,
the trial hashed each visible delta value into the same
registers that held the sealed sketches. Adding distinct
counts would double count keys in both sources.

| Median time inside sm, ms | Current | Sample | Sample + HLL |
| --- | ---: | ---: | ---: |
| 90% common, delta only | 1.093 | 1.146 | 1.634 |
| New value in the tail, mixed | 1.191 | 1.423 | 1.665 |
| 1,000 keys, delta only | 1.358 | 1.736 | 1.651 |
| 1,000 keys, mixed | 1.158 | 1.284 | 1.801 |

For the last case the sampling phase alone took 975,
1,060 and 1,454 microseconds respectively. Hashing 18,000
integer values costs CPU even when it adds no reads.
Start with delta-only sampling. Limit the union experiment
to cheap columns on mixed tables.

### What lowering the target saves

The narrow table had four integer columns and 100 full
groups. The wide table had two integers and four text
columns of 200 bytes each. Both had no delta rows.

| Current ANALYZE | Narrow, target 1 | Narrow, target 100 | Wide, target 100 |
| --- | ---: | ---: | ---: |
| Live rows | 1,000,000 | 1,000,000 | 300,000 |
| Group visits across both lists | 200 | 200 | 60 |
| Delete lookups | 100 | 100 | 30 |
| Statistics keys | 100 | 100 | 30 |
| Packed sketch bytes | 194,394 | 194,394 | 38,820 |
| Stored sample bytes | 72,000 | 72,000 | 752,400 |
| Stored rows | 3,000 | 3,000 | 900 |
| Rows retained | 300 | 3,000 | 900 |
| Median time inside sm, ms | 1.997 | 3.216 | 4.183 |

At target 1 the sampler still unpacked all 3,000 rows.
The smaller reservoir reduced the subsequent estimation
work. At both targets the estimate for a key with 1,000
matches was 970. The sketch supplied the same count.

The wide sample used about 95% of the combined sample
and sketch bytes. On the narrow table sketches used 73%.
Shrinking the sketch alone would save little on wide rows.
Keeping fewer rows can hurt common values and ranges.

### One pass saves metadata work

The trial accumulated file sizes from the sampler's
metadata. On the narrow table it reduced metadata payload
from 63,400 to 31,700 bytes per analysis. The total file
size still matched the planner's independent size call
in every trial. Both methods read the same statistics keys.

| Median sm time, ms | Current | One pass |
| --- | ---: | ---: |
| Narrow, target 1 | 1.997 | 1.749 |
| Narrow, target 100 | 3.216 | 3.851 |
| Wide, target 100 | 4.183 | 4.475 |
| Narrow after VACUUM, target 100 | 3.424 | 3.608 |
| Wide after VACUUM, target 100 | 8.639 | 5.505 |

The first size pass took a median 73 microseconds on the
narrow table at target 100 before VACUUM. The later
planner call spent 100 microseconds in `col_bytes` alone.
Timing variation exceeded the likely saving. Removing
duplicate work is reasonable. A new shared cache would
need evidence from much larger tables.

### A logical read need not cause I/O

After VACUUM, the first narrow analysis recorded 19
RocksDB block reads and 136,672 bytes. The first wide
analysis recorded 30 reads and 59,630 bytes. Repeats
recorded zero reads. They still looked up every live
group's key, decoded its sample and merged its sketches.

RocksDB counters include other work within sm's analysis.
A read may hit the operating system cache. The current
method ran first and warmed the cache. These trials do
not establish a difference in cold disk I/O.

At the narrow layout's rate, 100,000 full groups would
supply about 266 MB of sketches and sample bytes per
analysis. The wide layout would supply about 2.64 GB.
Both are linear projections before record framing and
compression. Neither is a measured disk footprint.

### Errors that survive another ANALYZE

**Selective deletes.** In ten groups, one row in ten had
a unique key. The others shared 900 keys. Deleting the
unique rows left 90,000 live rows and 900 distinct keys.
The stored sample fell from 300 to 272 surviving rows.
The implied distinct count stayed near 11,060, even after
VACUUM and another ANALYZE.

The original count was 10,900. The sketch had measured it
well. A partially deleted group's HLL still includes keys
that vanished. A delete bitmap can remove a sampled row.
It cannot undo that row's contribution to a maximum in an
HLL register. These groups remained at 100,000 sealed rows
in total. Store compaction did not rewrite them.

The predicate `k = 113` had 100 matches throughout.
It estimated 9 before the delete and 8 afterwards.
The initial skew already hurt equality estimates. The
delete then removed the rare keys without correcting the
estimate. Keep the normal group rebuild as the repair.
Do not force a column scan or lower the compaction
threshold just to improve this statistic.

**Dependent predicates.** On the narrow table `twin = k`
for every row. The planner estimated 970 for `k = 113`
and 1 for `k = 113 AND twin = 113`. Both returned 1,000.
A better per-column sketch cannot describe the dependency.
The stored rows preserve pairs. If real plans need this,
test selected column pairs separately. That requires
planner support as well as collection.

## Alternatives and priority

| Change | Benefit | Cost or limitation | Decision |
| --- | --- | --- | --- |
| Sample the delta during its scan | Covers new and small tables | Decode retained tuples | Start here |
| Sum column bytes during sampling | One group list | Small measured share | Simple independent change |
| Add delta keys to the merged HLL | Stable mixed distinct counts | Hash all eligible delta values | Bound and measure |
| Sample only some groups | Fewer statistics lookups | Misses clustered or disjoint keys | Keep full sketch coverage |
| Skip the delta scan using sealer counts | Less cursor work | Loses values and can drift | Defer |
| Cache summaries by group range | Reuse unchanged keys | Memory, version checks and delete handling | Measure at scale first |
| Update one table sketch on writes | Fast read | Shared writes and no inverse for deleted keys | Avoid |
| Use zone maps or Bloom filters | Reuses pruning data | Bounds and membership give no frequencies | Keep for pruning |

A quantile sketch would help ranges only. It adds bytes
to every group. The present samples also give common
values, null fractions, widths and correlation. Test range
errors on real plans before adding another stored sketch.

## Method and limits

1. Run a private release server with digres at `-O2`, sm
   at `-O3` and RocksDB 11.13.2. Use one client. Instrument
   the sm calls with linker wrappers and private copies of
   the sampler and analyzer.
2. Insert each fixture in one statement. Number rows
   from 1. Run seven cycles per case. In each cycle run
   the current method first, then the trials. Use target
   100 except where the CSV gives 1.
3. After each analysis, read `pg_stats` and EXPLAIN the
   predicate. Compare with a direct count. Repeat the
   final EXPLAIN in a fresh session. Run VACUUM before
   the cases whose names start with `compact_`.
4. Record the counters for each call. Check the visible
   population, method order, group list count, trial file
   sizes and the fresh session's final estimate.

| CSV series | Data and predicate |
| --- | --- |
| `delta` | 8,000 rows, `k = 1` except every tenth row, test `k = 1` |
| `mixed` | 10,000 rows of 1 followed by 9,000 of 2, test `k = 2` |
| `delta_ndv`, `mixed_ndv` | Same sizes, `k = i % 1000`, test `k = 113` |
| `before_delete`, `after_delete`, `compact_delete` | 100,000 rows, `k = i + 1000` every tenth row, else `i % 1000`. Delete every tenth row. Test `k = 113` |
| `narrow`, `compact_narrow` | 1 million rows, `i`, `k = i % 1000`, `twin = k`, `(i - 1) / 1000`. Test `k = 113` |
| `correlated` | Same narrow table, test `k = 113 AND twin = 113` |
| `wide`, `compact_wide` | 300,000 rows, `i`, `k = i % 1000`, four constant strings. Test `k = 113` |

`one_pass` changes sizing only. `sample` includes that
change and keeps up to 300 delta tuples. It uses 300 on
the delta-only fixtures and draws 27 from the reservoir
on mixed fixtures. It uses the sample estimator without a
sketch. `union` also hashes both integer columns of every
delta row. The private trial handles these fixtures only.
It does not implement the general plan for other types,
memory limits, concurrent changes or arbitrary mixtures.

The CSV reports microseconds. `sm_us` includes sampling
and the catalog write inside `sm_tbl_analyze`. It excludes
SQL parsing, transaction commit and the subsequent plan.
`plan_col_bytes_us` times the planner's separate group
sizing call. The byte columns for sketches and stored rows
exclude the outer record framing. `k_n_distinct` is the
raw value from `pg_stats`. A blank means no statistic.

The results measure collection and estimates. They do not
establish a speedup for query execution or bulk loading.

[col]: sm/sm3/src/colstore/colstore.cc
[chunk]: ty/src/chunk.cc
[hll]: ty/include/ty_hll.h
[old]: sm/COLSTATS_PLAN.md
[host]: dg/src/backend/access/sm/smstore.c
[analyze]: sm/sm3/src/analyze/analyze.cc
[table]: sm/sm3/src/table/table.cc
[sample]: sm/sm3/src/analyze/sample.cc
[est]: sm/sm3/src/analyze/estimate.cc
[issues]: ISSUE.md
