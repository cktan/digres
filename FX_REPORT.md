# FX_REPORT: review of `fx/`

This is a review of the columnar executor at `aa62cf48`. It
covers the bugs found, the API, and the unit tests that are
missing. No code was changed, and the bugs are filed in
`ISSUE.md`, by the numbers in §2. The smaller faults of §3.4 are
issue 1.96.

## 1. Scope and method

- **Read:** all of `fx/include` and `fx/src`, `FX_DESIGN.md`,
  `JOIN_PLAN.md`, `SPILL_PLAN.md`, `FX_PLAN.md`, the names of the
  67 test cases, and the parts of digres's `fx_scan.c` that open
  a plan.
- **Run:** fx's unit suite, built with `gcov` in a copy of the
  tree. It passed. Two small programs against the optimized
  library, and digres in its debug build, gave the results in §3
  and §4.
- **Reproduced** and **measured** mean that a program showed it.
  **Read** means that nothing was run.
- `ISSUE.md` records 1.15, 1.16, 1.18 to 1.20, 1.30, 1.68, 1.69,
  1.78, 2.11, 2.12, 2.18 and several dg issues for fx. They are
  not repeated.

## 2. Summary

| # | Finding | Severity | State | Reached from digres | Issue |
|---|---|---|---|---|---|
| 3.1 | A source that fails with no message gets the message of an older error | Low | reproduced | no: digres's source sets one | 1.96 |
| 3.2 | A semi or anti join keeps every copy of a hot key, past the limit: 1,006 MB for a limit of 4 MB | Medium | reproduced | not yet: digres uses inner joins | 2.29 |
| 3.3 | `sum()` and others over a decimal constant fail on a columnar table, with a key, a filter or a second aggregate | High | reproduced in SQL | yes | 1.89 |
| 4.1 | A join whose build side is empty still reads the whole probe side | Medium | reproduced in SQL | yes | 2.27 |
| 4.2 | A filter copies every column of every batch, also where no row passes | Medium | measured: 4 times the filter's own cost | yes, under a join | 2.28 |

No wrong result was found, but a valid query fails. The group
table, the spill and the join agree with their documents, and the
join has a random test against a plain loop.

## 3. Bugs

### 3.1 A stale error message

**Low. Reproduced.**

- **Where:** `pull_batch()` (`src/fx_exec.cc`) and `pull()`
  (`src/fx_join.cc`). If the source returns -1, they set "the
  source failed" only if `fx_errnum()` is `FX_OK`.
- Nothing sets the thread's error back to `FX_OK`. So this works
  for the first error of a thread only.
- The case: one plan is refused with "a plan has no column".
  Later, on the same thread, the source of a good plan returns -1
  and sets nothing. The caller reads `FX_ERR_INVALID: a plan has
  no column`.
- **Fix:** clear the error before the call of the source's
  `next`. It is one store for each batch.

### 3.2 A semi or anti join keeps every copy of a hot key

**Medium. Reproduced with a program.**

- **Where:** `build_all()` and `open_next_child()`
  (`src/fx_join.cc`). A partition with one key does not split, so
  its join keeps its rows in memory past the limit.
  `JOIN_PLAN.md` §8 records this.
- An inner join must have all the rows. A semi or an anti join
  needs one row for each key.
- The case: 20 million build rows of one key, a semi join, a
  limit of 4 MB. The memory grew by 1,006 MB.
- `x IN (SELECT y ...)` over a column with one frequent value is
  such a case, once digres gives semi joins to fx.
- **Fix:** in a semi or an anti join, do not keep a build row
  whose key is in the table already. The smallest change is in
  the join of the hot key alone: keep its first row, and pass
  over the rest. It has one key by definition, but compare the
  key, as two keys can share a partition.

### 3.3 An aggregate of a decimal constant fails

**High. Reproduced in SQL.** A valid query fails on a columnar
table, and works on a row table.

```sql
CREATE TABLE k (a int, g int) WITH (storage = columnar);
INSERT INTO k SELECT i, i % 3 FROM generate_series(1, 2000) i;
SELECT g, sum(1.5) FROM k GROUP BY g;
SELECT sum(1.5), sum(a) FROM k;
-- ERROR:  fx plan: 1:16: a calc reads no column
```

- `sum`, `min`, `max`, `avg` and `count` fail, over a constant
  such as `1.5` or `2 * 1.5`, if the query also has a key, a
  filter or another aggregate that reads a column. `sum(1.5)`
  alone, `sum(2)`, `sum(2::float8)`, and an aggregate with a
  `FILTER` work.
- **Where:** `resolve()` in digres's `fx_scan.c:2190` gives any
  decimal expression to `use_calc()`, a constant too.
  `read_calc()` (`src/fx_text.cc:309`) refuses a calc that reads
  no column. digres has chosen the plan by then, so the query
  fails.
- The two parts disagree about what a calc is. No wrong result
  comes of it.
- **Fix:** in `resolve()`, return false if the expression is a
  constant (`xe_t` has `is_const`). The query then takes the row
  store's aggregate, as a `float8` constant's does. To let fx run
  it is more work, and such a query is rare.
- A better rule for later: digres checks the text with
  `fx_plan_check()` when it plans, and drops the path if fx
  refuses it. A disagreement then costs speed, not the query.
- **Tests:** the queries above in `dg/test/`, in both kinds of
  table, and `(calc c (splat.d64 15))` in fx's unit tests.

### 3.4 Smaller faults

All are read, and Low.

| Where | Fault |
|---|---|
| `find_or_create()` (`src/fx_group.cc`) | "the group table lost an entry" can never happen. The count of the first places is there so that the compiler keeps the loop that loads them. `__builtin_prefetch`, as the join uses, says what is meant and needs no check |
| `find_or_create()` | The two checks of an endless probe give `FX_ERR_INVALID`, "a plan or an argument that is not valid". They are faults of fx |
| `fx_plan_check()` (`src/fx_plan.cc`) | It accepts `memory_limit = 0` with keys, and the plan fails at its first batch. A join refuses it at `fx_join_open()` |
| `squeeze_type()` (`src/fx_exec.cc`) | It writes a `d128` through `ty_int128_t` in a plain byte vector. The file's own allocator exists as "a byte vector's block has no promise" of 16 bytes. The library's allocator gives 16 today |
| `open_next_child()` (`src/fx_join.cc:898`) | The case of probe rows with no build rows can never happen: a partition is spilled only with a build row for its file. The three lines can go |
| `fx_open()`, `fx_next()` | `catch (...)` reports every exception as "out of memory" |
| `memory_limit` | It does not count the buffers of the files (1 MB a side, documented), nor the 10,000 rows of buffers for each result column and level |

## 4. Performance

### 4.1 An empty build side still costs a scan of the probe side

**Medium. Reproduced in SQL, in the debug build.**

| `count(*)` of a join: 2,000,000 rows and an empty table | Time | Reads |
|---|---|---|
| Column store, by fx | 56 ms | 2,000 batches, the whole table |
| Row store, by PostgreSQL's hash join | 0.13 ms | nothing: "never executed" |

- The same happens if the build table has rows and none passes
  its qual.
- The time grows with the probe table. For a table of 1 TB it is
  a scan of 1 TB, for a result that is known to be empty.
- **Where:** `join_next()`, the `PROBE` phase. It asks for the
  first batch whatever the build side has.
- **Fix:** after the build, if no build row was kept, in memory
  or in a file, end an inner, a right and a semi join at once. A
  left, a full and an anti join must read the probe side, but
  need not hash its rows.

### 4.2 A filter with columns copies all rows

**Medium. Measured.** 50 million rows of ten `int8` columns, one
filter, in batches of 10,000:

| Rows that pass, of 10,000 | Filter and ten columns out | Filter and `count(*)` |
|---|---|---|
| 0 | 0.206 s | 0.052 s |
| 1 | 0.189 s | 0.054 s |
| 100 | 0.217 s | 0.055 s |
| 5,000 | 0.191 s | 0.061 s |
| 10,000 | 0.187 s | 0.063 s |

- **Where:** `gather_rows()`. For each column it copies the
  values, the flags and the marks of the batch, and then squeezes
  them. The cost is the same for 0 rows and for 10,000.
- digres runs such a plan on each side of a join that has a qual.
- **Fix:**
  1. If no row is live after the filter, go to the next batch.
     This is one count.
  2. If few rows are live, make the list of the live rows once,
     and gather each column by it, as `aggregate_groups()` does.
  3. If every row is live, give the source's own vectors, with no
     copy.

### 4.3 Others

These are read, not measured.

| Where | Cost | Suggestion |
|---|---|---|
| `reader_next()` (`src/fx_spill.cc`) | Reads a spill file row by row, and each row column by column with a copy of variable width | One loop for each column, by its width |
| `fx_spill_layout_t::pack()` | The same, for the write | The same |
| `run_calcs()`, `run_filter()` | Allocate the list of arguments for each batch | Keep it in the execution |
| `aggregate_batch()` | Merges the flags of a column again for each aggregate that reads it: `min(x), max(x), sum(x)` merges three times | Merge once for each column in a batch |
| `FX_BATCH_MAX` | 10,000 rows of 8 bytes are 80 KB a column, more than most L1 caches hold. DuckDB takes 2,048 | Measure 2,048 against 10,000 before the format of more operators depends on it |

## 5. The API

### 5.1 What is good

- A plan, a source and an execution: three things, and each is
  easy to say in one sentence.
- fx knows no SQL, no PostgreSQL and no storage. This makes the
  unit tests simple, and a worker possible.
- The rule for ownership of the source is clear: fx has it from
  the call on, also if the call fails.
- A plan has a text form, which is short and easy to log.

### 5.2 Suggested improvements, in order of value

1. **Make an operator a source.** digres joins an aggregate to a
   join with a feed of its own (`fx_feed_next()`), which copies
   an `fx_result_t` into an `fx_batch_t`. The two types say the
   same thing in two shapes. Add `fx_exec_source()` and
   `fx_join_source()`, or make the result a batch. Each new
   operator, such as a sort, then fits with no code in the host.
2. **One plan type for a tree.** `fx_plan_t` is one pipeline, and
   `fx_join_plan_t` is another type with other calls and no text
   form. `FX_PLAN.md` says that a worker reads a plan as text, so
   a join cannot go to a worker today. Decide the tree, and its
   text, before a third operator is added.
3. **Give every plan a check for a cancel.** The spill has
   `check()`, and a plan with no spill has none. digres had to
   put one in its feed (dg issue 38). Move `check` and `ctx` from
   `fx_spill_t` to the plan.
4. **Check the filter where the plan is checked.**
   `fx_plan_compile()` and `fx_result_types()` accept a filter
   that does not compile, as `FX_DESIGN.md` §7 says. The error
   comes at `fx_open()`, and its line and column are of a text
   that fx made and the caller never saw. A calc is compiled at
   once, so a filter can be too. Say the position in the caller's
   text.
5. **Keep the strings in the plan.** `fx_spill_t` holds `const
   char *dir` and `prefix`, which must stay valid until
   `fx_close()`. The rest of the plan is copied. Use
   `std::string`.
6. **Say what a batch must hold.** A bool must be 0 or 1, as keys
   are compared by their bytes. The header does not say so.
7. **Give the numbers of a run.** Rows read, rows passed, groups,
   bytes and levels of spill. `EXPLAIN ANALYZE` can then show the
   spill, as PostgreSQL does. Today only the batches are counted,
   and by the host.
8. **Tell a fault of fx from a bad plan.** Add `FX_ERR_INTERNAL`.

## 6. Missing tests

### 6.1 Coverage of the unit suite

| File | Lines |
|---|---|
| `fx_exec.cc` | 94.5% |
| `fx_group.cc` | 97.4% |
| `fx_join.cc` | 96.2% |
| `fx_spill.cc` | 93.7% |
| `fx_plan.cc` | 90.3% |
| `fx_text.cc` | 89.9% |
| `fx_error.cc` | 61.5% |

### 6.2 Tests to add

| Test | Why |
|---|---|
| Random plans against a plain loop: types, filter, calcs, keys, aggregates, limits, batch sizes, nulls, dead rows and dictionaries, drawn from a seed | The join has such a test, and it is the best test of fx. An aggregate, a filter and a calc have only cases by hand |
| `min`, `max` and `count` of an `int8` with no key | No unit test runs the loop of an `int8` with one cell (`accumulate<long>`) |
| `out` of a `real` column | `squeeze_type()` for `float4` is not reached |
| Each kind of join with an empty build side, and the number of calls of the probe's source | §4.1. The present test checks the rows only |
| A semi and an anti join of a hot key past the limit, with the memory checked | §3.2 |
| A source that fails with no message, after an older error | §3.1 |
| A source that gives a bad batch: 0 rows, too many rows, a column of another length, a dictionary with no codes | Each check is there, in both files, and none is reached |
| A join with a `bool` key, and one with a decimal key, which is refused | Not reached |
| A build row that no probe row matched, 10,000 of them at a time | `fx_join.cc:981`: a full batch of misses is not reached |
| A calc that a later calc reads, where the first is not used by anything else; a calc nobody reads; a calc over a batch with no live row | `fx_exec.cc:475-487` and `:991` are not reached |
| The errors of the text: a second filter, an `out` of no column, a calc of no column, an aggregate of two columns, an unknown clause | 14 of the 33 places that make a message are not reached |
| `fx_errname()` for every code | It is 8 lines, and a code added later is easy to forget |
| The level limit of 10, with a smaller limit set by a test | `SPILL_PLAN.md` §9 records that it is not tested. The two messages of it are not reached |
| Two executions on two threads, with spills in one directory | No test starts a second thread, though a server runs fx on many |

## 7. What to do first

1. Keep a constant out of fx's calcs. It is one line in digres,
   and a valid query fails without it.
2. End a join whose build side is empty. It is a few lines, and
   digres meets it today.
3. Skip the copy of a batch in which no row passed.
4. Write the random test of plans.
5. Before digres gives semi joins to fx, keep one row for each
   key.
6. Decide the plan tree and its text before the next operator.
