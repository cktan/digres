# Plan for approximate rowstore statistics

**Start with a cheaper ANALYZE.** Then improve the planner's
row estimate between analyses. Measure the remaining cost
before adding work to a bulk load or maintaining sketches.

The [study](ROWSTORE_STATS_STUDY.md) and [measurements][data]
cover sm and digres at `8730d7ad`. This plan concerns row
stores only. Each phase can ship independently.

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

## Phase A. Reduce the cost of sampling

### Stop the primary-key search earlier

The sampler divides the heap into estimated 8 KiB slots.
It bisects key ranges to find each slot's boundaries. The
search currently stops at 4 KiB or after 256 halvings.
More divisions can cost many size probes without finding
a better boundary.

1. Pass a stopping size from [`read_slots()`][sample] through
   `tbl_keys_at()` to [`rel_keys_at()`][rel]. Give the
   bisection routine the same size at every depth.
2. Use 16 KiB for rowstore ANALYZE. Keep the 4 KiB default
   for all other callers, including [ordinary scans][scan].
3. Keep the 8 KiB slots, pilot size, depth limit, target
   and reservoir algorithm. Preserve the measurement of
   the actual bytes spanned by each chosen range.
4. Test repeated endpoints, empty slots, long shared
   prefixes, sparse keys, memtables and concurrent flushes.
   Check that the cursor counts no row twice within a pass.

| Median sm time at target 100 | Current | Trial at 16 KiB |
| --- | ---: | ---: |
| Narrow rows, integer key | 273 ms | 56 ms |
| Wider rows, integer key | 847 ms | 98 ms |
| Text key with a shared prefix | 80 ms | 75 ms |

These figures measure elapsed time on one machine.
The trial did not consistently reduce block reads. Keep
the change if it reduces time on integer keys without
a material loss in plan quality on the other layouts.

[sample]: sm/sm3/src/analyze/sample.cc
[rel]: sm/sm2/src/rel/rel.cc
[scan]: dg/src/backend/access/sm/smstore.c#L4525

### Skip a pilot that cannot change the decision

Make this a separate change after measuring the search.

1. For at most 30 keyed slots, go straight to the existing
   full scan. The pilot would select every slot and then
   discard its work.
2. For generated IDs, let `N` be the last ID issued and
   `budget = 10 * 300 * target`. Skip the pilot when
   `N + 511 <= budget`. Use an overflow-safe comparison.
3. Derive the generated-ID run length from the average
   width found by the scan for reporting. Preserve the
   full-scan count, sample order and interrupt checks.
4. Test both sides of each cutoff. Include empty tables,
   deleted rows and a large statistics target.

The longest generated-ID run is 512 IDs. Rounding the last
run up can add at most 511 IDs. The conservative test keeps
the existing pilot when rounding could affect the choice.
Avoid drawing every slot before a full scan.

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
   the increments local to the transaction. Avoid a map
   lookup or shared lock per row on the common path.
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
On reopen, start from the last analyzed estimate and zero
deltas. An explicit ANALYZE corrects drift.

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

Keep the delta only if it prevents large estimate errors
without a material cost on ordinary writes. A rough count
does not justify a new recovery protocol.

## Phase C. Reuse the stream of an empty-table load

Compare against the faster sampler from phase A. The study
saved 34% on combined load and analysis time with integer
keys. The load itself took 12% longer. Tables with generated
IDs broke even. These results used the original sampler.

1. Prototype an opt-in load with analysis requested.
   Start at the sm3 API. Defer the SQL interface until
   the combined cost justifies it.
2. Use only the exclusive empty-table path in
   [`tbl_load_open()`][table]. Draw from accepted heap
   tuples where [`rel_load()`][rel] has the key and value.
   Skip secondary index streams.
3. Keep a uniform reservoir of up to `300 * target` rows.
   Bound bytes as well as rows. Include keys and allocation
   costs. On overflow, abandon the entire sample. Skipping
   only wide rows biases it.
4. Finish the load and its index checks first. Sort the
   sample by storage key to preserve correlation. Pass it
   and the accepted row count to the existing
   [estimators](sm/sm3/src/analyze/analyze.cc).
5. Publish through the normal transactional statistics
   path. Release the sample on completion or error.
   If coverage is incomplete, run the ordinary sampler
   for the requested analysis.
6. Check duplicate keys, fallback to ordinary inserts,
   partial and expression indexes, cancellation and abort.
   Verify that later explicit ANALYZE still samples afresh.

Measure load time, analysis time, peak memory, total time
and heap reads. Test both key layouts. Retain this option
only where it improves combined cost or plan quality.

## Later work driven by measurements

- **Refresh.** If stale distributions hurt plans, also
  count changed rows. An update counts once here. Use a
  change fraction to prioritize maintenance. Net growth
  alone misses a table whose values all changed. First
  log which tables would qualify. Defer a new worker.
- **Clustered values.** Compare shorter, dispersed runs
  with the existing sampler at equal read cost. Use the
  same rows for all columns. Check cold block reads and
  range estimates before reducing the target.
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
