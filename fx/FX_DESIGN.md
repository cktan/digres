# FX_DESIGN: the columnar executor

`fx` runs a scan, a filter and an aggregation on batches of
ty's vectors. It is a library of its own, as `sq` and `aa`
are. It is the design of record for `fx/include`, `fx/src`
and `fx/test`.

The direction is in [`FX_PLAN.md`](FX_PLAN.md): a columnar
subtree under PostgreSQL's planner, local first, remote later.
[`DUCKDB_PLAN.md`](DUCKDB_PLAN.md) is a prototype of the same
subtree on DuckDB. `fx` replaces DuckDB's executor with
operators of our own. They work on ty's vectors, ty's flags
and ty's programs, so a result is PostgreSQL's result.

## 1. What fx depends on

- **ty.** Vectors (`ty_vec.h`), programs (`ty_eval.h`) and the
  chunk's vector (`ty_chunk.h`).
- **Nothing else.** `fx` includes no PostgreSQL, sm or
  RocksDB header. A worker links `libfx.a`, ty and zstd.
- **sm's rows reach fx through a source** (section 3). The
  code that reads sm and fills a batch is outside `libfx.a`.

## 2. The interface, `include/fx.h`

The caller gives two things and takes results.

| Piece | What it is |
| --- | --- |
| `fx_plan_t` | the typed pipeline: columns, filter, aggregates or output columns |
| `fx_source_t` | three fields: `next`, `close`, `ctx`; hands out `fx_batch_t` |
| `fx_exec_t` | a running plan: `fx_open`, `fx_next`, `fx_close` |
| `fx_result_t` | one batch of results: ty vectors and flags |

1. The caller fills an `fx_plan_t`.
2. The caller asks `fx_result_types()` for the result's
   types, and builds its tuple descriptor from them.
3. The caller opens the plan over a source. fx owns the
   source from that call, and closes it once.
4. The caller calls `fx_next()` until it returns 1.
5. The caller calls `fx_close()`.

Rules of the interface:

- A function returns 0, or -1 with `fx_errnum()` and
  `fx_errmsg()` set. The error state is per thread.
- No C++ exception leaves fx.
- A result is valid until the next call on its execution.
- An execution belongs to one thread at a time.
- An error from ty is `FX_ERR_EVAL`. `fx_errty()` gives its
  ty code, and `fx_eval_row()` its row. dg maps the code to
  a SQLSTATE.

## 3. The source

A source is the only way rows enter fx. It fills a batch:

- `cols`: a `ty_chunk_vec_t` for each column of the plan. A
  column is flat, or a dictionary of 16-bit codes. Its flags
  are 0 or `TY_VEC_NULL`.
- `dead`: nothing, or one byte a row. A byte that is not 0
  means the row is not visible. This is sm's deleted rows.
- `n`: at most `FX_BATCH_MAX`, the row count of a row group.

The source keeps a batch valid until its next call. A
source of sm reads a sealed row group, or packs delta rows,
into this shape. fx reads only the columns the plan uses.

## 4. How a batch runs

One byte a row, `live[i]`, is the state of a row: 0 in the
pipeline, `TY_VEC_NOTVALID` out of it.

1. Ask the source for a batch.
2. Set `live` from `dead`.
3. Read each column the plan uses. Gather a dictionary
   column into flat values.
4. Run the filter. Its parameters get the column's values
   and flags, with `live` merged in, so ty computes no dead
   row and raises no error of one.
5. Mark a row `NOTVALID` unless the filter's result is true.
   False and null drop a row.
6. For aggregates, add each live row to each aggregate. With
   keys, first find the group of each live row (see below).
   For columns, copy the columns and `tyvec_squeeze` the
   dropped rows out.

An error in step 4 ends the execution with ty's error of the
lowest failing row, as PostgreSQL raises the first.

### Groups

A plan with `group_cols` keeps one cell for each group and
aggregate: the count, the integer sum, min or max, or the
float min or max. fx reads the whole input before it gives a
row.

1. Build the key of a live row: for each key column, one byte
   that is 1 for a null, then the value's bytes (0 for a
   null). Equal keys are equal bytes, so a null is a group of
   its own and a key needs no type-specific compare.
2. Hash the key bytes, and probe an open-addressing table of
   group numbers. A group is a position in `keys`, so the
   groups stay in the order their keys first appear.
3. Add the row to the cells of its group, one aggregate at a
   time, as the ungrouped plan does with its one cell.
4. At the end, give the groups `FX_BATCH_MAX` at a time: the
   keys, then the aggregates.
5. After each batch, add up the bytes of the keys, the table
   and the cells. If they pass `plan.memory_limit`, fail with
   `FX_ERR_LIMIT`.

There is no spill yet. The limit stops a plan from taking the
server's memory, and no more: the check is after a batch, so a
batch of new groups may go past it. Keys of floats wait: they
need a rule for NaN and for -0.0 and 0.0.

## 5. What is built

| Part | Today |
| --- | --- |
| types | int2, int4, int8, float4, float8, bool |
| filter | any ty program that returns a bool vector |
| aggregates | `count(*)`, `count(col)`, `sum` of int2 and int4, `min` and `max` of numbers |
| keys | int2, int4, int8, bool columns, any number; a null is a group; in memory only |
| output | the columns that pass, in the order asked; or the keys, then the aggregates |
| refused | `sum` of int8 (a numeric) and floats; `min` and `max` of bool; float keys |

A float's `sum` waits: it must add in PostgreSQL's order and
raise its overflow. An int8's `sum` is a numeric in
PostgreSQL, so it waits for ty's decimal.

## 6. What comes next

1. **Spill for grouped aggregation.** The hash table is in
   memory and stops at `memory_limit`. Next: partition the
   groups by hash, write partitions to disk, and combine
   partial states. A hash table with no limit must not run in
   a server, so this comes before a join.
2. **A source on sm for any columns.** Needs an sm call that
   gives projected columns as ty vectors with a delete mask,
   for any column type. sm has one for one int4 column today
   (`sm_int4_scannxt`).
3. **More of PostgreSQL's plan in dg**: more types, more
   quals, several columns, `GROUP BY`, a scan under a join.
4. **A hash join**, then spill, then sort.
5. **Varlena columns**: text, bytea, numeric.

## 7. The text of a plan

A plan has a text form, in Janet's syntax as ty's programs
have. `fx_plan_compile()` reads it into an `fx_plan_t`. The
text is what dg's translator writes, and what a worker reads.

```janet
(plan [x:i32 z:f64]
  (filter (cmp.lt.i32.v x (splat.i32 20000)))
  (agg (count) (sum x) (min z)))
```

With keys, the clause at the end is a group:

```janet
(plan [k:i32 x:i32]
  (group [k] (count) (sum x)))
```

- `[name:type ...]` lists the source's columns. A type is
  `i16`, `i32`, `i64`, `f32`, `f64` or `bool`. A name is a
  letter or `_`, then letters, digits and `_`; it is not
  `fn`, `let`, `nil`, `true` or `false`.
- `(filter E)` is optional, at most once. `E` is a ty
  expression of the columns' names.
- `(agg A ...)`, `(group [k ...] A ...)` or `(out c ...)` ends
  the plan; nothing follows. `A` is `(count)`, `(count c)`,
  `(sum c)`, `(min c)` or `(max c)`. The column's type gives
  the aggregate's type. A group has at least one key and may
  have no aggregate.
- `;` starts a comment to the end of the line.

How the compiler works:

1. Read the text into forms. Nesting is at most 64 deep.
2. Read the columns, then each clause in order.
3. For the filter, find each column the expression names.
   Make `(fn [x:i32.v ...] E)` with those columns in the
   order of the column list, and set `filter_cols`.
4. Check the plan's shape, as `fx_open()` does.

An error is `FX_ERR_INVALID` with "line:col: why". The
compiler does not read the filter's expression: ty does, at
`fx_open()`. A name that `let` rebinds still counts as a
column, so the program gets an extra parameter. It is harmless.

## 8. Why not DuckDB's operators

The study ([`../REPORT.md`](../REPORT.md#34-coupling-and-size))
found 97 of 229 executor files coupled to `ClientContext`, and
operators made from a `LogicalOperator`. To use them we must
copy a large part of DuckDB. Its vectors are not ty's, so a
result could differ from PostgreSQL's in casts and errors.

`fx` takes DuckDB's design where it fits: batches of about
a thousand rows, pull-based pipelines, morsels, a hash table
that spills. It writes the code again on ty's vectors. If we
copy a DuckDB file, it keeps its MIT notice, and its header
names the source file ([`../CLAUDE.md`](../CLAUDE.md)).

## 9. How dg calls fx

`dg/src/backend/access/sm/fx_scan.c` is the first caller. It is
built only by `make -C dg FX=1`, which makes `digres-fx`, and
runs only with `SET digres.fx = 'on'`.

1. **Plan time.** The planner hook looks at an ungrouped
   aggregate over one column store table. It accepts
   `count(*)`, `count(x)`, `sum(x)`, `min(x)` and `max(x)` of
   one int4 column, and one qual `x <op> constant`. It writes
   the plan's text and keeps it in a `CustomScan`.
2. **Execute time.** The scan compiles the text, opens an sm
   batch scan of the column as fx's source, and opens fx.
3. **The source** reads `sm_int4_scannxt` and fills a batch:
   the ty vector, and a dead byte for each deleted row.
4. **The result** is one row. The scan copies it into the
   slot, closes fx and so releases the sm scan.

Errors cross the boundary with care:

- An `ereport(ERROR)` in the source is caught in the source,
  held, and fx is told the source failed. The scan closes fx,
  then raises the held error with `pg_re_throw()`. A
  `proc_exit_t` is held and thrown again the same way.
  Nothing unwinds through fx.
- An fx error becomes an `ereport(ERROR)`. A ty error maps to
  a SQLSTATE: a range error to 22003, a division by zero to
  22012.

The test is `dg/test/fx_scan.sh`. It runs 30 statements with
fx off and on and compares them, checks which take the path,
and checks visibility and concurrent sessions. It was checked
by changing `>=` to `>` in the scan: the test then failed.

