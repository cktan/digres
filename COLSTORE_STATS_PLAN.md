# Plan for approximate colstore statistics

`ANALYZE` of a column store table uses the samples and the
sketches that each row group stores
([`sm/COLSTATS_PLAN.md`][old]). It ignores the values in the
delta store. This plan uses them. Nothing in it is built yet.

| Part | What it does | Why |
| --- | --- | --- |
| 1 | Sample a table that has only delta rows | dg issue 155 |
| 2 | Add a fair share of delta rows to a mixed table's sample | dg issue 155 |
| 3 | Sum the file sizes in the sampler's pass | it lists the row groups twice |
| 4 | Less repeated work on very large tables | only if a measurement asks for it |

No part adds work to an insert, a commit or a rollback. The plan
began with a study at `8730d7ad`. It is no longer in the tree:
read it with `git show de91cacf:COLSTORE_STATS_STUDY.md`. What
the plan still needs of it is here.

A table's statistics also go stale between two runs of `ANALYZE`,
as nothing starts one. That is dg issue 152, in
[`ROWSTORE_STATS_PLAN.md`](ROWSTORE_STATS_PLAN.md).

## Scope

- Improve the estimates that can change a plan. Accept sampling
  error, and stale estimates between runs.
- Keep the formats of the catalog and of a row group. Read no
  column files.
- Keep one snapshot across the row groups' versions, their
  deletes and the scan of the delta store (`at_one_snapshot`). A
  seal between those reads can make rows disappear from the
  sample.
- Keep visibility, pruning, constraints and query results
  independent of the estimates.

## What the study measured

Median of seven runs of `EXPLAIN`, and the time in sm of one
`ANALYZE` in ms. A trial kept up to 300 delta rows. The last way
also added each delta value to the sketch (HyperLogLog, HLL):

| Table and filter | Today | Sample | Sample and HLL | True |
| --- | --: | --: | --: | --: |
| delta only, 90% of one value | 40 | 7,093 | 7,093 | 7,200 |
| delta only, 1,000 values | 40 | 9 | 8 | 8 |
| mixed, a value only in the delta | 1 | 9,000 | 9,000 | 9,000 |
| mixed, 1,000 values | 10 | 13 | 18 | 19 |
| time, delta only, 90% of one value | 1.09 | 1.15 | 1.63 | |
| time, mixed, 1,000 values | 1.16 | 1.28 | 1.80 | |

In the last mixed case, the sample alone gave 1 to 25 rows, and
the sketch gave 18 each time. On 2027-01-02 the column "Today"
was measured again, and is the same.

## Part 1. Sample a table that has only delta rows

1. **Keep a small reservoir.** If no sealed row is live, draw up
   to 300 visible tuples in the scan of the delta store that
   `ANALYZE` already makes. Count rows and bytes as today.
2. **Decode only the tuples kept.** Copy a chosen tuple before
   the cursor moves on. Sort the sample by `_id`. Use the row
   store's decoder and the scalar estimator, with the count of
   all live rows. Skip dropped columns.
3. **Bound the memory.** Divide a fixed budget of bytes by the
   largest tuple so far, and keep at most 300. If the limit
   falls, drop random tuples before the new one is offered. Do
   not skip only the wide rows: that biases the sample.
4. **Check.** With 8,000 rows and 90% of one value, each of a
   fixed set of seeds must estimate within 10% of 7,200. The
   sample must use one scan and no other reads.

An empty table stays as today.

## Part 2. Add a fair share of delta rows to a mixed table

A full row group of 10,000 rows gives 30 rows to the sample. With
300 rows from a delta store of 9,000, the delta would be 91% of
the sample and 47% of the table. So draw in proportion:

1. **Keep two reservoirs**: today's of the sealed rows, and one
   of 300 delta rows. Count the live rows of each, `R` and `D`.
   Let `r` and `d` be the sizes of the reservoirs.
2. **Choose the size** of the sample, `n`, as the largest that
   both can supply in proportion:

   ```text
   n = floor(min(300 * target, r * (R + D) / R,
                                d * (R + D) / D))
   delta_share = n * D / (R + D)
   ```

3. **Draw the shares** at random, without replacement. Round the
   delta's share at random by its fraction, so that a small delta
   store can get none. Keep the order of the rows in each source.
   For one full row group and 9,000 delta rows, that is 30 and
   27.
4. **Decode each source in its own way**, into the same arrays of
   values. Keep the bytes alive until the estimates are made.
5. **Estimate over `R + D` rows.** Keep `rg_rows` as the count of
   live sealed rows. Today a distinct count of the sealed rows
   can be stored as a fraction, and the planner then applies it
   to all rows: that is why `k = 113` gives 10 rows, and not 19.
6. **Cover the extremes**: a very small delta store, a very large
   one, no live sealed row in the sample, and row groups closed
   by their bytes. If one source has no usable sample, keep
   today's estimates.

With no delta rows, the path of the sealed rows does not change.

**Distinct counts.** The sample alone is not stable enough for
them. Test this with the mixed sample before it ships:

1. Add each delta value of a narrow column of fixed width to the
   column's sketch, with the key and the hash of [ty][chunk].
   Take the high 32 bits. Never add two distinct counts.
2. Set a limit of keys for each `ANALYZE`. The trial hashed
   18,000 values, which took about 0.4 ms. If the limit is
   reached, drop the union: a part of it is not a count.
3. Do the same for a collation that does not fit, or a value that
   needs an external read.
4. Test separate keys, all unique values, skew and updates.
   Reject a way that makes large sealed tables less accurate.

A table of delta rows alone does not need the sketch.

## Part 3. Sum the file sizes in the sampler's pass

`analyze_table()` lists the row groups in [`tbl_size()`][table],
and [`sample_columnar()`][sample] lists them again.

1. Take the delta store's part out of `tbl_size()`, and call it
   from [`analyze_table()`][analyze]. Keep `tbl_size()` for the
   planner and for SQL's size functions.
2. Add up each row group's files in the sampler, before it skips
   a group whose rows are all deleted. Share the code with
   [`col_bytes()`][col].
3. Compare the bytes with `tbl_size()` on a quiet table: one that
   is empty, one all deleted, and one with an annex. Repeat the
   test with a seal at the same time.

Do not give the sampler an earlier list (see Scope). The gain is
small: the first list took 73 µs of 3.2 ms for 100 row groups.

## Part 4. Very large tables, if a measurement asks for it

`ANALYZE` reads the statistics key of every row group. For
100,000 row groups of four integer columns, that is about 266 MB,
and 2.6 GB with four texts of 200 bytes. These are projections
from 100 and 30 row groups.

1. **Measure first** a table of many thousand row groups: the
   bytes, the block reads, the peak memory and the time.
2. **If the list takes the memory**, use `fileset_open()` and
   `fileset_next()` of [sm1][list], and read it in batches.
3. **If copying takes the time**, use views into the stored
   value, and copy a row only when the reservoir takes it.
4. **If reading the keys takes the time**, design a cache of
   summaries over ranges of row groups. It must follow versions,
   deletes, schema and collations, so it needs a plan of its own.

Do not sample only some row groups: that misses values that are
stored together. A lower target does not help either, as it reads
the same keys.

## Limits that stay

- **Deleted values stay in the sketch.** A sketch cannot forget a
  value. In a table of 100,000 rows where the 10,000 rare values
  were deleted, `k = 113` is estimated at 8 rows, and has 100.
  The next rewrite of the row groups repairs it.
- **Filters that depend on each other.** With `twin = k` in each
  row, `k = 113 AND twin = 113` is estimated at 1 row, and has
  1,000. PostgreSQL 18.6 gives 1 too. It needs statistics of two
  columns, and support in the planner.

## Validation

Load each table in one statement, number the rows `i` from 1, and
use a release build: a debug build seals a row group at 1,000
rows. Run `ANALYZE` seven times, and take the medians.

| Table | Rows | `k` | Filter |
| --- | --: | --- | --- |
| delta only, one common value | 8,000 | 1, but `i` in every tenth row | `k = 1` |
| delta only | 8,000 | `i % 1000` | `k = 113` |
| mixed, a new value | 19,000 | 1, and 2 after row 10,000 | `k = 2` |
| mixed | 19,000 | `i % 1000` | `k = 113` |
| skew, then delete each tenth row | 100,000 | `i % 1000`, but `i + 1000` in every tenth row | `k = 113` |
| sealed only, with `twin = k` | 1,000,000 | `i % 1000` | `k = 113`, and with `twin = 113` |

1. Extend [the tests of the column store][tests] in sm3 for the
   weights, the counts, the order, the bytes and a seal at the
   same time. Keep the checks of the snapshot and the live count.
2. Extend [the rel test][rel] with a delta only and a mixed
   table. Keep its case of skew, which needs the sketch of every
   group.
3. Extend [the drift test][drift]. Compare estimates and true
   rows before and after a seal, a delete, an update and a
   rollback.
4. Measure wide rows and a high target too. Report the time of
   `ANALYZE` and the chosen plans beside the errors.
5. Ship each part on its own, and update [the design][old] and
   [digres's notes][dg] with it.

No rule of MVCC changes. The test in sm3 with a seal at the same
time can express the need for one snapshot.

[old]: sm/COLSTATS_PLAN.md
[table]: sm/sm3/src/table/table.cc
[analyze]: sm/sm3/src/analyze/analyze.cc
[col]: sm/sm3/src/colstore/colstore.cc
[sample]: sm/sm3/src/analyze/sample.cc
[chunk]: ty/src/chunk.cc
[list]: sm/sm1/include/sm1.h
[tests]: sm/sm3/test/test_colstore.cc
[rel]: sm/rel/test/test_colanalyze.rel
[drift]: dg/test/estimate_drift.sh
[dg]: dg/STATISTICS.md
