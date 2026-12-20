# COLSKETCH_PLAN: count distinct values from sketches

Status: deferred, not built. It is the proposed fix of dg
issue 53 ([`../ISSUE.md`](../ISSUE.md)) for column store tables.
§9 says what would bring it back. The measures in §6 are of a
prototype.

`ANALYZE` of a column store table counts the distinct values of
a column from a sample of 100 row groups (RGs). The RG keys give
a floor under that count
([`COLSTORE.md`](COLSTORE.md#121-analyze) §12.1). The floor is
good for a clustered column. For a skewed column the count can be
19 times too low (§6.1). This plan stores a small sketch of each
column in each RG, and merges the sketches. It replaces the
floor.

Out of scope: row store tables, most common values, histograms,
and any use of a sketch by a scan.

---

## 1. A worked example

Table `ev(kind text)` has two RGs of 10,000 rows:

| RG | Values of `kind` | Distinct |
| --- | --- | --- |
| 1 | `click`, `view` | 2 |
| 2 | `buy`, `click`, `view` | 3 |

The table has 3 distinct values. The counts alone cannot say so:
2 + 3 is 5. A sketch can. It is an array of registers, all 0 at
first. To add a value:

1. Hash the value's key bytes.
2. Take the first bits of the hash as the index of a register.
3. Count the zeros that start the rest of the hash, plus 1. Keep
   the count in the register if it is higher than what is there.

With 8 registers, the sketches could be:

```
RG 1     { 0, 0, 3, 0, 0, 1, 0, 0 }     click at 2, view at 5
RG 2     { 0, 0, 3, 0, 0, 1, 0, 2 }     and buy at 7
merged   { 0, 0, 3, 0, 0, 1, 0, 2 }     the higher of each
```

**A value in both RGs raises the same register to the same
count.** So the merged sketch is the sketch of the whole table,
and a shared value counts once. The estimate comes from the
registers: here 3 of 8 are in use, which gives 3.8. With 1,024
registers it gives 3.

---

## 2. Terms

| Term | Meaning |
| --- | --- |
| RG, CG | row group, column group ([`COLSTORE.md`](COLSTORE.md#2-terms) §2) |
| sketch | the registers of a HyperLogLog, as `ty_hll.h` has them |
| width | the bits of a hash that pick the register; 10 gives 1,024 registers |
| sketch key | the versioned key that holds the sketches of one version of an RG |
| sample | the rows `ANALYZE` reads, 300 for each unit of the statistics target |

---

## 3. The design

### 3.1 Where a sketch is made

`ty_chunk_build` makes it, beside the CG's filter. It already has
the set of distinct keys. For a bloom filter it also has their
hashes, so those columns need no more hashing.

- **A sketch has 1,024 registers** (width 10), and takes the high
  32 bits of `ty_chunk_key_hash`.
- **It is stored in the smaller of two forms**: 2 bytes for each
  register in use, or 5 bits for every register. The most is 641
  bytes. A column with 10 values in the RG takes 21 bytes.
- **An annexed value has its hash already**, of its whole key
  ([`COLANNEX_PLAN.md`](COLANNEX_PLAN.md) §6). It is the same
  hash as of an equal value in place.

### 3.2 Where it is stored

One key for each version of an RG, in the table's store:

| Relid | Key | Value |
| --- | --- | --- |
| `0x0006` | `0x00 ‖ 0x0006 ‖ be64(rg_id) ‖ ver ‖ ~wts ‖ ~seq` | for each CG but the `_id` CG's: `be16(attnum)`, `be16(length)`, the sketch |

- **`rg_build_flush` puts it**, with the filter keys. So the
  seal, a bulk load, RG compaction and `rewrite_table` all write
  it.
- **`rg_job_t::end` erases it**, with the filter keys.
- **No scan reads it.** In the RG key it would make every scan of
  the table read and decode it.

### 3.3 What ANALYZE does

`sample_columnar` does this in place of `rg_distinct_of`, which
makes the floor:

1. For each RG with a live row, read its sketch key. Merge each
   CG's sketch into the registers of its column: one pass.
2. Add the values of the delta store's rows, which it reads whole
   already.
3. Estimate each column's distinct values from its registers.

The memory is 1 KB for each column.

### 3.4 How the estimate is used

The sample still gives the most common values, the histogram and
the null fraction. The distinct count is the first of these that
holds:

1. The sample is the whole table: its exact count.
2. No value repeats in the sample: the column is unique (`-1`).
3. Every value in the sample repeats, and the sketch is no more
   than a tenth above the sample's count: the sample's count. It
   is exact for a column of few values, and it keeps the list of
   common values complete.
4. Otherwise the sketch's, at least the sample's distinct values
   and at most the rows that are not null.

---

## 4. Each case

| Case | What happens |
| --- | --- |
| A deleted row | its value stays in the sketch until RG compaction, at a fifth dead. The floor of today has the same error |
| RG compaction, elimination | the next version's sketch is of its live rows. Eliminated rows are counted from the delta store |
| NaN, the infinities | each is a key like any other, and counts once |
| Nulls | not added |
| `ADD COLUMN` with a default | an RG with no CG of the column adds the default once |
| `DROP COLUMN` | its sketch is passed over |
| `ALTER TYPE`, `CLUSTER` | the rewrite makes new RGs, and their sketches |
| A collation's new version | keys of two versions do not merge. If an RG's `key_version` is not today's, the column uses the sample alone |
| A delta value in TOAST | passed over: reading it costs more than it gives. The error is at most the delta store's rows |
| Abort, a savepoint's rollback | the sketch key is a versioned write of the transaction, and goes with it |
| A crash, `PREPARE` | as the filter keys |
| An old snapshot, an open cursor | reads the sketch keys of the versions it sees, as the RG keys |
| Two writers | no conflict: a key is put once, under a new `(rg_id, ver)` |
| `TRUNCATE`, `DROP TABLE` | the store goes whole |
| A temporary table | the same keys, in its temporary store |
| Indexes, `SERIALIZABLE` | a column store table has neither |

---

## 5. What it changes

| Column | Today | With sketches |
| --- | --- | --- |
| skewed (dg issue 53) | 19 times too low | 7% low |
| clustered, every RG overlaps the next (`late30`) | 17% to 23% low | within 1% |
| nine tenths null | 5% to 21% low | within 1% |
| clustered, RGs apart or few of them overlapping | within 0.4% | within 4% |

dg issue 53 is also true of a row store table, which this plan
does not change.

---

## 6. Measured

The prototype has §3, without the erase and the cases of `ADD
COLUMN`, TOAST and collations. The sketches are measured on
`2d1806e0`, and their costs are against the same binary with
sketches off. "Today" in §6.1 is `f241c2e7`, on the same data.
Its `ANALYZE` takes the same instructions, within 0.1%. The
prototype ran on the development machine (12 ARM cores,
WSL2), built `-O3 -DNDEBUG`, on one pinned core, with nothing
beside it. Each width ran twice, in turn. Instructions are those
of the calling thread in user space. They repeat to 0.01% for a
load, and to 0.7% for a seal. Times vary by up to 30%, so the
costs below are instructions.

The table has 3,004,000 rows in 300 RGs and a delta store of
4,000 rows, with 12 columns of generated values.

### 6.1 Accuracy

The distinct count that `ANALYZE` records at target 100. Today's
depends on the sample: the range is of 5 samples. A sketch gives
the same count each time.

| Column | True | Today | Width 8 | Width 10 | Width 12 |
| --- | --- | --- | --- | --- | --- |
| `nan_inf`: NaN and the infinities in each RG | 304 | 303 | 279 | 309 | 309 |
| `overlap5`: 1 RG in 20 of the same 100 values | 386 | 385 | 394 | 372 | 374 |
| `late30`: grows, 30 values of disorder | 3,034 | 2,347 to 2,529 | 3,129 | 3,049 | 3,013 |
| `skewed`: log-uniform to 1,000,000 | 446,713 | 23,229 to 23,873 | 409,638 | 416,576 | 435,743 |
| `null90`: nine tenths null | 49,887 | 39,624 to 47,222 | 49,304 | 49,989 | 49,652 |
| `uniform100k` | 100,000 | 94,344 to 99,100 | 90,990 | 95,868 | 97,934 |
| `clustered`: dg issue 37 | 3,004 | 3,000 | 3,129 | 3,024 | 2,982 |
| `orders4`: 4 rows a value, ascending | 751,000 | 750,000 | 726,684 | 735,191 | 752,877 |

The other four columns, two unique, one of 2,000 values and one
of 7, are exact in every case.

**A well clustered column gets a little worse.** Today's floor is
within 0.4% for `nan_inf`, `overlap5`, `clustered` and `orders4`.
Width 10 is within 3.7%.

The error of a sketch alone, over 100 to 2,000 random sets of
each size from 100 to 1,000,000 values:

| Width | Typical (RMS) | Worst seen |
| --- | --- | --- |
| 8 | 4.8% to 6.4% | 28.9% |
| 10 | 2.3% to 3.2% | 11.0% |
| 12 | 1.1% to 3.0% | 6.5% |

Below 100 values a sketch can be off by one or two. §3.4 takes
the sample's count there.

### 6.2 Disk

The bytes of the RGs, before RocksDB's compression of the keys:

| Part | MB | Of the total with no sketch |
| --- | --- | --- |
| CG files | 75.9 | 79.6% |
| filter keys | 19.2 | 20.1% |
| RG keys | 0.3 | 0.3% |
| sketch keys, width 8 | 0.4 | +0.4% |
| **sketch keys, width 10** | **1.4** | **+1.5%** |
| sketch keys, width 12 | 5.5 | +5.7% |

At width 10 a column of an RG takes 389 bytes on average here,
and 645 at most. Beside it, the bloom filter of 10,000 distinct
values takes 12.5 KB.

### 6.3 Time

| Work | No sketch | Width 8 | Width 10 | Width 12 |
| --- | --- | --- | --- | --- |
| a bulk load, million instructions | 110,980 | +0.3% | **+0.3%** | +0.6% |
| a seal of one RG, million instructions | 1,469 to 1,475 | 1,471 to 1,481 | **1,469 to 1,474** | 1,473 to 1,476 |
| `ANALYZE`, million instructions | 5,149 | +0.5% | **+1.0%** | +2.8% |

The cost to a seal is less than its variation from run to run.

### 6.4 A wide table

1,000 columns and 1,000 RGs, in memory: the pass over the
metadata alone.

| Pass | Time | Sketches read |
| --- | --- | --- |
| today's floor, `rg_distinct_of` | 0.15 s | none |
| merge at width 10, 10 values in each CG | 0.014 s | 21 MB |
| merge at width 10, 10,000 values in each CG | 1.3 s | 641 MB |
| merge at width 8, 10,000 values in each CG | 0.26 s | 161 MB |

**This is the plan's largest cost.** `ANALYZE` of such a table
reads up to 641 MB of sketches from the store. The bloom filters
of the same table are 12.5 GB.

---

## 7. Rejected

- **Merge the filter keys of today.** A filter is an exact set
  while its keys total 4 KB, and a bloom filter past that. Bloom
  filters of different sizes do not merge, so a column with many
  values in an RG gains nothing. `ANALYZE` would read 19.2 MB
  here, where the sketches are 1.4 MB.
- **Sketches in the RG key.** Every scan reads the RG keys. At
  about 50 bytes for each column today, they would grow up to 14
  times.
- **Sketches in the CG files.** `ANALYZE` would open every file
  of the table.
- **One sketch for each column of the table, updated by a seal.**
  Every seal and load would write the same key and conflict. A
  deleted row could never leave it.
- **Read every row at `ANALYZE`, as DuckDB does.** It needs no
  stored sketch, but it reads every CG of the table. Today
  `ANALYZE` reads those of at most 100 RGs.

## 8. Not in this design

- The floor of today, kept under the sketch's count. It never
  counts a live value twice, so it could stay, and it corrects a
  sketch that is too low. It does nothing for one that is too
  high.
- A merge with vector instructions, or a sketch key read for
  only some columns.
- Sketches for a row store table. It has no RG to keep them in.

---

## 9. To decide

1. **When to build it.** Deferred. The floor of today is good for
   clustered columns, so the gain is a skewed column, and up to
   23% for two other shapes. The cost is 1.5% of disk and one
   more key for each RG version. Build it if a workload gets a
   bad plan from a skewed column of a column store table.
2. **The width.** Recommended: 10. Width 8 is a third of the disk
   but twice the error. Width 12 is four times the disk for half
   the error.

## 10. Steps

1. **The sketch in ty.** `ty_hll.h` gets a pack and a merge of
   packed registers, and `ty_chunk_build` makes the sketch.
   Tests, in `ty/test`: a merge of two sketches equals the sketch
   of both sets, in both forms; a damaged sketch is refused.
2. **The sketch key in sm3.** Written by `rg_build_flush`, erased
   by `rg_job_t::end`. Tests, in `test_colstore.cc`: the key
   after a seal, a load, a compaction, an elimination, an abort
   and a savepoint's rollback.
3. **`ANALYZE` merges them.** `rg_distinct_of` goes. Tests, in
   `test_colstore.cc`: a skewed column, one of overlapping RGs,
   a column added with a default and one dropped, and the delta
   store's values. The tests of dg issues 37, 49 and 50 stay,
   with bounds that allow the sketch's error. In `sm/rel/test`:
   the skewed column, by `(analyze)` and `(stats)`.
4. **digres.** `dg/test/estimate_drift.sh` gets a skewed column.
   Its check for dg issue 37 stays: its bounds allow the sketch's
   error.
5. **Documents.** `COLSTORE.md` §4.3, §4.4 and §12.1 get the
   design, and dg issue 53 in `ISSUE.md` gets its status.

`sm1/mvcc` gets no scenario: sm1 knows no RG and no statistics.
