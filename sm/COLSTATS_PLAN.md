# COLSTATS_PLAN: statistics stored with each row group

Status: in progress. For column store tables, it fixes dg issues 53
and 96 ([`../ISSUE.md`](../ISSUE.md)). When it is
built, it replaces [`COLANALYZE_PLAN.md`](COLANALYZE_PLAN.md) and
the floor from the RG keys ([`COLSTORE.md`](COLSTORE.md#121-analyze)
§12.1).

`ANALYZE` of a column store table reads 100 row groups (RGs). It
sees nothing of the others. This plan stores a sketch of each
column and a few random rows with each RG, when the RG is
written. `ANALYZE` then merges what is stored, of every RG, and
opens no file of a column group (CG).

It is a first version, made to be simple. §8 lists what can
follow.

Out of scope: row store tables, and any use of these statistics
by a scan.

---

## 1. A worked example

Table `ev(kind text, ts int8)` has two RGs of 10,000 rows:

| RG | Distinct `kind` | Its sketch | Its 30 random rows |
| --- | --- | --- | --- |
| 1 | `click`, `view` | of 2 values | (`click`, 17), (`view`, 902), ... |
| 2 | `buy`, `click`, `view` | of 3 values | (`buy`, 10311), (`click`, 14007), ... |

`ANALYZE` does this:

1. Merge the two sketches of `kind`. A value in both RGs counts
   once, so the merged count is 3, not 5.
2. Put the rows together: 60 rows, 30 from each RG.
3. Take the common values, the histogram and the null fraction
   from the 60 rows, and the distinct count from the sketch.

**Each does what the other cannot.** A sketch counts distinct
values, and knows no value. A row sample knows values, and misses
the rare ones.

---

## 2. Terms

| Term | Meaning |
| --- | --- |
| RG, CG | row group, column group ([`COLSTORE.md`](COLSTORE.md#2-terms) §2) |
| `rno` | a row's number in a version of an RG |
| sketch | the registers of a HyperLogLog, as `ty_hll.h` has them |
| width | the bits of a hash that pick the register; 10 gives 1,024 registers |
| stored rows | the random rows of an RG version that this plan stores |
| stats key | the versioned key that holds the sketches and the stored rows of one version of an RG |

---

## 3. The design

### 3.1 The stats key

One key for each version of an RG, in the table's store:

| Relid | Key |
| --- | --- |
| `0x0006` | `0x00 ‖ 0x0006 ‖ be64(rg_id) ‖ ver ‖ ~wts ‖ ~seq` |

Its value:

| Field | For each |
| --- | --- |
| format version | RG |
| `be16(attnum)`, `be16(length)`, the sketch | CG but the `_id` CG |
| `be32(rno)`, `be32(length)`, the row as a tuple | stored row |

- **`rg_build_flush` puts it**, with the RG key and the filter
  keys, in the same transaction. So the seal, a bulk load, RG
  compaction and `rewrite_table` all write it.
- **`rg_job_t::end` erases it**, with the filter keys.
- **No scan reads it.** In the RG key, each scan of the table
  would read and decode it.

### 3.2 The sketch

`ty_chunk_build` makes it, beside the CG's filter. It has the set
of distinct keys already, and for a bloom filter their hashes.

- **A sketch has 1,024 registers** (width 10), and takes the high
  32 bits of `ty_chunk_key_hash`.
- **It is stored in the smaller of two forms**: 2 bytes for each
  register in use, or 5 bits for each register. The most is 641
  bytes. A column of 10 values in the RG takes 21 bytes.
- **An annexed value has its hash already**, of its whole key
  ([`COLANNEX_PLAN.md`](COLANNEX_PLAN.md) §6). So equal long
  values count once.

### 3.3 The stored rows

- **A full RG stores 30 rows.** An RG of fewer rows, as one that
  is full by its bytes or was compacted, stores its share: 30 for
  each `rg_rows`, rounded up. So a row of a small RG does not
  weigh more than a row of a full one.
- **They are drawn by `floyd()`**, from a generator seeded by the
  `rg_id` and `ver`. The writer has every row in memory, so the
  draw reads nothing.
- **A stored row is a tuple**, as a row of the table's row store
  form. A tuple older than an `ADD COLUMN` reads the column's
  missing value, as it does in a row store table.
- **An annexed value is stored as its annex pointer**, and counts
  as a wide value, as it does today.

### 3.4 What ANALYZE does

1. List the RGs that the snapshot sees. Read each one's dead rows
   (`col_dead`).
2. Read each RG's stats key.
3. Merge its sketches into the registers of each column. An RG
   with no CG of a column added since adds the missing value.
4. Offer its stored rows to a reservoir of `300 * target` rows.
   Leave out a row whose `rno` is dead.
5. Count the delta store's rows, for the table's row count. Take
   no value from them.
6. Estimate each column from the rows and its merged sketch.

An RG with no stats key is `SM_ERR_CORRUPT`: each RG has one.

### 3.5 The delta store and small tables

**The values in the delta store are left out.** The sealer keeps
it at about one RG's rows, which is less than 1% of a table of
100 RGs.

**A table with no RG gets no column statistics.** Its row count
is recorded, and the planner uses its defaults. There is no other
way of `ANALYZE` for a small table. A small table is a row store
table by default, and that has its own `ANALYZE`.

**The rows of the delta store are still counted.** The planner's
row count is the count at the `ANALYZE` and the `_id`s drawn
since. A count that left out the delta store would be zero for a
table with no RG.

### 3.6 How the distinct count is made

In this order:

1. No value repeats in the sample, and the sketch counts nine
   tenths of the rows that are not null, or more: unique (`-1`).
2. Every value in the sample repeats, and the sketch is within
   three of its standard errors of the sample's count: the
   sample's count. A column of few values stays exact, with its
   whole list of common values.
3. Otherwise the sketch's count, at least the sample's distinct
   values and at most the rows that are not null.

These are the rules of today's estimator for a table whose every
RG was read. The rules for a table read in part go, and so does
the floor from the RG keys.

---

## 4. Each case

| Case | What happens |
| --- | --- |
| A deleted row | not in the sample. Its value stays in the sketch until RG compaction, at a fifth dead (§5) |
| RG compaction | the next version gets a stats key, of its live rows |
| Elimination | the stats key is erased. The rows are in the delta store, and count again at their next seal |
| The fold | changes no stats key: a version keeps its `rno`s |
| `ADD COLUMN` with a default | §3.3 and §3.4 |
| `DROP COLUMN` | its sketch is passed over, and its value in a stored row is not read |
| `ALTER TYPE`, `CLUSTER` | the rewrite makes new RGs, and their stats keys |
| A collation's new version | keys of two versions do not merge. If an RG's collation version is not the column's, the column uses the sample alone |
| NaN, the infinities | each is a key like any other, and counts once |
| Nulls | not in a sketch; a stored row has them |
| Abort, a savepoint's rollback | the stats key is a write of the transaction, and goes with it |
| A crash, `PREPARE` | as the RG key |
| An old snapshot, an open cursor | an `ANALYZE` reads the stats keys of the versions it sees, so a version and its next never both count |
| Two writers | no conflict: a key is put once, under a new `(rg_id, ver)` |
| `TRUNCATE`, `DROP TABLE` | the store goes whole |
| A temporary table | the same keys, in its temporary store |
| Indexes, `SERIALIZABLE` | a column store table has neither |

---

## 5. What it changes

| | Today | With this plan |
| --- | --- | --- |
| RGs that count | 100 | all |
| skewed column, 300 RGs (dg issue 53) | half of the true count | 93% |
| a range of a clustered column (§6.1) | 0.12 to 2.08 of the true rows | 0.55 to 1.36, simulated |
| rows in the sample, at target 100 | 30,000 | 30 for each RG, at most 30,000 |
| equal long values (dg issue 86) | the sample's count | counted once |

**What gets worse:**

- **A table of fewer than about 1,000 RGs has a smaller sample.**
  Ten RGs give 300 rows. A range that holds 1% of them rests on 3
  rows.
- **A higher target does not make the sample larger** than the
  rows that are stored.
- **A deleted value counts until its RG is compacted.** Today's
  floor and sketch leave it out (dg issue 57). If each RG has ten
  values in a tenth of its rows, and they are deleted, the count
  is 11 and not 1.
- **A clustered column's count has the sketch's error**, up to 4%
  in §6.2. The floor of today is within 0.4%.
- **A small column store table has no column statistics.** A
  filter on it is estimated by the planner's defaults, 0.5% of
  the rows for an equality. A join with a large table can get a
  bad plan. A row store table does not have this.

---

## 6. Measured

### 6.1 Ranges of a clustered column

Measured on 2026-12-21. The table has 3,000,000 rows, 300 RGs. A
column grows with the row number, at a rate that changes every
10,000 rows. Each of 60 ranges holds 30,000 rows, 1% of the
table, and `ANALYZE` ran 5 times at target 100. The planner's
estimate, over the true rows:

| System | 5th percentile | Median | 95th percentile |
| --- | --- | --- | --- |
| digres, column store | 0.12 | 0.90 | 2.08 |
| digres, row store | 0.05 | 0.54 | 3.85 |
| PostgreSQL 18.6 | 0.40 | 1.02 | 1.48 |

**The cause for the column store is the 100 RGs.** The other 200
leave gaps in the histogram. The row store's error is not this
plan's.

A simulation of the same kind of ranges, 5th to 95th percentile:

| Column | RGs | 100 RGs read | 30 stored rows | A histogram of 32 parts for each CG |
| --- | --- | --- | --- | --- |
| clustered, the rate changes | 300 | 0.19 to 2.08 | 0.55 to 1.36 | 1.00 to 1.00 |
| clustered, the rate changes | 2,000 | 0.22 to 2.55 | 0.81 to 1.22 | 1.00 to 1.00 |
| clustered, a tenth of the rows late | 300 | 0.18 to 2.08 | 0.65 to 1.34 | 0.98 to 1.01 |
| random, uniform | 300 | 0.93 to 1.08 | 0.85 to 1.14 | 0.99 to 1.01 |
| random, log-normal | 300 | 0.92 to 1.08 | 0.85 to 1.16 | 0.90 to 1.06 |

### 6.2 Distinct counts from stored sketches

Measured in a prototype of the sketches alone, on `2d1806e0`:
3,004,000 rows, 300 RGs, 12 columns. "Before" is `f241c2e7`,
which had the floor and no sketch.

| Column | True | Before | Width 8 | Width 10 | Width 12 |
| --- | --- | --- | --- | --- | --- |
| `nan_inf`: NaN and the infinities in each RG | 304 | 303 | 279 | 309 | 309 |
| `overlap5`: 1 RG in 20 of the same 100 values | 386 | 385 | 394 | 372 | 374 |
| `late30`: grows, 30 values of disorder | 3,034 | 2,347 to 2,529 | 3,129 | 3,049 | 3,013 |
| `skewed`: log-uniform to 1,000,000 | 446,713 | 23,229 to 23,873 | 409,638 | 416,576 | 435,743 |
| `null90`: nine tenths null | 49,887 | 39,624 to 47,222 | 49,304 | 49,989 | 49,652 |
| `uniform100k` | 100,000 | 94,344 to 99,100 | 90,990 | 95,868 | 97,934 |
| `clustered`: dg issue 37 | 3,004 | 3,000 | 3,129 | 3,024 | 2,982 |
| `orders4`: 4 rows a value, ascending | 751,000 | 750,000 | 726,684 | 735,191 | 752,877 |

The error of a sketch alone, over 100 to 2,000 random sets of
each size from 100 to 1,000,000 values:

| Width | Typical (RMS) | Worst seen |
| --- | --- | --- |
| 8 | 4.8% to 6.4% | 28.9% |
| 10 | 2.3% to 3.2% | 11.0% |
| 12 | 1.1% to 3.0% | 6.5% |

### 6.3 Costs

| Cost | Sketches, width 10 | 30 stored rows |
| --- | --- | --- |
| disk, of the RGs' bytes | +1.5%, measured | about +1%, estimated |
| a bulk load, instructions | +0.3%, measured | not measured |
| a seal, instructions | less than its variation, measured | not measured |

**`ANALYZE` reads every stats key**, so its cost grows with the
table. For the 12 columns of §6.2, a key has 4.7 KB of sketches,
measured, and about 3 KB of rows, estimated. 300 RGs are 2 MB.
100,000 RGs, a billion rows, are about 800 MB. In memory, a merge
of a million sketches of 10,000 values took 1.3 s.

---

## 7. Rejected

- **Statistics in a transaction of their own, apart from the
  seal's.** Each RG has its own key, so there is no contention to
  avoid. An abort of a bulk load would have to undo each key. A
  version and its next would both count, until GC deletes the old
  files.
- **Statistics of the whole table, updated by each seal.** Row
  counts can be subtracted. A sketch, a minimum, a maximum and a
  histogram of equal parts cannot, so to drop a CG is to merge
  all the others again. Each writer would also write the same
  key, and conflict.
- **Stored rows with no sketch.** On the skewed column of dg
  issue 53, a sample of 300,000 rows finds 26% of the values.
- **A histogram for each CG, in this version.** It is the best
  for a range (§6.1), but serves a range only. The stored rows
  also give common values and the correlation.
- **The zonemaps as a histogram.** They are exact for a clustered
  column with no late rows. For a log-normal column they give 0
  to 0.29 of the true rows.
- **The filter keys as sketches.** Bloom filters of different
  sizes do not merge.
- **Sketches in the RG key, or in the CG files.** Each scan reads
  the RG keys. `ANALYZE` would open every file.
- **More RGs read at a higher target.** It does nothing at the
  default target, and `ANALYZE` still opens the files.

## 8. Later

Each is left out until a measure asks for it:

1. More stored rows: 100 would cost about 3% of disk.
2. A histogram for each CG.
3. A merged result that `ANALYZE` keeps, so that the next one
   reads only the stats keys of new RGs. It is for a table of
   about 100,000 RGs.
4. A plan that merges the stats keys with no `ANALYZE` run by the
   user. digres has no autovacuum, so statistics get old.
5. Statistics of several columns together, from the stored rows.

---

## 9. To decide

1. **The tests that change** (§10, step 3). They check counts
   that §5 gives up. They need approval before an edit.
2. **30 rows or 100.** Recommended: start at 30. Step 2 measures
   both. The number is not part of the format, so a later change
   is for the RGs written after it.

## 10. Steps

1. **Sketches in ty.** `ty_hll.h` gets a pack, and a merge of
   packed registers. `ty_chunk_build` makes the sketch. Tests, in
   `ty/test`: a merge of two sketches equals the sketch of both
   sets, in both forms; a damaged sketch is refused.
2. **The stats key in sm3.** `rg_build_flush` writes it, and
   `rg_job_t::end` erases it. Measure the disk, a load and a
   seal, at 30 and 100 rows. Tests, in `test_colstore.cc`: the
   key after a seal, a load, a compaction, an elimination, an
   abort and a savepoint's rollback; the draw is uniform; an RG
   of fewer rows stores its share.
3. **`ANALYZE` reads the stats keys.** The rest of
   `sample_columnar`, `rg_distinct_of`, and the sketch in memory
   go. Tests, in `test_colstore.cc`: a skewed column, a range of
   a clustered column, a deleted stored row, an added and a
   dropped column, equal annexed values, and a table with no RG.
   The tests that change:
   - `test_colstore.cc`: the row shares of "ANALYZE samples a
     column store table's row groups and delta" and "ANALYZE's
     null fraction counts row groups and the delta"; the bounds
     of the "ANALYZE's count from the RG keys" and "ANALYZE's
     sketch" tests; "leaves out deleted values" and "leaves out a
     dictionary's deleted values", whose rule goes.
   - `sm/rel/test/test_colanalyze.rel`, and the column store
     parts of the other `.rel` files that analyze.
4. **digres.** `dg/test/estimate_drift.sh` gets a range of a
   clustered column. `server.sh` and `fx_scan.sh` analyze small
   column store tables: check what their plans need. Measure
   `ANALYZE` against today's.
5. **Documents.** `COLSTORE.md` §4.3, §11 and §12.1 get the
   design. `COLANALYZE_PLAN.md` goes. dg issue 53 gets its
   status.

`sm1/mvcc` gets no scenario: sm1 knows no RG and no statistics.
