# TUPLE_PLAN: a null keeps its place, and a column is read directly

Status: accepted 2026-12-30. Both stages are built, stage A with
a 2-byte header (§3.6).
[`sm2/TUPLE.md`](sm2/TUPLE.md) is the design of record.

1. **Stage A, the format and the loop.** A null column keeps its
   width in the fixed part. So a column's offset is a constant of
   the schema, in every row. One simple loop then decodes the
   first `n` columns by a map made once for each schema.
2. **Stage B, direct access.** An expression that needs few
   columns of a row reads each straight from its offset.

---

## 1. A worked example

The row `(7, 'hi', NULL, true)` of `int4, text, int8, bool`:

| | Bytes |
| --- | --- |
| Now, 13 bytes | `01 04 04` `07 00 00 00` `0a 00` `01` `07 68 69` |
| Stage A, 21 bytes | `04 80` `04` `07 00 00 00` `12 00` `00 00 00 00 00 00 00 00` `01` `07 68 69` |

The map of the schema, `tup_desc_t::off[]`, is `0, 4, 6, 14`. To
read the `bool`:

| | Its place |
| --- | --- |
| Now | 3 + 14, less 8 for the null `int8` before it = 9 |
| Stage A | 3 + 14 = 17 |

The 3 is where the fixed part starts: the flags, the count and
the null bitmap. A row with no null has the same bytes as now.

## 2. What a decode costs

The measure is the decode alone: 100,000 tuples of 100 columns,
end to end in memory, with no scan. In ns a row, the best of 40
passes, on one CPU (2026-12-30). PostgreSQL's numbers are of its
own compiled code, called in its server.

| Table | Read up to column | digres today | PostgreSQL 18.6 | Stage A | Stage B, that column alone |
| --- | --- | --- | --- | --- | --- |
| 100 `int` | 1 | 24 | 26 | 15 | 19 |
| 100 `int` | 100 | 170 | 110 | 47 | 24 |
| 100 `int`, 49 of them null | 1 | 12 | 15 | 18 | 24 |
| 100 `int`, 49 of them null | 100 | 156 | 139 | 59 | 25 |
| 90 `int` and 10 `text` | 1 | 21 | 36 | 15 | 19 |
| 90 `int` and 10 `text` | 100 | 183 | 191 | 64 | 31 |

The numbers of stage A and stage B are of a prototype, which
knows only `int` and `text`. Its stage B still reads a column by
the code of today, so it can get faster.

- **Today's loop is slow, more than the format.** For each column
  it checks the bounds, finds the type's width, and moves a
  running position. The new format with today's loop takes 155 to
  205 ns for 100 columns: no gain.
- **Stage A gives most of the gain**, with no change to the
  planner or the executor. A row with no null has constant
  offsets already. The new format gives them to a row with nulls,
  so one loop serves both.
- **Stage B decodes one column, not 100.** It is the fastest way
  to a late column: `off[k]` is the only step.
- **The first column of a table with many nulls costs more**, 18
  ns against 12: its row takes 415 bytes, not 219.

## 3. Stage A: the format and the loop

### 3.1 The rules

1. The fixed part has an entry for each of the row's `natts`
   attributes, null or not. Its length is `off[natts]`.
2. A null's entry is zeros: a fixed-width attribute's width, or a
   slot of 2 bytes. So equal rows still have equal bytes.
3. A null variable-width attribute has no varlena.
4. The null bitmap stays as it is, present only if there is a
   null. The bit says null, not the zeros.
5. The place of attribute `k` is `fixed + off[k]`, always.

### 3.2 The map and the loop

`tup_desc_t` holds the map, made once for a schema. For each
column it has:

- `off`: where its entry starts in the fixed part, as now
- `kind`: how to read the entry: a value of 1, 2, 4 or 8 bytes,
  an address of a fixed-width value, a slot of a varlena, or a
  dropped column, which reads as null

To decode the first `n` columns of a row:

1. Parse the header: the count, the null bitmap, and where the
   fixed part starts.
2. Let `m` be the smaller of `n` and `natts`. Check once that
   `fixed + off[m]` is within the tuple.
3. For each column below `m`: if its null bit is set, it is null.
   Else read it at `fixed + off[k]`, by its kind. A varlena is
   still checked, each one, as its slot can point anywhere. A run
   of 8 or more columns next to each other, all 4 bytes wide or
   all 8, has a loop of its own, with no test of the kind.
4. For each column from `m` to `n - 1`: its missing value, or
   null.

A row with no null bitmap takes a copy of the loop without the
test of the bit.

### 3.3 Decisions

| # | Question | Recommended | Why |
| --- | --- | --- | --- |
| A1 | Do a null's empty bytes count toward the TOAST threshold of 2,000 bytes? | No | 250 `int8` columns are 2,000 bytes. If they counted, each `text` of 64 bytes or more in such a table would move to TOAST, and a bulk load of it would leave file mode, also when nearly every column is null |
| A2 | Who checks that a null's entry is zeros? | `tup_check()` alone | It accepts only what the codec writes. A read goes by the null bit alone |
| A3 | What happens to data written before? | `format_version` goes from 4 to 5 | A database of the old format is refused when it opens, and not read wrongly. There is no conversion |

### 3.4 What it costs

- **A null takes its width**: 8 bytes for an `int8`, 2 for a
  `text`. In the table of §2 with 49 nulls, a row goes from 219
  to 415 bytes in the block cache. On disk, LZ4 packs the zeros.
- **A dropped column takes its width in each new row**, as a new
  row stores it as null. Its place cannot go: old rows have it.
- **A table whose fixed part alone passes 65,535 bytes takes no
  row.** It needs more than 1,000 columns of `name`. Today such a
  row fits if most of them are null.
- **Index entries and catalog entries** use the same codec, so a
  null `INCLUDE` column takes its width too.

### 3.5 The code

In `sm2/src/tuple/tuple.cc`, if no other file is named:

| Function | The change |
| --- | --- |
| `null_width()` | deleted |
| `decode_view()` | the place is `fixed + off[k]` |
| `read_each()` | the loop of §3.2 |
| `tup_desc_t` (`sm2.h`) | gets `kind` and `run_end` for each column |
| `parse()` | the fixed part's length is `off[natts]`; no loop to sum it |
| `measure()`, `tup_encode()` | a null writes zeros |
| `tup_reader_t` | loses `pos` |
| `make_ready()`, `rel_load()` (`rel.cc`) | the TOAST test takes the length without the nulls' entries (A1), unless the whole tuple is longer than `max_tup_len` |
| `format_version` (`sm3/src/catalog/catalog.h`) | 5 |

### 3.6 The header

The header is one 2-byte word: the attribute count in 13 bits,
two reserved bits, and whether there is a null bitmap. It was a flag
byte and a count of variable length, which took 2 bytes up to 127
columns and 3 past them. So no row is longer, and one load reads
the header. A tuple has at most 8,191 attributes; digres takes at
most 1,600 columns in a table.

### 3.7 What it gives

Measured with `tupdecode.sh` on 2026-12-30: ns a row to decode
the first 100 columns, and the first column. The `mixed` table has
`int4`, `int8`, `text`, `bool` and `int8` in turn, so it has no
run of one kind.

| Table | 100 columns: before | Stage A | PostgreSQL | First column: before | Stage A | PostgreSQL |
| --- | --: | --: | --: | --: | --: | --: |
| `int` | 174 | 22 | 109 | 22 | 21 to 27 | 28 |
| `null` | 155 | 72 | 139 | 12 | 25 | 14 |
| `text` | 198 | 76 | 190 | 20 | 20 | 34 |
| `mixed` | 298 | 177 | 266 | 26 | 26 | 34 |

- The first three meet the target, half of PostgreSQL's time. The
  `mixed` table does not: it takes 66%.
- The first column of the `null` table takes twice its old time,
  as its row is 415 bytes, not 219.

## 4. Stage B: direct access

### 4.1 How a column is read

The executor compiles each expression to steps. The first step
decodes the columns that the expression needs. PostgreSQL's step
(`EEOP_SCAN_FETCHSOME`) knows only the last of them, `n`, and
decodes the first `n`. For a row of sm's that needs few columns,
another step takes its place (`EEOP_SCAN_FETCHCOLS`):

1. When the expression is compiled, make the list of the columns
   that it names.
2. For each row, if the slot has decoded the first `n` already,
   do nothing.
3. Else read each listed column at `fixed + off[k]`, by its kind
   (§3.2), into its place in the slot.
4. Leave `tts_nvalid`, the count of decoded columns, as it is.

Because of the last step, a column that is not listed is never
taken for decoded. Code that wants more of the row decodes it as
in stage A. The plan, the slot and the scan do not change.

### 4.2 When it is used

- the slot holds a row of sm's, known when the expression is
  compiled
- the expression needs at most one in 8 of the columns up to the
  last that it needs

The loop of §3.2 reads a run of 8 columns for about the cost of
one, so with more columns than that the loop is as fast.

### 4.3 The code

| Where | What |
| --- | --- |
| `tuple.cc` | `tup_read_cols()`: the listed attributes of a parsed tuple |
| `pin.cc`, `sm.h` | `pin_deform_cols()`, `sm_pin_deform_cols()`: the same for a pinned row; a row group's row copies the listed datums |
| `smstore.c` | `smstore_fetch_cols()`: the same for a slot |
| `execExpr.c` | `expr_setup_walker()` collects the columns; `fetch_cols()` decides |
| `execExprInterp.c` | `EEOP_OUTER_FETCHCOLS`, `EEOP_SCAN_FETCHCOLS` |

### 4.4 What it gives

Measured on 2026-12-30 on whole queries, against stage A: user
instructions and cycles a row, 100 columns a row. `mixed` is the
table of §3.7. 200,000 of its rows take 150 MB, more than the
processor's cache; 1,000 fit in it.

| Query | Table | Instructions | Cycles |
| --- | --- | --: | --: |
| `sum(c51)` | `int`, 200,000 rows | -7% | -4% |
| `sum(c96)` | `int`, 200,000 rows | -10% | -11% |
| 5 columns, spread out | `int`, 200,000 rows | -6% | -11% |
| `sum(c21)` | `mixed`, 200,000 rows | -19% | **+12%** |
| `sum(c51)` | `mixed`, 200,000 rows | -36% | **+19%** |
| `sum(c96)` | `mixed`, 200,000 rows | -51% | -8% |
| 5 columns, spread out | `mixed`, 200,000 rows | -48% | -33% |
| 11 columns, spread out | `mixed`, 200,000 rows | -44% | -44% |
| `sum(c51)` | `mixed`, 1,000 rows | -35% | -34% |
| `sum(c96)` | `mixed`, 1,000 rows | -50% | -51% |

**One column in the middle of a `mixed` row is slower when the
table is larger than the cache.** The work is less, but the
processor counts 2.5 cache misses a row, not 0.7. In a profile
the wait is in RocksDB's step to the next row, `DBIter::Next()`,
which reads that row's header. The loop of stage A reads the row
in order, and the processor then fetches ahead. `sum(c1)` waits
in the same way in both stages.

### 4.5 Rejected: a list for each scan

The scan took its columns from the plan, once, and the slot read
only those. The planner had to stop naming every column, so each
row paid a projection. A column missed in the list read as null,
with no error. It was slower than §4.1 in almost every query.

## 5. The cases

| Case | What happens |
| --- | --- |
| `ADD COLUMN` | an old row has fewer attributes: the new column reads as its missing value, as now |
| `DROP COLUMN` | an old row keeps the bytes, and a new row has zeros; the columns after it do not move |
| a type change | rewrites the table, as now |
| update A, B, A | A's bytes are the same both times, as a null's entry is zeros |
| TOAST | a null `text` has no value to move; the test skips the nulls' bytes (A1) |
| indexes | an entry's value uses the same codec; keys do not |
| delete, abort, savepoint, 2PC, crash, GC, SSI | sm1 stores the tuple as bytes and never reads into it: no change |
| bulk load, temporary tables | the same `tup_encode()` |
| column store | a delta row is a tuple, and changes with it; a row group's files do not change |
| a trigger, `RETURNING`, a recheck after a lock | an expression that reads more columns decodes them, as `tts_nvalid` does not count the listed ones |

## 6. The steps

Each stage is a branch, and ends with every part's suite.

**Stage A**

1. **Add the benchmark**: `bench/micro/tupdecode.sh`, the measure
   of §2, with the same rows for digres and PostgreSQL. Verify:
   it gives §2's numbers for the code of today.
2. **Pin the new bytes.** Change the golden tuple in
   `test_tuple.cc` to §1's. Verify: it fails.
3. **Change the format**, and delete `null_width()`. Verify: the
   sm2 suite passes.
4. **Write the loop by the map**, for every kind of column.
   Verify: on random rows of every type, it gives what
   `tup_decode()` gives for each column, and `tupdecode.sh` meets
   §8.
5. **Keep the TOAST decision as it is** (A1). Verify: a row of
   300 null `int8` and a `text` of 100 bytes keeps the `text` in
   place, by insert and by bulk load.
6. **Raise `format_version`.** Verify: a home of the old format
   is refused.
7. **Bring the documents up to the code**: `TUPLE.md`,
   `ROWSTORE.md`, `TOAST.md`, `CATALOG.md`, `sm2.h`.

**Stage B**

8. **Read listed columns in sm**: `tup_read_cols()` and
   `sm_pin_deform_cols()`. Verify: on random rows, they give what
   `tup_deform()` gives, and `tupdecode.sh` meets §8.
9. **Read them in the executor's fetch step** (§4.1). Verify:
   `fetch_columns.sql`, and whole queries against stage A.
10. **Bring the documents up to the code**: `ROWSTORE.md` §10.4,
    `SM_API.md`, `dg/WORKNOTE.md`.

## 7. Tests by layer

| Layer | What it tests |
| --- | --- |
| mvcc | nothing: sm1 does not read a tuple |
| sm2 | the golden bytes; random rows with nulls, one column alone and all of them; `tup_check()` refuses a null entry that is not zeros; the 65,535 limit |
| `rel` | nulls with `ADD COLUMN`, `DROP COLUMN`, an update to null and back, a savepoint rollback, an `INCLUDE` column |
| dg | `wide_rows.sql`: each column alone, a filter on one column and the output of another, `UPDATE`, a savepoint rollback, an index-only scan |
| dg | `fetch_columns.sql`: the row read whole after a filter, joins, cursors, `FOR UPDATE`, `RETURNING`, and `WHERE CURRENT OF` a cursor that does not select the key |

## 8. When it is done

By `tupdecode.sh`, on the three tables of §2 (§3.7 has a fourth):

- **Stage A:** 100 columns take at most half of PostgreSQL's
  time. Today they take 96% to 155% of it.
- **Stage B:** column 100 alone takes at most a third of
  PostgreSQL's time.
- **The first column** takes no more time than today where a row
  has no null.

And in whole queries, the workloads in
`bench/rowstore/one-table/` take at most 1% more instructions.
Every part's suite passes.

## 9. Not in this plan

- **The scan.** `select sum(c1)` over 200,000 rows of 100 `int`
  takes 40 ms, against PostgreSQL's 25 ms, while the decode of
  the first column takes the same time in both. So that gap is in
  the scan, and is work of its own.
- **The bitmap at a fixed place in every row.** It would make the
  start of the fixed part a constant too. It costs a byte for
  each 8 columns in rows with no null, to save one addition.
- **A tuple with columns in order of their width.** The format
  has no padding, so it would gain nothing.
