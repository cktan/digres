# Plan for approximate colstore statistics

**Use the delta rows ANALYZE already reads.** Keep the
samples and sketches that each row group stores. Collect
file sizes during the same pass over the groups.

The [study](COLSTORE_STATS_STUDY.md) and [measurements][data]
cover sm and digres at `8730d7ad`. The [original design][old]
describes the statistics already in use.

[data]: bench/results/colstore-stats-8730d7ad.csv
[old]: sm/COLSTATS_PLAN.md

## Scope

- Improve estimates that can change the choice of plan.
  Accept sampling error and stale estimates between runs.
- Add no work to inserts, commits or rollbacks. Keep the
  catalog and row group formats. Read no column files.
- Keep explicit ANALYZE, its lock, cancellation, transaction
  and cache invalidation rules. Keep one snapshot across
  group versions, deletes and the delta scan.
- Use estimates only for planning. Keep exact visibility,
  pruning, constraints and SQL results independent of them.

## Phase A. Collect file sizes once

1. **Confirm the baseline.** Count calls to `fileset_list`
   during `sm_tbl_analyze`. Separate later planner calls.
   Check for two lists and one delta scan.
2. **Separate the delta size.** Extract the heap part of
   [`tbl_size`][table]. Call it with the same flags from
   [`analyze_table`][analyze]. Keep the existing size API
   for the planner and SQL size functions.
3. **Sum file sizes in the sampler.** Share the addition
   in [`col_bytes`][col] with [`sample_columnar`][sample].
   Add each column file and the annex before skipping a
   fully deleted group. Return this total in `sample_t`.
4. **Record the total.** Add it to `heap_disk` before
   the empty table check. Keep `heap_raw` and `heap_mem`
   specific to the delta store. Leave row stores alone.
5. **Verify the result.** Require one list per analysis.
   Compare bytes with `tbl_size` on a stable snapshot.
   Cover empty, fully deleted and annexed groups. Repeat
   the existing concurrent seal case.

Do not pass an earlier list into the sampler. A seal between
that list and the delta scan can make rows disappear from
the sample. Keep `at_one_snapshot` around both reads.

## Phase B. Sample tables with only delta rows

1. **Keep a small reservoir.** When no sealed rows live,
   draw up to 300 visible tuples during the existing delta
   scan. Use the sampler's random generator. Keep counting
   rows and bytes as today.
2. **Decode only the retained tuples.** Copy each selected
   tuple before the cursor advances. Sort the sample by
   `_id`. Use the row store decoder and scalar estimator
   with the full live population. Skip dropped columns.
3. **Bound memory.** Measure peak bytes on wide tuples.
   Divide a fixed byte budget by the largest tuple size
   seen so far, including slot overhead. Cap the result
   at 300. When the cap falls, discard random slots
   uniformly before offering the new tuple. A zero cap
   leaves the count alone. Do not skip only wide rows.
4. **Check planner estimates.** At 8,000 rows with a 90%
   common value, require an estimate within 10% of 7,200
   across a fixed set of seeds. Confirm that the sample
   uses one scan and no extra point reads.

Handle an empty table as today. A table with live sealed
rows and no surviving stored sample needs separate care.
Do not describe the delta alone as representative of it.

## Phase C. Include a representative share of delta rows

Do this separately from the delta-only change. A full
group of 10,000 rows supplies just 30 sample rows. Adding
300 from a tail of 9,000 would give the tail 91% of the
sample for 47% of the table.

1. **Keep two reservoirs.** Use the current sealed sample
   and a separate 300-row delta reservoir. Count the live
   rows in each source. Preserve their source and order.
2. **Choose the combined size.** Let `R` and `D` be the
   live counts. Let `r` and `d` be the reservoir sizes.
   For two nonempty samples, start with the largest size
   that both can supply in proportion.

   ```text
   n = floor(min(300 * target, r * (R + D) / R,
                                d * (R + D) / D))
   delta_share = n * D / (R + D)
   ```

3. **Draw the shares.** Round the delta share randomly
   according to its fractional part. Draw that many delta
   rows and the balance from the sealed sample uniformly
   without replacement. Restore order within each source.
   For a negligible tail, allow a draw of zero.
4. **Decode the two formats separately.** Keep the packed
   row cursors for sealed rows. Decode delta tuples into
   the same per-column value and null arrays. Preserve
   alignment, missing defaults and wide value handling.
   Keep all backing bytes alive through estimation.
5. **Estimate over the right population.** Use `R + D` for
   the mixed sample. Keep `rg_rows` as the live sealed
   count. Compute correlation in scan order. Recheck this
   approximation for updates that move rows to the delta.
6. **Check the extremes.** Cover a tiny tail, a large
   backlog, a full reservoir, no surviving sealed sample
   and groups that hit the byte limit. If either source
   lacks a usable sample, keep the existing sealed
   estimates where available. Measure loss of detail when
   the delta cap reduces the combined sample.

For one full group and 9,000 delta rows, keep 30 and 27.
Keep the sealed path unchanged when there is no delta.

### Keep distinct counts useful on mixed tables

Test this with the mixed sample before shipping it. The
sample alone estimated 1 to 25 matches for 19 rows. A
combined HyperLogLog (HLL) sketch estimated 18 every time.

1. **Limit the trial.** Start with narrow, fixed-width
   columns on mixed tables. Set a budget for key encodes
   per analysis. Measure the case of 18,000 values first.
   It covers both columns of the mixed fixture.
2. **Extend the running sketch.** While scanning the delta,
   add every eligible non-null value to its column's HLL.
   Use the same canonical key and hash as [ty][chunk].
   Take the high 32 bits. Do not add two distinct counts.
3. **Discard partial coverage.** If the budget runs out,
   discard the incomplete union for that column. Do the
   same for an incompatible collation or a value that
   would require an external read. Keep actual errors.
4. **Compare fallbacks.** Test the sample estimator against
   the current sealed estimate on small and large tails.
   When no delta row was drawn, retain the sealed path
   with its original population. Never label an incomplete
   sketch as a union.
5. **Decide on cost.** Require a stable estimate on the
   mixed fixture with 1,000 keys. Also test disjoint keys,
   all unique values, skew and updates. Reject a policy
   that loses the existing accuracy on large sealed tables.

A delta-only table can start with just the sample. Hashing
all 8,000 rows bought little on the two examples. The
prototype's extra work scales with rows times columns.
Do not enable it for every column by default.

## Phase D. Reduce repeated work only where it matters

1. **Measure a large table.** Compare a warm repeat, a
   first run after VACUUM, an append and scattered deletes.
   Record logical bytes, block reads, peak memory and
   time separately for sizing, sampling and estimation.
   Include new sessions and repeated EXPLAIN in one session.
2. **Bound metadata memory first.** If the list dominates
   memory, use [`fileset_open` and `fileset_next`][list].
   Carry the same reservoir, row order and sketches across
   batches. Compare with a single list at the same seed.
   Batching still visits every group.
3. **Avoid unpacking unused rows.** If copying dominates,
   validate lengths and use views into one stats value.
   Copy a surviving row only when the reservoir takes it.
   Keep validation of malformed records. This saves CPU
   and allocation. It still reads the same keys.
4. **Test reuse only if key reads dominate.** Prototype
   a bounded cache of sealed summaries over fixed ranges
   of group IDs. Compare with rereading every stats key.
   Drop the prototype if it saves little on real loads.

A cached range would need the following rules.

- Match the store, schema, collation versions and ordered
  list of visible group IDs and versions. Exclude groups
  with deletes from reuse at first. Still check deletes on
  every visit. Never cache a transaction's private changes.
- Retain mergeable HLL registers and a bounded sample with
  the eligible count. Merge samples by the represented
  counts. Give each retained row its original order.
  Do not concatenate equal samples from unequal ranges.
- Rebuild a changed range from its visible keys. A cache
  miss, restart or eviction falls back to today's reads.
  Charge all memory to the cache, including sample bytes.
- Keep the delta separate. Do not write a shared summary
  on the insert, seal, commit or abort path.

This cost is hard to justify for the 100 groups measured.
Defer a persistent summary, an approximate delta count and
any change to the planner's cache until measurements show
a problem. The sealer's queue counts can drift. They would
also give no sample of a new value.

## Verification and rollout

1. **Check sm3.** Extend [the colstore tests][tests] for
   sample weights, counts, ordering, bytes, malformed
   values and a concurrent seal. Update assertions that
   explicitly exclude delta values only with that feature.
   Keep the existing snapshot and live count checks.
2. **Check the sm API.** Extend [the relation test][rel]
   for delta-only and mixed tables. Retain the skew case
   that requires sketches from every group.
3. **Check digres.** Extend [the estimate tests][drift].
   Compare `pg_stats`, EXPLAIN and actual rows before and
   after a seal, delete, update, rollback and ANALYZE.
   Check cache invalidation in a second session.
4. **Measure each change separately.** Use release builds
   and the [study fixtures][data]. Report medians, ranges
   and plan choices. Check wide rows and high targets.
   Use debug builds for the sm, aa and dg suites.
5. **Ship independently.** Land the single pass and the
   delta-only case separately. Gate mixed sampling on the
   distinct count comparison. Update [the design][old]
   and [planner notes][dg] with each behavior change.

No MVCC rule changes. The existing concurrent seal test
can express the snapshot requirement in sm3.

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
