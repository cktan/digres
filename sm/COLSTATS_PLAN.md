# COLSTATS_PLAN: statistics stored with each row group

Status: built. The code is `sm3/src/colstore/colstore.cc` (the
stats key), `sm3/src/analyze/` (`ANALYZE`) and ty's `ty_hll.h`.
For column store tables it fixes dg issues 53 and 96
([`../ISSUE.md`](../ISSUE.md)).

Each row group (RG) of a column store table stores a sketch of
each column and a few random rows, when it is written. `ANALYZE`
merges what is stored, of every RG, and opens no file of a column
group (CG).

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
| stored rows | the random rows of an RG version that its stats key holds |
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
| `be32(rno)`, `be32(length)`, the row's values | stored row |
| `be16(length)` and the bytes, or `0xffff` for null | value of a stored row, by column |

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
  each `rg_rows`, and at least one. A share that is not whole is
  rounded up as often as its fraction says (issue 1.14). So a row
  of a small RG weighs about as much as a row of a full one.
- **They are drawn by `floyd()`**, from a generator seeded by the
  `rg_id` and `ver`. The writer has every row in memory, so the
  draw reads nothing.
- **A stored row is its values, by column**, each one as its CG
  holds it, at most `col_max_value` (2,048 bytes). It is not a
  tuple, so it has no limit of 65,535 bytes for the row (dg issue
  99). A dropped column's value is stored as null.
- **A row ends at the columns its RG had.** For a column added
  since, `ANALYZE` takes the column's missing value, as a scan
  does.
- **An annexed value is stored as its annex pointer**, and counts
  as a wide value.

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

An RG with no stats key is `SM_ERR_CORRUPT`: each RG has one. So
is a stored value of another length than its type's width, or
than its varlena header says, and a value past the table's
columns.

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
2. Every value in the sample repeats, none is too wide to
   compare, and the sketch is within three of its standard errors
   of the sample's count: the sample's count. A column of few
   values stays exact, with its whole list of common values.
3. Otherwise the sketch's count, at least the sample's distinct
   values and at most the rows that are not null.

The counts are of the rows in RGs. A count over a tenth of them
is recorded as a fraction, which scales with the table.

---

## 4. Each case

| Case | What happens |
| --- | --- |
| A deleted row | not in the sample. Its value stays in the sketch until RG compaction, at a fifth dead (§5) |
| RG compaction | the next version gets a stats key, of its live rows |
| Elimination | the stats key is erased. The rows are in the delta store, and count again at their next seal |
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

Against an `ANALYZE` that opens the files of 100 RGs, hashes
their values into a sketch in memory, and takes a floor for the
distinct count from the RG keys (`f414ac1b`), at 300 RGs:

| | 100 RGs read | Stored in each RG |
| --- | --- | --- |
| RGs that count | 100 | all |
| skewed column (dg issue 53) | half of the true count | 99% |
| a range of a clustered column (§6.1) | 0.16 to 2.2 of the true rows | 0.37 to 1.44 |
| instructions of `ANALYZE` (§6.3) | 3,184 million | 323 million |
| rows in the sample, at target 100 | 30,000 | 30 for each RG, at most 30,000 |
| equal long values (dg issue 86) | the sample's count | counted once |

**What gets worse:**

- **A table of fewer than about 1,000 RGs has a smaller sample.**
  Ten RGs give 300 rows. A range that holds 1% of them rests on 3
  rows.
- **A higher target does not make the sample larger** than the
  rows that are stored.
- **A deleted value counts until its RG is compacted** (dg issue
  57). If each RG has ten
  values in a tenth of its rows, and they are deleted, the count
  is 11 and not 1.
- **A clustered column's count has the sketch's error**, 3%
  typically, and 7% in §6.2. The floor from the RG keys is exact
  there.
- **A rare value can be lost.** Two values that share a register
  count as one: of 13 values, two do so in 7% of the cases.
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
| digres, column store | 0.37 | 1.00 | 1.44 |
| the same, 100 stored rows for each RG | 0.38 | 1.00 | 1.42 |
| the same, 100 RGs read (`f414ac1b`) | 0.16 to 0.17 | 0.91 to 0.99 | 2.18 to 2.23 |
| PostgreSQL 18.6 | 0.40 | 1.02 | 1.48 |

**30 stored rows are enough here.** A histogram has 100 parts,
each of 1% of the rows. The rate changes within a part, and more
rows do not show it.

A simulation of the same kind of ranges, 5th to 95th percentile:

| Column | RGs | 100 RGs read | 30 stored rows | A histogram of 32 parts for each CG |
| --- | --- | --- | --- | --- |
| clustered, the rate changes | 300 | 0.19 to 2.08 | 0.55 to 1.36 | 1.00 to 1.00 |
| clustered, the rate changes | 2,000 | 0.22 to 2.55 | 0.81 to 1.22 | 1.00 to 1.00 |
| clustered, a tenth of the rows late | 300 | 0.18 to 2.08 | 0.65 to 1.34 | 0.98 to 1.01 |
| random, uniform | 300 | 0.93 to 1.08 | 0.85 to 1.14 | 0.99 to 1.01 |
| random, log-normal | 300 | 0.92 to 1.08 | 0.85 to 1.16 | 0.90 to 1.06 |

### 6.2 Distinct counts from stored sketches

3,004,000 rows, 300 RGs, 12 columns, target 100:

| Column | True | 100 RGs read (`f414ac1b`) | Stored sketches |
| --- | --- | --- | --- |
| `skew`: log-uniform to 1,000,000 | 446,873 | 221,508 | 444,064 |
| `null90`: nine tenths null | 49,877 | 44,105 | 49,059 |
| `uni`: uniform | 100,001 | 99,864 | 96,633 |
| `clust`: 1,000 rows a value, ascending | 3,004 | 3,000 | 3,222 |
| `orders4`: 4 rows a value, ascending | 751,000 | 750,000 | 706,766 |
| `txt` | 500 | 500 | 500 |
| `seven` | 7 | 7 | 7 |

The error of a sketch alone, over 100 to 2,000 random sets of
each size from 100 to 1,000,000 values:

| Width | Typical (RMS) | Worst seen |
| --- | --- | --- |
| 8 | 4.8% to 6.4% | 28.9% |
| 10 | 2.3% to 3.2% | 11.0% |
| 12 | 1.1% to 3.0% | 6.5% |

### 6.3 Costs

On the table of §6.2, on the release build:

| Cost | Without | With |
| --- | --- | --- |
| a bulk load, million instructions | 172,610 | 174,653 (+1.2%) |
| `ANALYZE`, million instructions | 3,184 | 323 (-90%); 799 with 100 stored rows |
| `ANALYZE`, time | 288 to 301 ms | 39 to 44 ms |
| a stats key, before RocksDB compresses it | none | 6.5 KB of sketches and 3.0 KB of rows |
| disk, of the CGs' 148 MB | none | at most +1.9% |

A seal of the delta store was not measured. It writes an RG as a
bulk load does.

**`ANALYZE` reads every stats key**, so its cost grows with the
table. 300 RGs are 2.8 MB. 100,000 RGs, a billion rows, are about
950 MB, by the same rate. In memory, a merge of a million
sketches of 10,000 values took 1.3 s.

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

1. More stored rows. 100 are 10 KB for each RG, and make small
   tables more exact. They do not help a range (§6.1).
2. A histogram for each CG, for ranges.
3. A merged result that `ANALYZE` keeps, so that the next one
   reads only the stats keys of new RGs. It is for a table of
   about 100,000 RGs.
4. A plan that merges the stats keys with no `ANALYZE` run by the
   user. digres has no autovacuum, so statistics get old.
5. Statistics of several columns together, from the stored rows.
