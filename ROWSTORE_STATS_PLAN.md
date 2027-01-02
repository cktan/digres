# Plan for approximate rowstore statistics

This plan keeps the planner's statistics of a row store table
close to the truth between two runs of `ANALYZE`. Nothing in it
is built yet. It concerns row stores only.

| Part | What it does | Issue | Cost on writes |
| --- | --- | --- | --- |
| 1 | `ANALYZE` starts by itself | dg 152 | a count at each write and commit |
| 2 | The planner reads an index's real ends | dg 152 | none |
| 3 | The row estimate does not follow bytes | dg 153 | the count of part 1; its floor costs none |
| 4 | A better count of a clustered column's values | dg 154 | none |

[`ISSUE.md`](ISSUE.md) has the figures for each problem. The plan
began with a study at `8730d7ad`. It is no longer in the tree:
read it with `git show 1f22cfdd:ROWSTORE_STATS_STUDY.md`. What
the plan still needs of it is here.

**Already done:** `ANALYZE` itself is cheaper, and its samples
are spread evenly (issues 1.110 and 1.111, and dg issue 96). With
them, a sample drawn by the load of an empty table is not worth
its cost, and was dropped.

## Goals and limits

- Keep the estimates good enough for the planner to pick the
  right plan. A few percent of error does not matter.
- Prefer an estimate that is too high to one that is too low. A
  low one makes the planner pick a nested loop over a large
  table.
- Accept errors from sampling, concurrent writes, aborts and a
  restart until the next `ANALYZE`.
- Keep statistics out of visibility, constraints and query
  results. Keep an explicit `ANALYZE` as it is.
- Keep the catalog format. Add no log, no exact row count, and no
  shared counter that each row updates.

## Order of work

1. Build what costs writes nothing: the index's ends (part 2),
   and the floor (part 3).
2. Build a prototype of the counter, which parts 1 and 3 share.
   Measure its cost on writes.
3. **Ask the user.** The counter adds work to each insert,
   update, delete and commit. Go on only with approval.
4. Build the automatic `ANALYZE` (part 1), and then the row
   estimate (part 3).
5. Do part 4 on its own. It depends on none of the others.

## The counter that parts 1 and 3 share

Two numbers for each table, in memory:

```text
net     = inserts - deletes
changed = inserts + updates + deletes
```

1. Count the logical writes that succeed in [sm3][table], in the
   transaction's own memory. An update, also one that moves a
   key, adds nothing to `net`. Ignore index maintenance, the
   reaper and compaction.
2. Add the rows of a bulk load once. If it switches to ordinary
   inserts, count in the total only the rows that the loader
   took.
3. At commit, add the transaction's numbers to the table's, once
   for each table. Drop them on abort. Use
   [the session's handling][session] for savepoints and prepared
   transactions where it is cheap, and accept drift where it is
   not.
4. Read the numbers near the start of an `ANALYZE`, and publish
   them with its statistics as the baseline. Never set the shared
   numbers to zero after the scan: that loses the changes made
   during it.
5. Keep the numbers with the identity of the table's store. Drop
   them on a `TRUNCATE` or a rewrite.

The counts that a column store table keeps (`col_counts_t`)
already follow savepoints, aborts and prepared transactions.
Extend them, but do not take their map lookup for each row, or
the sealer's global lock at each commit.

[table]: sm/sm3/src/table/table.cc
[session]: sm/sm3/src/catalog/session.cc

## Part 1. `ANALYZE` starts by itself

A histogram says nothing of rows past its ends. After 100,000
rows with higher keys, a filter on those rows is estimated at 20.
Only a new `ANALYZE` repairs that, and it repairs the row count
and the distinct counts too.

**When.** Start with PostgreSQL's rule: when `changed` since the
last `ANALYZE` passes 50 rows and 10% of the table. A table that
was never analyzed counts from zero rows.

**To decide before the code:**

- **Who runs it.** An index on an expression needs digres's
  functions, so a thread of sm alone may not be enough.
- **Which locks it waits for.** It must not make a user's DDL
  wait. PostgreSQL cancels its own job when one is waiting.
- **How much it may use.** One table at a time is a start. An
  `ANALYZE` of 3 million rows took 79 ms (dg issue 96).
- **What its commit costs others.** New statistics change the
  catalog's epoch, and each session then makes its estimates
  again. Many small tables must not do that all the time.
- **What happens after a restart**, which loses the numbers.
- **How to turn it off**, for the whole server and for a table.

**First step.** Log which tables would qualify, and start
nothing. See how often that is under the benchmarks.

## Part 2. The planner reads an index's real ends

PostgreSQL reads the lowest and the highest key from an index
when a filter falls near an end of the histogram. digres skips
this for an index in sm ([`dg/STATISTICS.md`](dg/STATISTICS.md)
§2.4).

1. Read the first and the last visible key with a cursor of sm,
   for a primary key and for an index with no predicate.
2. Stop after a few dead entries, as PostgreSQL does, and use the
   histogram's end then.

It helps only in part: it stretches the last bucket, and does not
know how many rows are new. In the case of dg issue 152,
PostgreSQL estimates 1,978 rows of 100,000. It does not help a
column with no index. Measure the time it adds to planning.

## Part 3. The row estimate does not follow bytes

The [planner](dg/src/backend/access/sm/smstore.c) scales the rows
of the last `ANALYZE` by the change of the table's bytes.
Updates, deletes and `VACUUM` change the bytes, but not the rows
in the same way.

**The floor, first.** When the bytes shrank, keep the row count
of the last `ANALYZE`. That repairs the estimate that is too low
after a `VACUUM`. After a large delete and a `VACUUM`, the
estimate then stays too high until the next `ANALYZE`. This idea
is not tested. A `TRUNCATE` must still give zero.

**Then the counter:**

```text
planned_rows = max(0, live_rows + net_now - net_at_sample)
```

- `live_rows` is the estimate that `ANALYZE` records, not the
  number of rows in its sample.
- Keep the bytes for the cost of pages.
- Read the counter when the session's size estimate is made
  again. Keep the cache of ten seconds and the epoch's check.
- Scale the entries of a partial index by the table's estimate,
  as today.
- **After a restart, start from the estimate by bytes**, and add
  the changes from there. Do not start from `live_rows`: a table
  analyzed at 1,000 rows, and grown to 10 million, would count as
  1,000.
- Do not order the counter and the sample exactly. A transaction
  that commits during the scan can cause a small error.

## Part 4. Distinct values of a clustered column

A sample of slots sees the same few values many times in each
slot. `ANALYZE` then records about 2,000 of 6,000 values. Slots
that are spread evenly do not help.

The study measured other ways to sample, on the table `t` of the
section Validation. It has 600,000 rows, with 6,000 values in
`clustered`. Target 100, a release build at `8730d7ad`:

| Sampler | Distinct values | `ANALYZE`, ms |
| --- | --: | --: |
| no primary key, runs of neighbors, as today | 1,666 | 47 |
| no primary key, single rows | 6,003 | 71 |
| primary key, slots | 1,258 | 309 |
| primary key, each row read | 6,005 | 120 |

- **With no primary key, draw single rows.** For a trial, set
  `run_bytes` to 1 in
  [`sample.cc`](sm/sm3/src/analyze/sample.cc). The study read
  2,490 blocks in place of 1,403, so a table that is not in the
  cache pays more. Measure that first.
- **With a primary key there is no way yet.** A slot is at least
  a data block, so single rows cost a block each. Compare
  estimators that count the values of each slot, and not only
  those seen once, at the same number of rows read.

The slots cost less since then (issue 1.110), and are spread
evenly (dg issue 96), so measure both again. A column store table
does not have the error (dg issue 37).

## Ideas that wait for a measurement

- **Sketches.** Use [HyperLogLog](ty/include/ty_hll.h) for chosen
  columns whose distinct count stays poor. Build it where every
  row is read anyway. A sketch of a sample misses the values that
  the sample does not have.
- **Predicates that depend on each other.** In the table `t`, `k`
  and `twin` are equal in each row. The planner estimated about
  60 rows for `k = 7 AND twin = 7`, and there are 6,000. A sample
  of every row does not help. If this causes bad plans, test
  joint frequencies from the same sample. This needs support in
  the planner.

## Validation

1. Run the tables of dg issues 152, 153 and 154 before and after
   each part. Add their cases to the [drift test][drift].
2. Run the queries below on an optimized build, six times for
   each way, and take the medians. Each `ANALYZE` has a new seed.
   Do it with the primary key and without. Include a table larger
   than the cache.
3. Compare estimated and true counts for whole tables, equality,
   ranges, joins, grouping and partial indexes. Report the larger
   of estimate over truth and truth over estimate.
4. Record the plans and the times of queries beside the errors.
   An error that changes no plan is not worth a cost on writes.
5. For the counter, measure the throughput and the p99 latency of
   inserts, updates and deletes. Include transactions of one row,
   bulk loads, and many writers on one table.
6. Check the estimates after a transaction's own writes,
   concurrent commits, savepoints, a `TRUNCATE` and a restart.
7. Extend the [sampler's tests][tests] and the [rel
   tests][reltest] where they can express the case. Keep the
   isolation scenarios as they are.
8. Update [sm's](sm/STATISTICS.md) and
   [digres's](dg/STATISTICS.md) documents with each part, with
   its measured cost and its limits.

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

[tests]: sm/sm3/test/test_sample.cc
[reltest]: sm/rel/test/test_stats.rel
[drift]: dg/test/estimate_drift.sh
