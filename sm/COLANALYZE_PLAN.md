# COLANALYZE_PLAN: hash the values ANALYZE reads

Status: proposed, not built. It is a fix of dg issue 53
([`../ISSUE.md`](../ISSUE.md)) for column store tables, and it
makes `ANALYZE` of them cost less. The measures in §6 are of a
prototype.

`ANALYZE` of a column store table reads up to 100 row groups
(RGs) whole, every column of each. It keeps 30,000 of their rows
for its estimates, and drops the rest of what it decoded
([`COLSTORE.md`](COLSTORE.md#121-analyze) §12.1). The distinct
count of a skewed column then comes from 30,000 rows, and it can
be 41 times too low (§6.1). This plan does two things:

1. **Draw the rows first.** Decode a row into a tuple only if the
   sample keeps it.
2. **Hash every value of the RGs read.** Put the hashes in a
   sketch for each column, in memory, and give its count to the
   estimator.

The first pays for the second: `ANALYZE` takes 55% fewer
instructions than today. Nothing is stored. No disk is used.

Out of scope: row store tables, most common values, histograms,
and the floor from the RG keys (`rg_distinct_of`), which stays as
it is.

---

## 1. A worked example

Table `ev(user_id int8)` has 3,000 RGs of 10,000 rows. Its
values are skewed: a few users have many rows, and most have one
or two. It has 969,962 distinct values.

| | Rows looked at for the count | Distinct count recorded |
| --- | --- | --- |
| today | 30,000 | 23,525 to 24,062 |
| this plan | 1,000,000, every row of 100 RGs | 220,592 to 224,225 |

The 100 RGs that `ANALYZE` reads hold 220,000 of the values. A
sketch counts all of them. Today the sample keeps 30,000 of the
1,000,000 rows, and the estimator sees 23,000 values.

A table of 100 RGs or fewer is read whole. Its count is then
within 2% of the true count: 187,873 for 191,656, in 80 RGs.

---

## 2. Terms

| Term | Meaning |
| --- | --- |
| RG, CG | row group, column group ([`COLSTORE.md`](COLSTORE.md#2-terms) §2) |
| sketch | the registers of a HyperLogLog (HLL), as `ty_hll.h` has them: an estimate of the distinct hashes added, in a fixed space |
| width | the bits of a hash that pick the register; 12 gives 4,096 registers |
| sample | the rows `ANALYZE` keeps, 300 for each unit of the statistics target |
| the floor | the distinct count from the RG keys of every RG (`rg_distinct_of`) |
| raw-equal type | a type whose equal values have equal bytes: `bool`, `int2`, `int4`, `int8`, `date`, `time`, `timestamp`, `timestamptz`, `uuid`, and `text`, `varchar` and `bytea` with no collation |

---

## 3. The design

### 3.1 Draw the rows first

`sample_columnar` reads each RG it picks, and keeps a share of
its rows: `want_rg × live / pick_live`. Today every live row is
decoded into a tuple, and the reservoir keeps the share.

1. Draw the share of the RG's live rows by Floyd's algorithm, by
   their place among the live rows.
2. Mark the rows drawn in a byte map, and pass it to
   `rg_read_next` as `keep`. A row not drawn is not decoded.
3. Count the RG's rows read as its live rows, as today.
4. Take the average row width from the rows drawn, scaled to the
   live rows.

The rows kept have the same distribution as today: a uniform
draw, without repeats, in each RG. The delta store is read and
kept as today.

### 3.2 Hash the values

After `rg_read_open`, and before the rows are drawn, add each
column's values to the column's sketch:

1. Take the CG's arrays (`cg_vec`).
2. A dictionary CG: hash each entry of the dictionary. If the RG
   has a dead row, hash only the entries that a live row has.
3. A flat CG: hash the value of each live row that is not null.
4. A raw-equal type: hash the value's bytes. A fixed type of up
   to 8 bytes is one load and a mix.
5. Any other type: encode the value's key
   (`type_t::key_encode`), and hash the key. The key folds the
   values that the type calls equal: `-0` and `0`, the NaNs,
   `1.0` and `1.00`, and strings that a collation calls equal.
6. Raise the register of each hash.

The delta store's rows are hashed as they are read, by the same
rules. A column that an RG has no CG of, because it was added
since, adds its missing value once. Nulls add nothing.

The hash is not stored, so it is free to change. The prototype
uses one multiply-and-xor step for each 8 bytes, and the
finalizer of splitmix64.

### 3.3 How the count is used

`compute_scalar_stats` gets the sketch's count beside the floor,
and the estimator's rules stay. A count that is known to be at
most the true one is the floor from the RG keys, or the sample's
count if every value in the sample repeats or every RG and the
delta store were read. Then:

1. **The sketch is within three standard errors of a known
   count**:
   that count if every RG was read; if not, the sketch adds
   nothing. It keeps a count exact where the sample or the RG
   keys know it: a column of few values, with its whole list of
   common values, and a clustered column. The error is linear
   counting's for a small count, 0.15 at 12 values, and
   HyperLogLog's, 1.6%, for a large one: a sketch past it saw
   other values.
2. **Every RG and the delta store were read**: the sketch's count
   is the count, at least the sample's distinct values and at
   most the rows that are not null. The sketch saw every value. A
   sample that saw no repeat stays unique if the sketch counts
   nine tenths of the rows that are not null or more: a sample
   without repeats is not enough to call a column unique when the
   sketch has read every value (dg issue 68).
3. **Otherwise**: the sketch's count is a floor under the
   estimator's, as the floor from the RG keys is. The higher of
   the two floors applies.

**The sketch's count is not scaled up past the RGs read.** Rule 3
can give a count that is too low. It gives one too high only by
the error of the sketch: 2.2% at most in §6.1. §7 says why.

### 3.4 The memory

One sketch for each column: 4 KB at width 12. A table of 1,000
columns needs 4 MB while `ANALYZE` runs. The prototype keeps a
byte for each register, as `ty_hll_t` does.

---

## 4. Each case

| Case | What happens |
| --- | --- |
| A deleted row | not hashed. A dictionary's entry is hashed only if a live row has it |
| NaN, the infinities, `-0` | `float4` and `float8` are not raw-equal: their key folds the NaNs, and `-0` with `0`. Each counts once |
| `numeric`, `interval`, `timetz` | not raw-equal: hashed by key |
| A collation, deterministic or not | hashed by key: strings it calls equal count once |
| A collation's new version | no issue: the keys are made at `ANALYZE` from the values, and none is stored |
| A value over 1 KB, in line | hashed. The estimator counts the column's too-wide values as distinct, and then takes no count from the sketch, as today it takes none from the sample |
| An annexed value, a TOAST value in the delta store | the column has no sketch, and keeps the sample's count: each copy has a pointer of its own, and reading the value costs more than it gives |
| `ADD COLUMN` with a default | an RG with no CG of the column adds the missing value once |
| `DROP COLUMN` | passed over, as today |
| `ALTER TYPE`, `CLUSTER`, RG compaction | new RGs, read as any other |
| Abort, a savepoint's rollback, a crash, `PREPARE` | nothing is stored but the statistics, as today |
| An old snapshot, an open cursor | `ANALYZE` reads the RGs and the delta rows that its snapshot sees, as today |
| Two `ANALYZE`s, writers | the sketches are of one `ANALYZE`, in its memory: nothing is shared |
| `TRUNCATE`, `DROP TABLE` | nothing to do |
| A temporary table | the same |
| Indexes, `SERIALIZABLE` | a column store table has neither |
| A row store table | not changed |
| The floor from the RG keys | not changed. dg issue 64 is a fault of it, and this plan neither fixes it nor depends on it |

---

## 5. What it changes

At target 100, over 5 samples, as a share of the true count.
"Few RGs" is a table of 80, read whole; the others are of 300 to
3,000 RGs.

| Column | Today | With this plan |
| --- | --- | --- |
| skewed (dg issue 53), 80 RGs | 12% | 98% |
| skewed, 300 to 3,000 RGs | 2.4% to 5.3% | 23% to 51% |
| nine tenths null, 80 RGs | 74% to 83% | 99.9% |
| uniform, 100,000 values | 89.4% to 101.6% | 99.9% to 102.2% |
| any other column measured | as today | as today, within 0.1% |

The count of a skewed column is still low past 100 RGs. It is a
tenth of what it was, or less.

---

## 6. Measured

The prototype has §3, but for the case of `ADD COLUMN`. It is on
`be1cc966`, with sm3's `sample_columnar` and
`compute_scalar_stats` changed. Its costs are against the same
binary with the plan off. It ran on the development machine (12
ARM cores, WSL2), built `-O3 -DNDEBUG`, on one pinned core, with
nothing beside it. Instructions are those of the calling thread
in user space. They repeat to 0.1%. Times vary by up to 30%, so
the costs below are instructions.

The tables have 80, 300, 1,000 and 3,000 RGs of 10,000 rows, and
a delta store of 4,000 rows, with 12 columns of generated values:

| Column | Values |
| --- | --- |
| `unique_asc` | the `_id` |
| `clustered` | `_id / 1000` (dg issue 37) |
| `nan_inf` | `float8`: NaN, the infinities, and one value for each RG |
| `overlap5` | 1 RG in 20 of the same 100 values, the others one value each |
| `late30` | `_id / 1000`, plus 0 to 30 at random |
| `uniform100k` | 0 to 99,999, at random |
| `text2000` | 2,000 strings, at random |
| `text_unique` | a random 63-bit number, as text |
| `skewed` | `exp(ln(1e6) × random())`, as an integer |
| `low7` | 7 strings |
| `orders4` | `_id / 4` |
| `null90` | 0 to 49,999 at random, nine tenths null |

### 6.1 Accuracy

The distinct count that `ANALYZE` records at target 100, over 5
samples. With the plan, the sketch has width 12. A table of 80
RGs is read whole, by rule 2 of §3.3; a larger one has rule 3.

| Column | RGs | True | Today | This plan |
| --- | --- | --- | --- | --- |
| `skewed` | 80 | 191,656 | 23,175 to 23,573 | 187,873 |
| `skewed` | 300 | 446,713 | 23,229 to 23,873 | 220,481 to 226,184 |
| `skewed` | 1,000 | 774,218 | 23,674 to 24,240 | 218,720 to 228,879 |
| `skewed` | 3,000 | 969,962 | 23,525 to 24,062 | 220,592 to 224,225 |
| `uniform100k` | 300 | 100,000 | 94,344 to 99,100 | 99,890 |
| `uniform100k` | 3,000 | 100,000 | 97,842 to 100,141 | 99,890 to 101,813 |
| `null90` | 80 | 40,005 | 29,453 to 33,187 | 39,985 |
| `null90` | 300 | 49,887 | 39,624 to 47,222 | 43,369 to 45,334 |
| `null90` | 3,000 | 50,000 | 48,264 to 51,502 | 44,767 to 55,012 |
| `late30` | 3,000 | 30,034 | 3,614 to 3,748 | 3,724 to 3,920 |

The other columns are within 0.1% of today's count at every size:
`unique_asc`, `clustered`, `nan_inf`, `overlap5`, `text2000`,
`text_unique`, `low7` and `orders4`. The floor from the RG keys
counts the clustered ones. `null90` and `late30` stay as low as
today past 100 RGs. Rule 3 can only raise a count.

After one delete in each RG, the counts are within a few percent
of these, and `uniform100k` comes to 102.2% at 3,000 RGs. Today's
`clustered` count is 10% low then, and `nan_inf` is 3.4% to 34%
of its true count, with this plan too: the floor from the RG keys
leaves out an RG with a dead row and NaN or an infinity.

### 6.2 Time

Million instructions of `ANALYZE`, the mean of 5 samples, and
the median time:

| Table | Today | Rows drawn first | **This plan** |
| --- | --- | --- | --- |
| 80 RGs | 4,261, 398 ms | 1,624, 191 ms | **1,929 (-55%), 219 ms** |
| 300 RGs | 5,152, 459 ms | 1,839, 246 ms | **2,212 (-57%), 268 ms** |
| 1,000 RGs | 5,209, 475 ms | 1,890, 227 ms | **2,263 (-57%), 253 ms** |
| 1,000 RGs, a delete in each | 5,216, 478 ms | | **2,728 (-48%), 261 ms** |

The bytes read do not change: the same CGs of the same RGs.

**What the hashing costs, by how.** At 300 RGs, added to today's
5,152 million instructions, when every row is decoded:

| How | Added |
| --- | --- |
| the key of each row's value | +73% |
| the key of each dictionary entry, and of each flat row | +50% |
| **raw bytes where the type allows, the key elsewhere, dictionary entries** | **+7%** |

**The width.** At 300 RGs: 2,203 million instructions at width
10, 2,212 at 12, and 2,245 at 14. The error of a sketch alone,
measured for [`COLSKETCH_PLAN.md`](COLSKETCH_PLAN.md#61-accuracy)
§6.1, is 2.3% to 3.2% (RMS) at width 10, with 11.0% the worst
seen, and 1.1% to 3.0% at width 12, with 6.5% the worst.

---

## 7. Rejected

- **Scale the count up past the RGs read.** The prototype split
  the RGs read into halves, or quarters, and took the growth of
  the count from one to the next as a power of the rows. A
  skewed column then came to 104% to 147% of its true count at
  1,000 RGs. But a column whose values stop growing was counted
  too high: `late30` up to 3.8 times, `overlap5` up to 1.9 times,
  and `null90` 1.3 to 1.5 times, at 1,000 to 3,000 RGs. A cap at
  an integer column's range from the RG keys fixed `late30` and
  `null90`, and no other type. A count that is too high is no
  safer for the planner than one too low. Rule 3 never makes a
  count worse than today's.
- **Hash every value at each row.** The key of each row's value
  added 73% to today's cost. Hashing raw bytes and dictionary
  entries added 7%.
- **A sketch for each column in each RG, stored at the seal**
  ([`COLSKETCH_PLAN.md`](COLSKETCH_PLAN.md)). It counts the
  values of every RG, and gives 93% for `skewed` at 300 RGs. It
  costs 1.5% more disk, a key for each RG version, and work at
  each seal and load. This plan stores nothing. The two do not
  conflict: if that plan is built, its merged sketch replaces
  this plan's hashing, and §3.1 stays.
- **Read every RG, as DuckDB's `ANALYZE` does.** The cost of
  `ANALYZE` would grow with the table, without a limit.

## 8. Not in this design

- A row store table. Its sample reads runs of rows, and keeps
  each row it reads: there is nothing more to hash.
- The floor from the RG keys after a delete, for a column with
  NaN or an infinity (§6.1). It is a fault of `rg_distinct_of`,
  to record as an issue of its own.

---

## 9. To decide

1. **Whether to build it.** Recommended: yes. Every count it
   changes comes closer to the true count, a skewed column's by
   ten times or more, and `ANALYZE` costs half as much.
2. **The width.** Recommended: 12. It costs 4 KB a column, in
   memory, and 0.4% more instructions than width 10, for about
   half the error.

## 10. Steps

1. **Draw the rows first** (§3.1). Tests, in
   `sm3/test/test_colstore.cc`: the rows kept from each RG are
   its share, uniform over its live rows, with none dead; the row
   count and the average width are as before.
2. **The sketch** (§3.2, §3.3). Tests, in
   `sm3/test/test_colstore.cc`: a skewed column of more than
   100 RGs and of fewer; a dictionary CG with dead rows; `-0` and
   `0`, and two NaNs, count once; strings that a
   non-deterministic collation calls equal count once; a column
   added with a default; a column of few values keeps its list of
   common values; a column of two rows a value, every RG read,
   whose sample sees no repeat (dg issue 68). In `rel/test`: the
   skewed column, by `(analyze)` and `(stats)`.
3. **digres.** `../dg/test/estimate_drift.sh` gets a skewed
   column.
4. **Documents.** [`COLSTORE.md`](COLSTORE.md#121-analyze) §12.1
   gets the design. dg issue 53 in `../ISSUE.md` gets its
   status: a column store table of 100 RGs or fewer is fixed, a
   larger one is better, and a row store table is not changed.

`sm1/mvcc` gets no scenario: sm1 knows no RG and no statistics.
