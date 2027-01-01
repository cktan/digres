# COLSTORE_REVIEW: a review of the Column Store's design

Status: a proposal of 2026-12-28. Since then, §3.4 (one deletes
entry per RG, [`COLENTRY_PLAN.md`](COLENTRY_PLAN.md)), skipping
the `_id` CG on batch scans (`sm_vec_scan*`), expanding
`col_dead()` directly into `vector<uint8_t>`, and reading the
`sorted` bit in `id_rno()` have been built. The design of record
is [`COLSTORE.md`](COLSTORE.md).

The question has two parts. How should digres get fast analytics?
How should the query optimizer get good statistics?

Each claim has one of these marks:

| Mark | Meaning |
| --- | --- |
| **[M]** | measured for this review (§9 says how) |
| **[R]** | read in the code or the documents, which are named |
| **[E]** | estimated from the numbers here; not measured |
| **[L]** | from public literature (§10), or recalled from it |

---

## 1. The recommendation

**Keep the base: immutable files, versioned metadata in RocksDB,
a delta store. Change three things, in this order.**

1. **Let more queries reach fx, and run fx on all cores.** The
   storage is not the first limit. A query on fx takes 15 to 150
   ms on 3,000,000 rows. The same kind of query on PostgreSQL's
   executor takes 250 to 840 ms **[M]**.
2. **Give the planner live statistics.** The row groups (RGs)
   hold good statistics when they are written. The planner sees
   them only after a user runs `ANALYZE`. Let the sealer refresh
   them, and let the planner ask the RG keys about a range.
3. **Merge small RGs into large segments, in a new file format.**
   A merge replaces elimination. One file holds all columns of
   about 120,000 rows, in blocks of 10,000 or less.

**The best first step is small: the sealer runs the existing
`ANALYZE` when a table grows by a tenth.** `ANALYZE` of 300 RGs
takes 34 ms **[M]**. It needs no new format and no new statistic.

**Do not start with the format.** Decode is a large part of a fx
query, but fx is still 6 to 12 times faster than the path that
most queries take now.

---

## 2. What is good, and stays

- **A file never changes, and RocksDB decides visibility.** A
  remote worker, a file cache and S3 need no coordination.
- **A commit changes the delta store and the RG keys at once.** A
  snapshot sees each row one time.
- **Moves by sm fail no user transaction.** The sealed tombstone
  is transparent to first-committer-wins.
- **Pruning reads no file.** Zonemaps and filters are in RocksDB.
- **Statistics are made when an RG is written.** All values are
  in memory at that time.
- **Decoded arrays are what ty and fx read.** There is no
  conversion between them.

---

## 3. What limits fast analytics

### 3.1 Most queries do not reach fx

Medians, 3,000,000 rows, 12 columns, one session **[M]**:

| Query | Path | ms |
| --- | --- | --: |
| `sum` of an `int4` | fx | 26 |
| `sum(sk::bigint)`, the same column | row | 301 |
| `sum` of a `numeric(12,2)` | fx | 44 |
| `sum` of a `float8` | row | 277 |
| TPC-H Q6, by its shape | fx | 15 |
| TPC-H Q1, by its shape | fx | 147 |
| the same with `HAVING count(*) > 0` | row | 839 |
| `count(*)`, no filter | row | 194 |
| `count(*)` where a text column = a constant | row | 254 |
| join and group, `sum` of an `int4` | fx | 124 |
| join and group, `sum` of a `numeric` | row | 699 |
| `count(DISTINCT int4)` | row | 732 |
| top 10 by a `numeric` | row | 477 |

- **The path is one hook above the aggregate** (`plain_query()`
  in `dg/src/backend/access/sm/fx_scan.c`) **[R]**. It declines
  `HAVING`, `DISTINCT`, a subquery, a window, grouping sets, an
  `OR`, a text qual and a `sum` of `int8` or a float.
- **`count(*)` alone needs no scan.** Each RG key has its row
  count. The hook declines it, as the query names no column
  **[R]**.

### 3.2 A query uses one core

- digres has no parallel query
  ([`../DG-vs-PG.md`](../DG-vs-PG.md)), and fx has one table for
  each execution ([`../fx/FX_DESIGN.md`](../fx/FX_DESIGN.md))
  **[R]**.
- An RG is a natural unit of parallel work. A CG is immutable,
  and its decode shares nothing.
- The gain is near the count of the cores for a scan with an
  aggregation **[E]**.

### 3.3 A read costs more than its values

Time to read a column from cached files, 3,000,000 rows **[M]**:

| Column | Files, KB | Read, ms | zstd, ms | CRC32C, zstd and decode, ms |
| --- | --: | --: | --: | --: |
| `_id` | 3,696 | 1.5 | 0.1 | 4.8 |
| `int4`, plain | 10,453 | 2.7 | 7.6 | 8.6 |
| `numeric(12,2)`, plain | 12,015 | 3.0 | 28.8 | 30.1 |
| `float8`, plain | 11,013 | 2.8 | 28.6 | 30.0 |
| `date`, dictionary | 441 | 0.6 | 0.8 | 4.4 |

- **zstd is most of the cost of a plain number**, at 2.5 to 10 ns
  a value. A simple scalar loop that unpacks frame of reference
  with bit packing takes 1.2 to 1.5 ns **[M]**. FastLanes reports
  more than 40 values in a CPU cycle **[L]**.
- **Row scans read the `_id` CG** (`rg_read_cgs()` in
  `sm3/src/colstore/colstore.cc`) **[R]**. Batch scans
  (`sm_vec_scan*`) now skip it (`with_ids = false`). At the
  review, it was about 6 ms of the 26 ms of a one-column `sum`
  **[M]**. The RG key already has the row count.
- **Each file holds a copy of its filter**, and a scan reads and
  checks it for nothing. Filters are 22% of the bytes of this
  table's files, and 99% of the `_id` files **[M]**. RocksDB
  holds the copy that prunes.
  **Fixed on 2027-01-01**: a new file has no copy (ISSUE.md
  2.50).
- **An RG is 10,000 rows, and a CG is a file.** This table has
  3,900 files for 98 MB. A billion rows of it would have 1.3
  million files **[E]**. On S3, a full scan needs a request for
  each.

### 3.4 Deleted rows are expensive to read

**Fixed on 2026-12-29** by one deletes entry for each RG
([`COLENTRY_PLAN.md`](COLENTRY_PLAN.md) §1.1): 6% deleted costs 3%
more than none. What follows is as the review found it.

`sum(a)` on 1,000,000 rows **[M]**:

| State | ms |
| --- | --: |
| no change | 7.2 |
| 0.5% deleted, markers | 9.0 |
| 1% deleted | 12.0 |
| 6% deleted | 24.5 |
| 5% updated, some seconds later | 25 to 38 |
| the changed rows, loaded into a new table | 6.8 |

- RG compaction starts at 20% dead. So a table can stay 3 times
  slower for all its life.
- **At the review, the code copied the bitmap a bit at a time**:
  a validmap into a `vector<bool>`, then into a byte for each row
  (`col_dead()` and `fx_scan.c`) **[R]**. `col_dead()` now
  expands directly into `std::vector<uint8_t>` (`TY_VEC_NOTVALID`
  or `0`).

### 3.5 The write path is slow

- A load of 300,000 rows from another table takes 3.8 s: 79,000
  rows, or 950,000 values, in a second **[M]**.
- `ty_chunk_build` takes 535 ns for each distinct `int4`, and
  1,061 ns for each distinct text of 32 bytes **[M]**. It makes a
  `std::string` key for each value, a set and a sorted list of
  them **[R]**.
- **One sealer thread does all the work of a catalog** **[R]**.
  It waits for a table lock, so a lock on one table can stop the
  seals of all the others. The review of the code reproduced it.

### 3.6 Elimination works against the scan

- An RG under half live goes back into RocksDB as rows, and is
  sealed again. Each row is written two more times.
- It needs the moved-in version, a rule in first-committer-wins,
  and a rule in the write path of sm1.
- There is no merge of small RGs. A compacted RG stays small.

---

## 4. What limits the plans

### 4.1 What the planner has now

| Input | Source | Fresh? |
| --- | --- | --- |
| row count | the RG keys and the `_id`s drawn, but only after a first `ANALYZE` | yes |
| pages | the bytes of all CGs and of the delta store | yes |
| null fraction, common values, histogram, correlation | 30 stored rows for each RG, at the last `ANALYZE` | no |
| distinct count | the merged sketches, at the last `ANALYZE` | no |
| several columns together | none; `CREATE STATISTICS` is refused | |
| cost of a scan | all columns, at the cost of PostgreSQL's executor | |
| cost of a fx path | always 0, and 200 rows with a key | |

### 4.2 The errors

The planner's rows against the true rows **[M]**:

| Case | Estimate | True |
| --- | --: | --: |
| analyzed: `sk = 77` | 290 | 300 |
| analyzed: a range of a clustered column | 30,493 | 30,004 |
| analyzed: a join on a key | 120,986 | 120,000 |
| **never analyzed**: `t > 50000` | 680 | 50,000 |
| **four times larger since**: `t > 100000`, all new | 40 | 300,000 |
| 9,000 rows, no RG yet: `c = 3` | 45 | 900 |
| that table joined to 3,000,000 rows | 13,056 | 270,000 |
| two equal columns: `sk = 77 AND g = 77` | 1 | 300 |
| a function: `extract(year from sd) = 1995` | 15,000 | 438,000 |
| groups of two equal columns | 118,489 | 500 |
| groups on fx: 750,001 keys | 200 | 750,001 |

- **The sketches and the stored rows are good.** The first three
  lines show it. The problem is when they reach the planner.
- **Nobody runs `ANALYZE` for the user.** digres has no
  autovacuum. New dates, the most used range of an event table,
  are always outside the histogram.
- **The zonemaps have the answer.** They are current for each
  snapshot, and the planner never asks them.
- **The estimate of fx is a constant** (`add_fx_path()`) **[R]**.
  Its cost of 0 hides a bad choice. Its 200 rows also reach the
  `Sort` and the `Limit` above it.

---

## 5. Improvements inside the present design

Ordered by the expected gain against the cost.

| Improvement | Gain | Work |
| --- | --- | --- |
| **Refresh statistics in the sealer** (§6.1) | removes errors of 75 to 7,500 times | small |
| **Answer `count(*)` from the RG keys** | 194 ms to about 1 ms **[E]** | small |
| **Skip the `_id` CG in a batch scan** that writes and locks no row | 6 of 26 ms on one column **[E]** | small |
| **Estimate the fx path**: rows from `estimate_num_groups()`, cost from the columns read | correct plans above fx | small |
| **Take the filter out of the CG file** | 22% fewer bytes of this table **[E]** | small; a new file format number |
| **Widen fx**: `HAVING`, `OR`, `IN`, text quals on codes, `sum` of `int8` and floats, then top-N, `DISTINCT` and subqueries | 6 to 12 times, for each shape | medium, in parts |
| **Run RGs in parallel in fx**: one thread takes one RG, and partial states are combined | near the count of cores **[E]** | medium |
| **Expand the validmap by words**, and keep the fast loops for blocks with no dead row | part of 3 times | small |
| **Build chunks on fixed-width keys**, with no string for each value | a faster load; must be measured | medium |
| **More than one sealer thread**, and no wait for a table lock | seals go on under a lock | small |
| **Keep decoded RG metadata in memory**, by `(rg_id, ver)` | matters from about 10,000 RGs **[E]** | small; needs a memory limit |

Two of these cost memory or CPU, so they need approval first: the
parallel scan and the metadata cache.

A float `sum` in parallel adds in another order, so its last
digits can change from run to run. PostgreSQL's parallel plans do
the same.

---

## 6. Statistics as a part of the store

This section holds for every design in §7 and §8.

### 6.1 Refresh by the sealer

1. The sealer adds the rows of each committed seal, load and RG
   compaction to a count for the table. A bulk load's commit must
   report its rows too, as an insert's does.
2. When the count passes a tenth of the analyzed rows, or when
   the table has its first RG, the sealer runs `sm_tbl_analyze`.
3. digres makes the `pg_statistic` rows as it does now.

- **The work is geometric.** A table that grows to N rows is
  analyzed about 24 times for each factor of 10 **[E]**.
- **Aborts cost nothing.** Only commits are counted.
- **An `ANALYZE` moves the catalog's epoch**, so sessions make
  their kept estimates again. The limit of a tenth bounds this.

### 6.2 Ask the RG keys about a range

A new call of sm takes the bounds of a scan, and returns three
counts: the rows of RGs that cannot match, that may match, and
that match whole. The planner uses it in this way:

1. RGs that cannot match give 0 rows.
2. RGs that match whole give all their rows.
3. The other RGs give a share, from their min and max, or from
   their histograms (§6.3).
4. The bytes of the RGs that may match, in the columns read, are
   the cost of the scan.

- **New rows count at once.** The case of 40 against 300,000 rows
  becomes nearly exact.
- **Bounds on two columns are tested on the same RG**, so a
  correlation that follows the load order is seen.
- **It costs about 1 µs for each RG** **[E]**, from 0.43 ms for a
  scan that prunes all 300. Above some 10,000 RGs, use the
  histogram alone, or the large segments of §7.

### 6.3 What each RG or segment stores

| Statistic | Now | Proposal | Merges? | After a delete |
| --- | --- | --- | --- | --- |
| rows, dead rows | yes | same | adds | exact |
| nulls, min, max | yes | same | yes | a bound, until the rewrite |
| HyperLogLog of 1,024 registers | yes | same | yes | too high, until the rewrite |
| random rows | 30 | 30 for an RG, 60 for a segment | yes | dead rows are left out |
| heavy hitters | no | the 16 most common values, with counts | yes, with a known error | too high, until the rewrite |
| histogram | no | 32 parts of equal rows | yes, with a known error | scaled by the live rows |
| `sorted`, and overlap with neighbours | `sorted` read by `id_rno()` for binary search | also track overlap | yes | same |

- **A dictionary gives the heavy hitters nearly free.** Its codes
  are counted in one pass.
- **The histogram of 32 parts is measured already.** In a
  simulation in [`COLSTATS_PLAN.md`](COLSTATS_PLAN.md) §6.1, it
  is within 0.98 to 1.01 of the true rows for clustered columns.
  Stored rows give 0.55 to 1.36.
- **Nulls stay simple:** one count. No structure is made for
  them.

### 6.4 One synopsis for each table

The sealer keeps the merged statistics of a table in memory, and
stores them as the table's `ANALYZE` record.

1. Merge the statistics of each new RG into the synopsis.
2. Do not subtract an RG that goes. A sketch cannot do it.
3. Build the synopsis again from all RGs when a fifth of its rows
   have gone. This is what `ANALYZE` does today, in 34 ms for 300
   RGs **[M]**.
4. Update it after a commit only. A crash loses the newest part,
   and the first pass at open builds it again.

So a refresh stops reading every stats key. By the rates of
`COLSTATS_PLAN.md` §6.3, those keys are 950 MB for a billion
rows.

### 6.5 Several columns, and any expression

- **Run the qual on the stored rows at plan time.** A sample of
  up to 10,000 rows stays in memory for each table in use. The
  planner evaluates the whole qual on it. This sees `LIKE`,
  functions and correlated columns. HyPer plans in this way
  **[L]**.
- **Use it only with enough hits.** With fewer than about 10
  hits, use the per-column statistics. `sk = 77 AND g = 77` is
  0.01% of the rows, so no small sample finds it.
- **Count groups of columns from the sketches and the sample
  together**, as Freitag and Neumann do **[L]**. The sketch gives
  each column's count. The sample corrects for the correlation.
  This is for the case of 118,489 against 500 groups.

### 6.6 Joins

1. Use the merged heavy hitters of both sides for the common
   keys, as PostgreSQL does with its common values.
2. For the other keys, use the distinct counts and the overlap of
   the ranges of both sides.
3. Later, keep a sample of keys by hash: keep a key if its hash
   is under a limit. Two tables then keep the same keys, so the
   sample joins. It costs disk space, so measure it first.
4. At run time, pass the min, the max and a bloom filter of the
   build side to the scan of the probe side. This prunes RGs, and
   it also makes a wrong estimate cheaper.

---

## 7. The recommended storage: segments made by merges

The seal stays as it is, at 10,000 rows. So the delta store stays
small. A scan of 9,500 delta rows takes 1.3 ms, against 0.1 ms
for an RG **[M]**. A direct seal of 120,000 rows would make the
delta store too slow to scan.

**A new job of the sealer merges small RGs into a segment.**

```
delta store --seal--> RG, 10,000 rows --merge--> segment, ~120,000 rows
   RocksDB              as now                    one file, blocks
```

### 7.1 The segment

- **One file for all columns.** A column is one range of bytes,
  so a reader still reads only its columns.
- **Blocks of at most 10,000 rows.** Each block has its own
  zonemap, so pruning is as fine as today. The size suits
  `FX_BATCH_MAX` and 16-bit codes.
- **Light encodings first**: frame of reference with bit packing,
  dictionary, run length, delta, and ALP for floats. Use zstd
  only where it saves much, as for long text. This costs disk
  space: the `numeric` column takes 10.6 MB packed, and 8.1 MB
  with zstd **[M]**.
- **One CRC32C for each column's range**, not two for each file.
- **One RG key, one stats key and one filter for each column.**
  Metadata becomes about 12 times smaller. The sketches of a
  billion rows go from about 650 MB to 54 MB **[E]**.

DuckDB uses row groups of 122,880 rows, and SQL Server at most
1,048,576 **[L]**.

### 7.2 The merge

1. Choose neighbours: 12 full RGs, or RGs and segments with many
   dead rows.
2. Write the new segment's file from their live rows, with no
   lock on them.
3. Take X on the inputs, NOWAIT. If a writer holds one, try again
   later. The file is kept.
4. Read the deletes entries again. Put the rows deleted since
   the write of the file on the segment, at their new places.
5. Put the segment's keys, erase the inputs' keys, and commit.

- **The lock is short.** Today, RG compaction holds X while it
  writes the files.
- **`rg_map_rno` stays, with one more field.** The segment
  stores, for each input, its first `rno` and its dropped set.
- **Elimination goes, and the moved-in version with it.** An RG
  under half live merges with its neighbours. This removes a rule
  of first-committer-wins from sm1.
- **A deletes entry covers a block.** Its bitmap has a bit for
  each row of a block, so a delete writes no more than today,
  and two writers conflict no more often.
- **The disk cost is one more write of each row**, and the old
  files until no snapshot reads them.

### 7.3 A cluster key, as an option

`WITH (storage = columnar, cluster_by = 'ts')` sorts the rows in
a merge. Then zonemaps prune a column that the load order does
not follow. SingleStore and ClickHouse have sort keys **[L]**.

- **The gain is for selective queries on that key.** Zonemaps
  take a pushed qual on 1% of the rows from 273 ms to 3.3 ms
  ([`../bench/README.md`](../bench/README.md) §4).
- **`_id`s are then not in order.** The `_id` column takes more
  space, and a write by `_id` after a join is slower.
- **Do it last.** It needs the merge, and no other part needs it.

---

## 8. Completely different designs

### 8.1 One kind of table: rows that freeze into columns

Every table is a row store. A background job turns cold ranges of
the primary key into column blocks, with the row store's keys and
indexes over both. HyPer's data blocks, and CedarDB after them,
are of this kind **[L]**.

- **Gives:** one table type; primary keys, foreign keys, unique
  indexes and SERIALIZABLE on analytic data; no choice at
  `CREATE TABLE`.
- **Gives up:** the simple rule that a column store has no index.
  Each index entry must find a row in a block. The purge, SSI,
  the btree and the LSM index must all learn of blocks.
- **When to choose it:** if one table must serve both kinds of
  work. It is the best goal for users, and the largest change to
  sm1.

### 8.2 A columnar copy of a row store table

The row store stays the authority. `CREATE COLUMNAR INDEX ON t`
makes a copy in segments. The copy is fed by commits, with the
delta store as its buffer. SQL Server's nonclustered columnstore
index and TiFlash are of this kind **[L]**.

- **Gives:** transactions, keys and point reads as they are, and
  fast scans beside them. The copy can be dropped and built
  again, so an error in it loses no data.
- **Gives up:** disk space for two copies, and work at each
  write. A query must merge the changes not yet in the copy, or
  accept old data.
- **It reuses most of today's code.** The primary key takes the
  place of `_id`. It fits beside §7, and can come after it.

### 8.3 Open files, with RocksDB as the catalog

Segments are Parquet files, or files of a newer open format.
RocksDB keeps the list of files, the snapshots, the deletes and
the statistics. DuckLake and Iceberg divide the work in this way
**[L]**.

- **Gives:** other tools read the data in S3 with no export.
- **Gives up:** control of the encodings, and ty's exact types.
  digres's `numeric`, collation keys and annex need a mapping. A
  reader of the files alone does not see deletes.
- **Better as an export**, unless open data is a goal of its own.

### 8.4 Column pages inside RocksDB

A column block is a RocksDB value. There are no files, no pending
keys and no file GC.

- **Gives:** one commit, one recovery and one backup.
- **Gives up:** large reads in one step, and workers that read a
  file with no RocksDB. RocksDB's compaction rewrites the blocks.
- **Rejected:** it works against the plan for S3 and remote
  workers.

### 8.5 The choice

| Design | Scan speed | Writes | Keys and indexes | Change to sm1 | Fits remote workers |
| --- | --- | --- | --- | --- | --- |
| today, with §5 and §6 | good | as now | none | none | many small files |
| **segments by merges (§7)** | best | one more rewrite | none | smaller than today | yes |
| rows that freeze (§8.1) | best | best for hot rows | all | very large | in part |
| a columnar copy (§8.2) | best | two writes | all, in the row store | small | yes |
| open files (§8.3) | good | as now | none | none | yes |
| pages in RocksDB (§8.4) | medium | rewrites | possible | medium | no |

**§7 is first, as the others need its segments.** The frozen rows
of §8.1 and the copy of §8.2 both use the same file, encodings
and statistics. So §7 loses no work if the user later wants
either.

---

## 9. What was measured, and its limits

- **Machine:** 4 cores of an Arm Neoverse-N3, 15 GB, on
  2026-12-28. A build and other tests ran at the same time, with
  a load of 2 to 5. Small differences mean nothing here.
- **Program:** `dg/build/digres-release`, built at 11:21 that
  day. It is a few source commits behind `2976420f`. By their
  diff, they change clean-up, the seal's count and exit, and no
  scan code.
- **Data:** 3,000,000 rows of 12 columns, made by a formula. Its
  numbers repeat, so zstd looks better on it than on real data.
  All files were in the page cache.
- **Times:** the median of 3 to 9 runs, from the client.
- **Not measured:** TPC-H itself, a cold disk, S3, many sessions
  at once, parallel fx, any encoding in fx, and another system
  beside digres.
- **The scripts** are in `bench/build/colreview/`, which git
  ignores.

---

## 10. Sources

- DuckDB,
  [tuning workloads](https://duckdb.org/docs/lts/guides/performance/how_to_tune_workloads):
  row groups of 122,880 rows, and parallel work by row group.
- Microsoft,
  [columnstore data loading](https://learn.microsoft.com/sql/relational-databases/indexes/columnstore-indexes-data-loading-guidance):
  rowgroups of up to 1,048,576 rows.
- Microsoft,
  [columnstore overview](https://learn.microsoft.com/tr-tr/sql/relational-databases/indexes/columnstore-indexes-overview):
  the tuple mover, and the background merge of small rowgroups.
- SingleStore,
  [Cloud-Native Transactions and Analytics](https://images.go.singlestore.com/Web/MemSQL/%7Bd1e77ba1-0e3e-4194-8438-2e289cb2b87c%7D_research-paper-cloud-native-transactions-and-analytics-in-singlestore.pdf):
  a columnstore as an LSM tree, with sort keys.
- Afroozeh and Boncz,
  [FastLanes](https://ir.cwi.nl/pub/33289/33289.pdf): the
  decoding of bit-packed integers.
- Freitag and Neumann,
  [Every Row Counts](https://mail.vldb.org/cidrdb/papers/2019/p23-freitag-cidr19.pdf):
  sketches and samples together, for groups.

These were read as search results and abstracts, not in full.
What the text says of HyPer, CedarDB, ClickHouse, TiFlash,
DuckLake, Iceberg and ALP is from memory.

---

## 11. The steps

Each step is of use alone, so the work can stop after any of
them.

1. **Set the baseline.** Add the queries of §3.1 and the
   estimates of §4.2 to `bench/`, with TPC-H at a small scale.
   → verify: two runs of one build agree within 5%.
2. **Refresh statistics in the sealer** (§6.1).
   → verify: with no `ANALYZE`, each estimate of one column in
   §4.2 is within 2 times of the true rows.
3. **Give the fx path real rows and costs.**
   → verify: `EXPLAIN` shows about 750,000 groups, not 200, and
   `fx_scan.sh` passes.
4. **Take the cheap scan gains**: `count(*)` from the RG keys, no
   `_id` CG in a read-only batch scan, the validmap by words.
   → verify: the baseline, and the visibility tests of
   `fx_scan.sh`.
5. **Widen fx**, one shape at a time.
   → verify: each shape gives the row executor's result, on
   random data and at a low `work_mem`.
6. **Run RGs in parallel in fx.**
   → verify: the same results as one thread; tsan finds nothing;
   the speed on 4 cores is at least 3 times that of one.
7. **Ask the RG keys at plan time** (§6.2), and run the qual on
   the stored rows (§6.5).
   → verify: `t > 100000` is within 10% just after the load, and
   the plan time of a small query does not change.
8. **Build the segment file and its encodings in ty** (§7.1).
   → verify: each type gives back its values; decode and size
   against today's CG, on TPC-H data.
9. **Merge RGs into segments, and stop elimination** (§7.2).
   → verify: the scenarios of `sm1/mvcc` pass with no change; a
   crash at each step loses no row; writers and merges run
   together with a constant sum.
10. **Decide on a cluster key and on §8.1 or §8.2**, with the
    numbers of the steps before.

---

## 12. Risks

- **The merge needs the hardest care.** A writer with an old
  snapshot must find its row after a merge of many inputs. Test
  the map of `rno`s before the job that uses it.
- **Two formats exist for a time.** The reader must take both, or
  a user must load the tables again.
- **Light encodings can take more disk** than zstd. Let the
  writer choose for each column and block.
- **A parallel query takes cores from other sessions.** It needs
  a limit for the server, not only for the query.
- **Automatic statistics change plans with no action by the
  user.** `EXPLAIN` should show when they were made.

---

## 13. Decisions for the user

1. **The order.** Is it right to do the executor and the
   statistics before the storage?
2. **Automatic `ANALYZE`.** May the sealer run it, and is a tenth
   of growth the right limit?
3. **Cores.** How many threads may one query take?
4. **Disk against speed.** May a table grow by some 10 to 30% for
   a decode that is several times faster?
5. **Old tables.** Must a new build read today's CG files, or may
   a user load the data again?
6. **The long goal.** Is it a separate analytic table, as now, or
   one table for both kinds of work (§8.1, §8.2)?
