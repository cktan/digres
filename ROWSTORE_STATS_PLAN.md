# Plan for approximate rowstore statistics

**The cheaper ANALYZE is built**, and its samples are spread
evenly over the table. What is left is the planner's row
estimate between analyses.

The [study](ROWSTORE_STATS_STUDY.md) and [measurements][data]
cover sm and digres at `8730d7ad`. This plan concerns row
stores only. Each part can ship independently.

[data]: bench/results/rowstore-stats-8730d7ad.csv

## Goals and limits

- Spend less time locating samples. Avoid reading rows twice
  when the sampler already knows it will scan the table.
- Keep a same-size update or compaction from changing the
  estimated population by a large factor.
- Accept errors from sampling, concurrent writes, aborts
  and restart until a later ANALYZE corrects them.
- Keep statistics out of visibility, constraints and query
  results. Preserve explicit ANALYZE and its transaction,
  locking, cancellation and cache invalidation rules.
- Keep the catalog format. Avoid a new log, an exact row
  count, a shared counter update per row or a persistent
  copy of sampled tuples.

## Phase A. Reduce the cost of sampling: built

- **The search for a slot's ends stops at a block's end**
  ([`ISSUE.md`](ISSUE.md) 1.110 and 1.111). It stops at 4 KiB,
  or after 24 halvings in a row that leave all of 20 KiB or less
  in one half. A flat limit of 16 KiB, as the study tried, is
  not enough. A row of 2,030 bytes takes
  a block past it, and then the search runs to its limit again.
  In a table that compresses well, it also made the keys 5 times
  less exact.
- **The slots are spread evenly** (`ISSUE.md`, dg issue 96). One
  is drawn from each of equal parts of the table, and the sample
  reads five times the rows it keeps. That is better for the
  ranges of a clustered column, and adds about 20 ms to an
  ANALYZE of 3 million rows.

**Not done: a skip of the pilot.** The plan was to read a table
of at most 30 slots, 240 KiB, with no pilot. The pilot of such a
table costs little. The study's table of 100,000 rows has about
360 slots, so the skip would not reach it.

## Phase B. Estimate live rows independently of bytes

The [planner](dg/src/backend/access/sm/smstore.c#L7318)
scales analyzed rows by changes in storage bytes. An update
can add an OLD version. Compaction can remove it later.
Neither operation changes the number of live rows.

Use the existing size estimates for page costs. For rows,
try a signed count of logical changes since the sample.
Use the table estimate `live_rows` from ANALYZE as the
baseline. A reservoir of 30,000 rows can represent millions.

```text
net          = inserts - deletes
planned_rows = max(0, live_rows + net_now - net_at_sample)
```

For example, start with an estimate of 100,000 rows. Updating
every row leaves the estimate at 100,000. Deleting half
reduces it to 50,000. Compaction leaves it at 50,000.
The study saw estimates from 5,984 to 417,871 in this case.

### Collect and publish the estimate

1. Count successful logical writes in [sm3][table]. Keep
   the increments local to the transaction. Extend the counts
   that a column store table keeps (`col_counts_t`): they
   already follow savepoints, aborts and prepared
   transactions. Do not take their map lookup for each row, or
   the sealer's global lock at each commit.
2. Add one for an insert and subtract one for a delete.
   An update, including a key move, contributes zero.
   Ignore index maintenance, the reaper and compaction.
3. Add a successful bulk load's row total once. If it
   switches to ordinary inserts, count only the rows
   accepted by the loader in the bulk total.
4. Merge local totals once per touched table at commit.
   Use [existing session handling][session] for rollback
   and prepare where practical. Discard local counts on
   abort. Accept drift where bookkeeping would be costly.
5. Capture the counter near the start of sampling. Include
   the caller's own changes already visible in the sample.
   Publish this baseline with the new statistics at commit.
   Never reset a shared counter after the scan. That loses
   changes made while ANALYZE ran.
6. Read the estimate on a planner size-cache miss. Keep
   the current ten-second cache and catalog epoch checks.
   Scale partial index entries by the table estimate as
   today. Keep the fallback for a table without statistics.

Keep the counter and baseline in memory with the table's
store identity. Readers must see a matched sample and
baseline. Reuse the existing statistics publication path.
On store replacement or truncate, discard the old state.
An explicit ANALYZE corrects drift.

**On reopen, start from today's estimate by bytes**, and add the
changes from there. Do not start from the last analyzed rows
with no change. Nothing in digres runs ANALYZE by itself. So a
table analyzed at 1,000 rows, and grown to 10 million, would
count as 1,000 rows after a restart, until someone analyzes it.
A low estimate is the dangerous one: the planner then picks a
nested loop over a large table.

Do not pay for exact ordering between the counter and
the sample snapshot. In particular, a transaction that
commits during sampling can cause a small error. Test a
large concurrent load separately because its error can
last until the next refresh.

[table]: sm/sm3/src/table/table.cc
[session]: sm/sm3/src/catalog/session.cc

### Check whether the write cost is worth it

1. Compare the current estimate, a frozen estimate and
   the proposed delta on identical data. Include growth,
   mass deletes, updates, VACUUM and a held snapshot.
2. Check EXPLAIN from fresh sessions and from one session
   across cache expiry. Include ANALYZE after own writes,
   concurrent commits, savepoints, truncate and restart.
3. Measure ordinary insert, update and delete throughput
   and p99 latency. Include one-row transactions, bulk
   operations and many writers on one table.

The count adds work to each insert, delete and commit, so it
needs the user's approval before it is built. Keep it only if it
prevents large estimate errors without a material cost on
ordinary writes. A rough count does not justify a new recovery
protocol.

## Dropped: a sample drawn by an empty-table load

The study loaded and analyzed a table in 754 ms, and in 495 ms
with the sample drawn by the load. Nearly all of that gain was
the search of phase A. With the search fixed, the load and the
ANALYZE are estimated at 480 ms, and the load needs no change.
What the load's sample still does better is the distinct count
of a clustered column. That needs a fix that works for every
table, not only for a new one: see below.

## Later work driven by measurements

- **Refresh.** If stale distributions hurt plans, also
  count changed rows. An update counts once here. Use a
  change fraction to prioritize maintenance. Net growth
  alone misses a table whose values all changed. First
  log which tables would qualify. Defer a new worker.
- **Distinct values of a clustered column.** This is the largest
  error left. A column that repeats each of 6,000 values 100
  times in a row is recorded with about 1,200. Even slots do not
  help, as the rows of one slot repeat the same few values.
  Compare an estimator that counts the values a slot, and not
  only those seen once, at equal read cost.
- **Sketches.** Try [HyperLogLog](ty/include/ty_hll.h)
  only for selected columns whose distinct estimates
  remain poor. Build it on an existing complete stream.
  A sketch of the sample misses unseen values. Deletes
  and updates can make a merged sketch stale.
- **Correlated predicates.** If two predicates together
  cause bad plans, test joint frequencies from the same
  sample. Separate distinct counts cannot capture that
  dependency. This needs planner support.

## Validation for each change

1. Repeat the [study workload][method] on optimized builds
   with the same data and several seeds. Include a table
   larger than the cache. Separate size calls, block reads
   and device bytes.
2. Compare estimated and actual counts for base tables,
   equality, ranges, joins, grouping and partial indexes.
   For positive counts, report the larger of estimate over
   actual and actual over estimate. Report zeros separately.
3. Record median and worst errors alongside chosen plans
   and query times. Investigate large errors that change
   a plan before trading away more accuracy.
4. Extend the [sampler tests][tests], [rel tests][reltest]
   and [planner drift tests][drift] where applicable.
   Run the debug sm, aa and dg suites for changes to sm.
   Preserve existing isolation scenarios.
5. Update [sm statistics](sm/STATISTICS.md) and
   [planner statistics](dg/STATISTICS.md) for each change
   that ships. Record the measured cost and limitations.

[method]: ROWSTORE_STATS_STUDY.md#how-to-reproduce-the-study
[tests]: sm/sm3/test/test_sample.cc
[reltest]: sm/rel/test/test_stats.rel
[drift]: dg/test/estimate_drift.sh
