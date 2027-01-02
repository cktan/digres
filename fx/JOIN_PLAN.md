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

**An empty build side ends the join.** If the build keeps no row,
in memory or in a file, an inner, a right and a semi join have no
row left to give. They do not read the probe side.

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
  whose build side is all the rows of its parent keeps them in
  memory, past the limit, and does not spill again.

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
  fx_cancel_t cancel;                   // as for an aggregate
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
     join, which gives it to the result at once, with a null for
     each probe column. It takes no place in a partition: it
     matches nothing, and a null key hashes to one partition
     that could outgrow the limit.
   - A row of a spilled partition goes to its file.
   - Any other goes to the rows of its partition, in blocks that
     never move.
2. **Evict.** While the rows and the table of their count pass
   the limit, write the largest partition to its file, free its
   blocks, and mark it spilled. With no spill the join fails with
   `FX_ERR_LIMIT`. A semi or an anti join first drops the rows of
   repeated keys in that partition. If half of its rows go, it
   stays in memory.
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

The buffers of the files are not counted either. A file being
written has a buffer of 64 KB, so the 16 files of a side take
1 MB at most. The buffers of the build side are freed when the
build ends, before the probe side makes its own, and a child runs
after both. A file being read has a buffer of 64 KB.

## 5. The files

The files are fx's spill files (`fx_spill_writer_t`): 16 for each
side, raw, fixed width, by hash. A child reads a file as a
source, hashes the keys again with its seed, and so needs no hash
in the file. A child that takes a round of partitions reads the
files one after the other, as one source. A file is deleted when
it is read, or when its round can give no row: a partition of an
inner join with no probe file, for example. The files a child
does not open are deleted when it closes.

## 6. Errors and the host

The same as the aggregate's: `FX_ERR_LIMIT` with no spill or no
level left, `FX_ERR_SPILL` for a file or a hook that fails, and
`FX_ERR_INTERRUPTED` if the host's check stops the join. `grow`
and `gone` are called as for an aggregate. The check is called
before each batch of a source, with a spill or with none. It is
also called for each block of rows as the table is made, and as
the rows with no match are looked for.

## 7. Tests

- Each kind against a plain loop over both sides, with nulls,
  repeated keys, empty sides, and two keys.
- The same with a limit that spills: the result of each kind is
  the same, as a set, and every file is deleted.
- A semi and an anti join of one repeated key give their rows
  with no spill, under a limit that fails an inner join. With
  many other keys in the partition, they need fewer levels than
  an inner join.
- A partition with nothing to join deletes its files when it is
  skipped, before the join closes.
- A hot key: one key for all the rows of the build side gives
  the right rows, past the limit, if the join has a spill, and
  `FX_ERR_LIMIT` if it has none and the rows do not fit. A semi
  and an anti join of it stay near the limit, by the bytes they
  take. Many keys in the partition of a hot key are told apart.
- The limit to the byte, at the row that doubles the table. The
  most memory of each kind, when the table doubles while rows
  fill the blocks.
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
- **The test of the limit.** `new_row()` tests the blocks and the
  table of the rows in memory at two times: when a partition
  needs a new block, and at the row that makes the table double.
  The second can come while each partition has a block with room.
  The test counts the rows that are there, not those the blocks
  could hold, so a join does not spill before it must.
- **No salt.** The table is an array of pointers to the first row
  of a chain, and a row holds its hash. A probe compares the hash
  of each row in the chain, then the keys. (The group table keeps
  a salt in its entries.)
- **The prefetch.** The probe asks for the slots of a whole batch
  first, and then for the first row of each chain, before it
  walks any chain, as DuckDB's probe does. It made a probe of 20
  million rows against 2 million build rows 1.9 times faster. The
  link of the table asks for a slot some rows ahead.
- **Repeated keys.** A semi and an anti join look for one match,
  so one row of each key is enough. `drop_repeats()` keeps the
  first row of each key of a partition before it would go to a
  file. A pass that halves the partition is paid for by the rows
  that go. After any other pass the partition is evicted, and has
  no more of them. A join that fits the limit does no such work.
  (DuckDB does not link the repeated rows into its table, but
  keeps and spills them.)
- **The hot key.** A round of one partition that holds all the
  build rows of its level, one level or more down, is taken to be
  one key that no split makes smaller. Its join keeps the rows in
  memory, past the limit, as PostgreSQL's hash join does, and does
  not spill again. A semi and an anti join look for one match, so
  their join of a hot key keeps the first row of each key only,
  and stays near the limit. It compares the keys, as two keys can
  share a partition at each level. For that it links each row
  into the table as it is read, and makes the table again when
  the rows outgrow it. The other joins of a semi or an anti join
  keep every row: a lookup for each build row would slow them.
  The size of the rows does not decide this: the
  limit counts whole blocks, and the last one can have room, so
  rows that would fit with no such room can still be evicted.
  With no spill, the join fails with `FX_ERR_LIMIT` as soon as
  the rows pass the limit.
- **Null keys.** A probe row with a null key is never looked up:
  it is a miss at once. A build row with a null key is given at
  once by a right or full join, as a miss, and is kept by no
  join.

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
- Keys of floats, text and numerics, with the types.

## 10. How dg calls the join

The decision was option 1: the hook sits above the aggregate, so
that the whole `join, filter, aggregate` runs on batches
([`FX_DESIGN.md`](FX_DESIGN.md#9-how-dg-calls-fx) §9 says what
the code does). A custom join path, with a tuple for each row, is
for later: it would speed up any statement with a join, but each
result row becomes a tuple.

What the code does that the proposal did not say:

- The conditions of the join come from the parse tree, not from
  the planner's join paths. A nested loop with a parameterized
  inner side removes the join clause from the path, and the
  planner's equivalence classes absorb the equalities. The
  parse tree keeps them.
- A qual of one table is read from the planner's restrictions of
  that table. The planner may derive one from the join, such as
  `b.y = 5` from `a.x = b.y` and `a.x = 5`. It is a true qual of
  the table, and the aggregate is the same with it.
- The upper path has no relids. The scan names its two tables
  itself, and `createplan.c` no longer overwrites them.
- A table with no qual has no fx execution of its own: the join
  reads the sm scan. A table with a qual has the qual in a plan
  of its own, and reads its rows.
- Estimates are good after `ANALYZE` only. Before it, the probe
  side can be the smaller table, and the join is then slower, not
  wrong.

What waits: outer, semi and anti joins (the kinds fx has),
more than two tables, float or text keys, and a join under
another query level.
