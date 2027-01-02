# FX_DESIGN: the columnar executor

`fx` runs a scan, a filter and an aggregation on batches of
ty's vectors. It is a library of its own, as `sq` and `aa`
are. It is the design of record for `fx/include`, `fx/src`
and `fx/test`.

The direction is in [`FX_PLAN.md`](FX_PLAN.md): a columnar
subtree under PostgreSQL's planner, local first, remote later.
`fx` has operators of our own, with a design that follows
DuckDB's executor. They work on ty's vectors, ty's flags and
ty's programs, so a result is PostgreSQL's result. digres never
links DuckDB: its source is in `ext/duckdb-src-2.0.1` to read
(`make -C ext duckdb-src`), and an earlier prototype that ran a
count on `libduckdb.so` was removed.

## 1. What fx depends on

- **ty.** Vectors (`ty_vec.h`), programs (`ty_eval.h`) and the
  chunk's vector (`ty_chunk.h`).
- **sm0.** Row files and the spill (`sm0_rfile.h`,
  `sm0_spill.h`, [`../sm/RFILE.md`](../sm/RFILE.md)), for the
  files of a spill. sm0 depends on nothing else in the
  repository.
- **Nothing else.** `fx` includes no PostgreSQL, sm1 or
  RocksDB header. A worker links `libfx.a`, ty, sm0 and zstd.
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
| `fx_tree_t` | plans and joins that read each other, as one value: `fx_tree_compile`, `fx_tree_open` |
| `fx_stats_t` | what an execution did: `fx_exec_stats`, `fx_join_stats` |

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
- An execution or a join can be the source of the next.
  `fx_exec_source()` and `fx_join_source()` make the source,
  and cannot fail. The source owns the execution: its close is
  the execution's close. So the close of the last one closes
  the whole chain, each once, on success and on failure. A batch
  is the result's own arrays, and no value is copied. An error
  goes up as it was made.
- `fx_tree_open()` makes such a chain from a tree and one source
  for each of its leaves. It gives an `fx_exec_t`, so a host runs
  and closes a tree as it does one plan. The host gives one
  memory limit, one spill and one cancel for the tree. Each node
  that keeps rows, a join or a plan with keys, gets an equal
  share of the memory. A plan with no keys keeps none.
- `fx_exec_stats()` and `fx_join_stats()` give the rows in, the
  rows the filter dropped, the rows out, and the rows, bytes and
  levels of spill. Call them before the close. For a source of an
  execution, the host names a place, and the close writes the
  counts there. fx counts once a batch. The rows that a level of
  spill reads again are not rows in.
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
  A dead row's values mean nothing. Its dictionary code may
  be out of range. The same code on a live row is an error.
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
6. Compute each calc a plan reads, on the batch's rows. A
   calc is a column a ty program makes from columns. Its
   parameters get the values and flags, with `live` merged
   in, as the filter's do: a row the filter dropped is not
   computed. A calc is run only if something reads it.
7. For aggregates, add each live row to each aggregate. With
   keys, first find the group of each live row (see below).
   For columns, see "The rows that pass" below.

The flags of a column with `live` merged in are made once before
the filter, and once after it. The filter, the calcs and the
aggregates that read the column share them. A batch of these
allocates no memory.

The loop that marks the rows a filter drops has no branch for a
row, so that it runs on vector instructions. With no keys, `sum`,
`min` and `max` of integers have none either: a row that is not
counted gives a value that changes nothing.

A sum of integers is an error if it passes an int8 after any row.
The rows of one batch can pass an end only if the sum is near it
before the batch. Such a batch is added row by row, with a test
for each. So the cut of the rows into batches changes nothing.

An error in step 4 or 6 ends the execution with ty's error of the
lowest failing row, as PostgreSQL raises the first.

### The rows that pass

A plan of columns counts the live rows of a batch, and then does
the first of these that fits:

1. No row is live: go to the next batch.
2. Every row is live: give the batch's own vectors, with no copy.
   They are valid until the source's next call, as a result is.
3. Else list the live rows once, and copy those rows of each
   column.

The list is made with no branch on a row. ty's `tyvec_squeeze`
on a copy of each column was slower for two columns or more, at
each share of live rows that was measured (ISSUE.md 2.46).

### Groups

A plan with `group_cols` keeps a row for each group. fx reads
the whole input before it gives a row. The table is
`fx_group_table_t` (`src/fx_group.h`), and its design follows
DuckDB's `GroupedAggregateHashTable`, from the source in
`ext/duckdb-src-2.0.1` (`make -C ext duckdb-src`).

A group is a row in a block that never moves:

```
[null bits][key values][pad to 8][hash, 8 bytes][a cell for each
aggregate]
```

The table is an array of 64-bit entries. An entry is 0 when it
is empty. Else its upper 16 bits are the salt, the upper bits of
the hash, and its lower 48 bits are the address of the row.

For each batch:

1. List the live rows. Make room: if the groups plus the rows
   could pass 1/1.5 of the entries, double the table first, and
   put the rows in again from their stored hashes. If the limit
   has no room for that table and one block of rows, take the
   largest table that fits. The table then makes a group only
   while it is under 1/1.5 of its entries, and is full after.
2. Hash each key column in a loop of its own: a Murmur
   finalizer of the value, a fixed hash for a null, and the
   columns combined in order. Compute the first place and the
   salt of each row.
3. Probe in rounds. Walk each row to an empty entry or to one
   with its salt. An empty entry takes the salt at once, so a
   later row of the batch with the same key finds it.
4. Make a row for each new group, and put its address in the
   entry.
5. Compare the key columns of each row that found its salt
   with the group's row, one column at a time. A row that does
   not match steps on, by a step from its salt (odd, 1 to 31),
   and the next round looks at it.
6. Add each row to the cells of its group, through the row's
   address, one aggregate at a time.
7. At the end, give the groups in the order of the rows, at most
   `FX_BATCH_MAX` at a time: the keys, then the aggregates.

The rows are in the order the groups were made. A group found in
a later round is made after groups of rows that came after it, so
the order is not the order of first appearance. A caller must not
rely on it.

Memory: the blocks and the table count against
`plan.memory_limit`. A block is a sixty-fourth of the limit, at
most 256 KB, and at least one row. The first table has 4,096
entries, or the largest that fits, down to 2. fx checks before
it takes a block or a bigger table. At the limit the table is
full, and stays full: it makes no more groups.

A plan with a spill (`fx_spill_t`) goes on, as hop's hash
aggregation does (`SPILL_PLAN.md`):

1. A row whose group is in the table is added as before.
2. A row whose group is not in the full table goes to one of 16
   spill files, by bits 32 to 35 of its hash. The row is the
   key columns and the columns the aggregates read.
3. When the input ends, fx gives the groups of the table, and
   frees it.
4. For each spill file, fx runs the same plan over the rows of
   the file, one level deeper, with a new hash seed. That level
   can spill too, to 10 levels (`fx_spill_levels`, which a test
   lowers).

A group is thus wholly in the table or wholly in one file, in
input order: the result is the one of a pass with no limit, and
there is no combine step. A plan with no spill directory fails
with `FX_ERR_LIMIT` at the limit. The files are sm0's raw row
files in a directory the caller names. The caller's hooks keep
its limit on temporary files: dg's `fx_scan.c` gives the hooks of
`temp_file_limit` and `log_temp_files`.

The plan's `cancel` lets the caller stop it, with a spill or with
none: fx calls its check before each batch it reads. In dg the
check is `CHECK_FOR_INTERRUPTS`.

### How the table differs from DuckDB's

| Part | fx | DuckDB 2.0.1 |
| --- | --- | --- |
| Threads | one table for each execution | a table for each thread, combined |
| Partitions | none: 16 spill files by hash, past the limit | radix partitions on the hash, by thread |
| Spill | the rows of groups not in a full table, to files; a level for each file | partial states of partitions, through its buffer manager, combined |
| Dictionary and constant keys | the dictionary is gathered flat | probes each distinct value once |
| Many groups | probes always | adaptivity can skip lookups and append |
| Aggregate states | counts, sums, min, max | any, in the row |
| Aggregate update | each aggregate in a loop over rows | the same, and clustered shortcuts |
| Keys | int2, int4, int8, bool | any type |
| Null bits | 1 means null: no null, zero bytes | 1 means valid |
| Equality | bytes, and null equals null | `NOT DISTINCT FROM` |
| Blocks | a sixty-fourth of the limit, at most 256 KB, never moved | its buffer manager's |

The spill follows hop's hash aggregation (the author's), and not
DuckDB's: a group is never in two places, so no state is
combined. The null bit differs on purpose: NULLs are rare, so a
row without one has all zero bytes there.

fx's hash function and the constants of its Murmur finalizer are
DuckDB's. DuckDB is MIT licensed, and `src/fx_group.cc` carries
its notice.

### The test of random pipelines

`fx/test/test_random.cc` draws rows and the text of a plan from a
seed, and compares fx with a plain loop that calls neither fx nor
ty.

- The draws vary the types, nulls, dead rows, dictionaries, the
  filter, calcs, keys, aggregates, batch sizes and the memory
  limit.
- A plan that fails must fail with the loop's error, at its row.
- A failure prints the seed of its draw. `FX_PIPE_SEED` is the
  seed of the first draw, and `FX_PIPE_DRAWS` their number.

## 5. What is built

| Part | Today |
| --- | --- |
| types | int2, int4, int8, float4, float8, bool (a byte, 0 or 1); d64 and d128, the values of decimals at a scale the caller keeps |
| filter | any ty program that returns a bool vector |
| aggregates | `count(*)`, `count(col)`, `sum` of int2 and int4, `min` and `max` of numbers; of d64 and d128, `sum` as a d128 and `min` and `max` of the type, exact in 128 bits (a d128's sum fails if its final value is past 36 digits) |
| keys | int2, int4, int8, bool columns, any number; a null is a group; DuckDB's table design, with a spill past the memory limit |
| output | the columns that pass, in the order asked; or the keys, then the aggregates |
| join | two sources on equal keys (i16, i32, i64, bool): inner, left, right, full, semi, anti; the build side spills past the memory limit ([`JOIN_PLAN.md`](JOIN_PLAN.md)) |
| refused | `sum` of int8 (a numeric) and floats; `min` and `max` of bool; keys of floats and of decimals |

A float's `sum` waits: it must add in PostgreSQL's order and
raise its overflow. An int8's `sum` returns a `numeric` in
PostgreSQL (`d128`) and is not wired in `fx` yet.

## 6. What comes next

1. **Varlena vectors in fx.** `sm_vec_scannxt` gives text as a
   vector of varlena pointers. dg numbers each value of a text
   key in the source, so fx sees an i32 key. fx has no text
   filter, no min and max of text, and no `LIKE`: they wait
   for a varlena vector type in ty.
2. **More of PostgreSQL's plan in dg**: float filters, text
   quals, `sum` of int8 and floats, decimal128 columns.
3. **More of the hash join in dg.** dg gives fx an inner join of
   two tables under an aggregate. The other kinds, and more
   tables, wait ([`JOIN_PLAN.md`](JOIN_PLAN.md) §10). Then sort.
4. **Varlena columns**: text, bytea, numeric.

## 7. The text of a plan

A plan has a text form, in Janet's syntax as ty's programs
have. `fx_plan_compile()` reads it into an `fx_plan_t`. The
text is what dg's translator writes, and what a worker reads.

```janet
(plan [x:i32 z:f64]
  (filter (cmp.lt.i32.vs x 20000))
  (agg (count) (sum x) (min z)))
```

With keys, the clause at the end is a group:

```janet
(plan [k:i32 x:i32]
  (group [k] (count) (sum x)))
```

- `[name:type ...]` lists the source's columns. A type is
  `i16`, `i32`, `i64`, `f32`, `f64`, `bool`, `d64` or `d128`. A name is a
  letter or `_`, then letters, digits and `_`; it is not
  `fn`, `let`, `nil`, `true` or `false`.
- `(calc name E)` is optional, any number of times. `E` is a
  ty expression of the source's columns and of earlier calcs.
  It may name none: `(splat.d64 15)` is 15 in each row.
  The calc is a new column after the source's, named `name`,
  of the type of `E`. Later calcs, the aggregates, the keys
  and `out` may read it. The filter may not: it runs first.
- `(filter E)` is optional, at most once. `E` is a ty
  expression of the source's columns' names.
- `(agg A ...)`, `(group [k ...] A ...)` or `(out c ...)` ends
  the plan; nothing follows. `A` is `(count)`, `(count c)`,
  `(sum c)`, `(min c)` or `(max c)`. The column's type gives
  the aggregate's type. A group has at least one key and may
  have no aggregate.
- `;` starts a comment to the end of the line.

How the compiler works:

1. Read the text into forms. Nesting is at most 64 deep.
2. Read the columns, then each clause in order.
3. For the expression of a filter or a calc, find each column
   it names. Make the program `(fn [x:i32.v ...] E)` with those
   columns in the order of the column list. ty compiles it.
4. A calc's program gives the type of its column. A filter's
   must be a bool vector of the source's columns.
5. Check the plan's shape, as `fx_open()` does.

An error is `FX_ERR_INVALID` with "line:col: why", a place in
the caller's text. ty finds an expression's errors, at a place
in the program. The compiler notes where each form of the
program came from, and moves the error there. `fx_open()`
compiles the programs again: a plan can also be made without a
text. That takes about 1 µs.

A name that `let` rebinds still counts as a
column, so the program gets an extra parameter. It is harmless.

### The text of a tree

A plan may read another plan, or a join, in place of a source.
So one text has a whole join and the aggregate over it:

```janet
(plan (join inner [[k b_k]]
        (plan [k:i32 x:i32]
          (filter (cmp.lt.i32.vs x 9))
          (out k))
        [b_k:i32 y:i32])
  (group [k] (count) (sum y)))
```

`fx_tree_compile()` reads it into an `fx_tree_t`, and
`fx_tree_open()` runs it. The text of a plan is also that of a
tree. `fx_plan_compile()` reads the text of one plan alone.

- An input is `[name:type ...]`, `(plan ...)` or `(join ...)`.
- Each `[name:type ...]` is a source, and the host gives one for
  each, in the order of the text. So the text names no table.
- `(join KIND [[p b] ...] PROBE BUILD)`: `KIND` is `inner`,
  `left`, `right`, `full`, `semi` or `anti`. `PROBE` and `BUILD`
  are inputs. Each pair of keys is a column of the probe side,
  then one of the build side.
- A join gives the probe side's columns, then the build side's. A
  semi or an anti join gives the probe side's alone. No two of
  them may have one name.
- An inner plan gives its `out` columns, or its keys and then its
  aggregates. An aggregate has a name for the plan above to use,
  as `(as total (sum x))`. The outer plan's need none.
- A join has no filter of its own. Put the filter of one side in
  a plan under the join, and one of both sides in the plan over
  it.

The text has no memory limit, no spill and no cancel: they are of
the host that runs it, in `fx_tree_env_t`.

`test/test_tree.cc` runs a filtered join under an aggregate from
one text. It compares the rows and the counts of each node with
the same plans and join put together by hand, and with a plain
loop, in memory and with spills.

## 8. Why not DuckDB's operators

digres does not link DuckDB, and does not copy its operators. The
study ([`../REPORT.md`](../REPORT.md#34-coupling-and-size))
found 97 of 229 executor files coupled to `ClientContext`, and
operators made from a `LogicalOperator`. To use them we must
copy a large part of DuckDB. Its vectors are not ty's, so a
result could differ from PostgreSQL's in casts and errors.

`fx` takes DuckDB's design where it fits: batches of about
a thousand rows, pull-based pipelines, morsels, a hash table
that spills. It writes the code again on ty's vectors. The hash
table of groups is the first part that follows a DuckDB file
closely (section 4, "Groups"): its header names the source files
and keeps the MIT notice ([`../CLAUDE.md`](../CLAUDE.md)).

## 9. How dg calls fx

`dg/src/backend/access/sm/fx_scan.c` is the first caller. digres
links `libfx.a` in every build, and the scan is part of it.
There is no setting. The planner gives fx a path for a statement
that involves only column store tables and has one of the shapes
below. It takes that path unless another is cheaper (see "Rows
and cost" below). Any other statement stays on PostgreSQL's
executor.

1. **Plan time.** The planner hook looks at an aggregate over
   one column store table. The hook accepts these parts.
   - Aggregates: `count(*)` and `count(c)`; `sum(c)` of an int2
     or int4; `min(c)` and `max(c)` of an int2, int4, int8,
     float4 or float8.
   - Aggregates of a decimal64 column or expression: `count`,
     `sum`, `min`, `max` and `avg`. The expression has columns
     and constants with `+`, `-` and `*`. The translator keeps
     the scale of each expression and makes a calc of it. It
     declines where it cannot show that the program fails only
     where decimal64's own operator does. A constant alone, as
     in `sum(1.5)`, is a calc that reads no column. Some other
     part of the statement must name one.
     `avg(c)` is `sum(c)` and `count(c)`, which the scan
     divides as the aggregate does.
   - Quals joined by AND. Each is `c <op> constant` of an
     integer column, of a date column (with a date or a
     timestamp constant), or of a decimal64 column (with a
     decimal64 constant of any scale).
   - `GROUP BY` of one or more int2, int4, int8, bool, date,
     char(n) or varchar(n) columns. A text key has at most 64
     characters, a deterministic collation and, by the
     statistics, at most 100,000 distinct values. The source
     gives each value a number, kept once in memory, and fx
     groups by the number. The values of a source may take 64
     MiB. If the statistics were wrong and the scan finds more,
     it fails with an error, and does not use more memory.

   The aggregates and the key may be different columns. The hook
   writes the plan's text, with a column for each table column
   it reads, and a map from the columns of the scan to the
   columns fx gives (fx gives the keys, then the aggregates; the
   target may have them in any order). It keeps both in a
   `CustomScan`.
2. **Execute time.** The scan compiles the text, opens an sm
   batch scan of the columns as fx's source, and opens fx. The
   qual `c <op> constant` goes to sm as a bound, so that sm
   skips each row group whose zonemap holds no row that meets
   it. The bound only prunes: fx still tests each row of a
   batch with the filter. `EXPLAIN ANALYZE` shows the batches
   and the rows the source read, the rows the filter removed and
   the groups. If the groups spilled, it shows the rows, the
   size and the depth of the spill. After a rescan, the numbers
   are those of the last run.
3. **The source** reads `sm_vec_scannxt` and fills a batch:
   a ty vector for each column, and a dead byte for each
   deleted row. A decimal64 column of sm holds
   `(value << 5) | scale` a row: the source shifts it to the
   value, which is fx's d64.
4. **The result.** Without a key it is one row, which the scan
   copies into the slot. With a key, fx gives batches of
   groups, and the scan puts each row in a tuplestore. It
   gives them from the tuplestore, which goes to disk past
   `work_mem` through sm's virtual files, as PostgreSQL's
   temporary files do in digres.
5. **Close.** The scan closes fx, and so releases the sm scan,
   before the first row goes up. So the execution is open only
   inside one call, and an error cannot leave it open.

### Rows and cost

The path's rows are the planner's own count of the groups, or 1
with no key. The path's cost is the sum of these parts:

- **The scan**: the pages of the columns that fx reads, not
  compressed, and at most the pages of the table.
- **CPU**: a tenth of what PostgreSQL's executor is charged for
  the same rows. fx took 0.09 of its time for one sum of
  1,000,000 rows, and 0.23 for six aggregates of six columns.
- **A join**: a tenth of the charge for the build rows, the
  probes and the join's rows.
- **The spill**: one write and one read, for each level, of the
  rows that have no place in memory.
- **The groups**: `cpu_tuple_cost` each, in full.

The cost does not see the row groups that a bound skips, and
neither does the cost of a sequential scan.

PostgreSQL's plans read the same tables, which have no index. So
fx's path is the cheapest, with one exception: the groups
spill, there are about as many as rows, and an `ORDER BY` asks
for their order. One sort of the rows then does both jobs. With
`work_mem` at 64 kB, 300,000 groups took 238 ms so, and 417 ms
on fx with a sort above it.

### A join

A second shape is the same aggregate over an inner join of
two column store tables, on equal integer columns:

```sql
SELECT [k,] agg(...) FROM a JOIN b ON a.x = b.y [AND ...]
[WHERE qual on a, qual on b] [GROUP BY k]
```

The planner takes it when all of these hold. The `FROM` list is
two tables and inner joins only. Each join condition is an
equality of one integer column of each table (of one type).
Each table may have at most one integer qual (no `date`,
`decimal64` or multi-qual `AND` on a table in the join path),
and `GROUP BY` takes at most one integer or `bool` key.
Aggregates exclude `decimal64` and `avg`. The columns of the
aggregates and of the key may come from either table. A
statement of another shape stays on PostgreSQL's executor.

1. **Pipeline.** Each table is an sm scan. The planner writes one
   text of the rest (section 7): a plan for the qual of a table
   that has one, the join, and the aggregate. `fx_tree_open()`
   opens it over the two scans. Closing the aggregate closes
   all. Each node has the check for a cancel.
   The aggregate calls it before each batch of the join, as one
   probe batch can join to very many rows.
2. **Sides.** The probe side is the table that the planner
   estimates bigger, and the lower table of the `FROM` list if
   the estimates are equal. The estimate is good only after
   `ANALYZE`. A wrong choice costs speed, as the build side may
   spill, and never the answer.
3. **Memory.** The join and an aggregate with a key each take
   half of fx's memory limit (`scan_memory()`). With no key the
   aggregate keeps one row, and the join takes the whole. They
   share the spill hooks.
4. **EXPLAIN.** The node is `Custom Scan (FX colstore join
   aggregate)`. It shows `FX probe table` and `FX build table`.
   `EXPLAIN ANALYZE` also shows the rows that each side gives
   the join, the rows that the filters removed and the joined
   rows. The join and the aggregate each show their own spill.
   The join closes within the aggregate, so the scan gives each
   source a place for the counts, which the close writes.
5. **Plan.** The node has no one table: its `custom_relids` are
   the two tables, set by the scan itself, and `createplan.c`
   keeps them.

Errors cross the boundary with care:

- An `ereport(ERROR)` in the source is caught in the source,
  held, and fx is told the source failed. The scan closes fx,
  then raises the held error with `pg_re_throw()`. A
  `proc_exit_t` is held and thrown again the same way.
  Nothing unwinds through fx.
- An fx error becomes an `ereport(ERROR)`. A ty error maps to
  a SQLSTATE: a range error to 22003, a division by zero to
  22012.

The test is `dg/test/fx_scan.sh`. It runs 67 statements with
fx off and on, at a `work_mem` of 64 kB so that the groups
spill, and compares them (along with `fx_decimal.sh` and
`fx_log_cancel.sh`). It checks which take the path, and
checks visibility and concurrent sessions. It was checked
by changing `>=` to `>` in the scan: the test then failed.

A section of the test is for the join. It runs 39 statements on
the column store tables and on their row store twins, and
compares them: the tables in both orders, a qual on either table,
a key of either table, two keys, `USING`, a self join, nulls,
deleted and delta rows. It checks which statements are on the
join, and which table is the probe side. A join of 180 million
rows stops at a timeout and leaves no file. So does a join
whose every probe batch gives 200 million rows or more, and it
stops before the end of the batch. The section was checked by
using only the first key, and by swapping the sides: the test
failed each time. A join past fx's limit is not in this test:
loading the 5 million rows takes minutes in the debug build. The
spill of the join is in `fx/test/test_join.cc`.

