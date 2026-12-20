# JOIN_PLAN: the hash join, past the memory limit too

This is the design of fx's hash join, and the code follows it
except where section 8 says it does not. The files are
`src/fx_join.cc`, `src/fx_group.{h,cc}` (the hash of the keys),
`src/fx_spill.{h,cc}` (the files), `include/fx.h`, and
`test/test_join.cc`.

The plan takes the algorithm of the author's `hop`
(`src/hashjoin.c`, which the author owns) and the ideas of
DuckDB's `JoinHashTable` and `PhysicalHashJoin` (MIT licensed,
`ext/duckdb-src-2.0.1`). [`SPILL_PLAN.md`](SPILL_PLAN.md) has the
files, the levels and the host's hooks: a join uses them as they
are.

## 1. What is taken from each

From hop:

- Two sides: the build side (hop's RIGHT) fills a table, and the
  probe side (LEFT) is read once against it.
- Rows that cannot be joined now go to 16 files by their hash,
  one set for each side. A pair of files is joined again, on a
  child, one level deeper, with a new seed.
- The join types: inner, left, right, full, and the two filters
  semi (IN) and anti. A hit bit on a build row finds the rows of
  a right or full join that nothing matched.

From DuckDB:

- **The table is sized after the build side is in**, to the rows
  it has, and not grown as they come. A table of the exact size
  is small, and one pass makes it.
- **A partition spills whole.** The build rows go to 16
  partitions by their hash. When memory passes the limit, the
  largest partition goes to its file, rows and all, and stays
  there. A probe row for it goes to the probe file of the same
  partition. There is no rule of "a hash already in the table
  must go in": that rule has no bound on a hot key.
- **A round takes more than one partition.** The spilled
  partitions are joined in rounds: a child takes the next
  partitions, in order, as long as their build rows and table fit
  the limit. Small partitions need no further split.
- **A partition that does not fit is split again** with a new
  seed (DuckDB re-partitions). A hot key does not split: a child
  whose build side is all the rows of its parent fails with
  `FX_ERR_LIMIT`, and so does level 10.

Not taken: hop's callbacks and bloom filter, DuckDB's threads,
perfect hash join, and runtime filters. They come later (section
9).

## 2. The plan

```cpp
typedef struct fx_join_plan_t {
  fx_join_kind_t kind;                  // inner, left, right, full, semi, anti
  std::vector<fx_type_t> probe_columns; // the probe source's columns
  std::vector<fx_type_t> build_columns;
  std::vector<int32_t> probe_keys;      // columns of each, as many
  std::vector<int32_t> build_keys;      //   as the keys, of the same types
  uint64_t memory_limit;                // the build rows and the table
  fx_spill_t spill;                     // as for an aggregate
} fx_join_plan_t;
```

- The result is the probe columns, then the build columns. A miss
  of an outer join gives null for the other side. Semi and anti
  give the probe columns only.
- Keys are i16, i32, i64 or bool: the same types as a group's. A
  null key never matches, as in SQL. The caller drops the columns
  it does not need, and filters in the source.
- `fx_join_open` takes both sources, and fx owns them from then,
  as `fx_open` does. `fx_join_next` and `fx_join_close` are as
  `fx_next` and `fx_close`.

## 3. The algorithm

1. **Build.** For each build row, hash the keys with the seed of
   the level. Its partition is bits 32 to 35 of the hash.
   - A row with a null key is dropped, but for a right or full
     join, which gives it as a miss.
   - A row of a spilled partition goes to its file.
   - Any other goes to the rows of its partition, in blocks that
     never move.
2. **Evict.** While the rows and the table of their count pass
   the limit, write the largest partition to its file, free its
   blocks, and mark it spilled. With no spill the join fails with
   `FX_ERR_LIMIT`.
3. **Finish the build.** Count the rows in memory, make the table
   of that size, and link each row to the head of its slot.
4. **Probe.** For each probe row, hash its keys.
   - A null key is a miss now: it can match nothing.
   - A row of a spilled partition goes to the probe file of that
     partition.
   - Any other walks the chain of its slot. It gives a pair for
     each row with the same hash and keys, and sets that row's
     hit bit. Semi stops at the first, and anti keeps the row
     only if there is none.
   - A probe batch can give more rows than a result takes, so the
     probe keeps its place in the batch and in the chain.
5. **Misses of the table.** A right or full join walks the rows
   in memory and gives each one with no hit, with a null probe
   side. Then the table and the rows are freed.
6. **Rounds.** Take the spilled partitions in order. Put them
   together while their build rows and table fit the limit. Open
   a child on them: a join of the same plan, over the files as
   sources, one level deeper. Give its rows, close it, and go on.

## 4. Memory

The limit is for the build rows and the table. A row is a header
of 24 bytes (the next row, the hash, the hit bit), and then the
columns as the spill file has them (`fx_spill_layout_t`). The
table has a 64-bit entry for each slot, with a slot for each row
and a half more, up to a power of two. The eviction counts the
table of the rows as they would be.

The batches of a source and a result are small (at most
`FX_BATCH_MAX` rows) and not counted, as for an aggregate.

## 5. The files

The files are fx's spill files (`fx_spill_writer_t`): 16 for each
side, raw, fixed width, by hash. A child reads a file as a
source, hashes the keys again with its seed, and so needs no hash
in the file. A child that takes a round of partitions reads the
files one after the other, as one source.

## 6. Errors and the host

The same as the aggregate's: `FX_ERR_LIMIT` with no spill or no
level left, `FX_ERR_SPILL` for a file or a hook that fails.
`grow`, `gone` and `check` are called as for an aggregate, and
the host's check is made once for each batch of a source that
spills.

## 7. Tests

- Each kind against a plain loop over both sides, with nulls,
  repeated keys, empty sides, and two keys.
- The same with a limit that spills: the result of each kind is
  the same, as a set, and every file is deleted.
- A hot key: one key for all the rows of the build side gives
  `FX_ERR_LIMIT` when it does not fit, and the right rows when it
  does.
- A host that refuses, and a host that stops.
- A result of more than one batch for a repeated key.
- Random plans: sizes, key ranges, limits, batch sizes and kinds
  drawn from a seed, against the same loop. `FX_JOIN_SEED` sets
  the seed, for a long run.

## 8. What the code does that the plan did not say

- **Blocks.** A block of rows is a sixty-fourth of the limit, at
  most 256 KB, and at least one row. With a larger block, 16
  partitions with a part-full block each could take more than the
  limit, and a join would split again and again for rows that
  fit.
- **No salt.** The table is an array of pointers to the first row
  of a chain, and a row holds its hash. A probe compares the hash
  of each row in the chain, then the keys. (The group table keeps
  a salt in its entries.)
- **The prefetch.** The probe asks for the slots of a whole batch
  first, and then for the first row of each chain, before it
  walks any chain, as DuckDB's probe does. It made a probe of 20
  million rows against 2 million build rows 1.9 times faster. The
  link of the table asks for a slot some rows ahead.
- **The hot key.** A round whose build rows are all the build
  rows of its level, one level or more down, and do not fit,
  fails at once with `FX_ERR_LIMIT`. Without the check it fails
  at level 10, after 10 levels of files.
- **Null keys.** A probe row with a null key is never looked up:
  it is a miss at once. A build row with a null key is kept only
  for a right or full join, to be given as a miss.

Measured on a build side of 2 million rows of two int8, and a
probe side of 20 million, half of them matching (release build,
files in the page cache):

| Limit | Inner join | Semi join |
| --- | --- | --- |
| none | 2.1 s | 1.6 s |
| 60 MB | 2.6 s | 2.1 s |
| 15 MB | 2.4 s | 2.1 s |

## 9. Later

- The bloom filter of the build hashes, to drop the probe rows
  that no spilled build row can match (hop's `use_bloom_filter`).
- A filter on the probe source from the build's min and max
  (DuckDB's runtime filters).
- A join in a plan that has a filter and an aggregate over it.
- dg's planner: a plan with a join gives the two scans to fx.
- Keys of floats, text and numerics, with the types.

## 10. Proposal: how dg would call the join

This is not built. It asks for a decision.

Today `dg/src/backend/access/sm/fx_scan.c` takes an aggregate
over one column store table. The join gives it a second shape,

```sql
SELECT [k,] agg(...) FROM a JOIN b ON a.x = b.y [WHERE ...]
[GROUP BY k]
```

where a and b are column store tables, `x` and `y` have the same
integer or bool type, and each qual is `c <op> constant` on one
table.

The pipeline is three fx executions that pass batches, with no
new fx call:

1. A scan of a, and a scan of b, each as an `fx_open` of a plan
   with the qual as its filter and the needed columns as
   `out_cols`. Each is a source for the join.
2. `fx_join_open` on the two, as build and probe.
3. `fx_open` of the aggregate plan, with the join as its
   source. A small adapter turns `fx_join_next`'s result into an
   `fx_batch_t`.

The choices that need a decision:

| Choice | Option 1 | Option 2 |
| --- | --- | --- |
| Where the hook sits | The upper-rel hook, as now: it sees an aggregate whose input is a join of two column store scans. | The join-path hook: a custom join path for any join of column store scans, and PostgreSQL's executor runs what is above. |
| What it buys | The whole `join, filter, aggregate` runs on batches. No row is made for PostgreSQL. | Any statement with a join, but each result row is made as a tuple: the join is faster, the rest is as now. |
| What it costs | Only the aggregate over a join is faster. The code of the aggregate shapes grows by the join's. | A path with a cost model of its own, so that the planner picks it, and a tuple for each row. |
| Build side | The smaller table by the planner's row estimate. | The same. The planner's join order is kept. |
| Memory | One `memory_limit` for each of the three executions, as `work_mem` is shared today. | The join's alone. |

The recommendation is option 1 first: it is the shape that
columnar storage speeds up, it reuses `fx_scan.c`'s plan text and
error handling, and it can grow to option 2 later. The build side
is the table with fewer estimated rows, and a tie takes the
second table in the `FROM` list.

What waits on the decision: the plan text for a join, the
planner's test of the shape, the `EXPLAIN` of the join, and the
dg test (the shape, run on fx and on PostgreSQL's executor, with
`work_mem` small so that the join spills).

