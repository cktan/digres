# REPORT: a columnar executor for the Column Store

Updated 2026-12-19 against `93f8c785`. The original study of
DuckDB v2.0.1 and pg_duckdb v1.2.1 is dated 2026-11-21.
Sections 3 to 6 record that study. **Historical note
(2027-01-01):** `fx/` (scan, filter, decimal arithmetic,
aggregates, hash joins, spill, and `dg` integration) is now
built; see [`fx/FX_DESIGN.md`](fx/FX_DESIGN.md) and
[`fx/FX_PLAN.md`](fx/FX_PLAN.md).

---

## 0. Summary

- **Columnar decode and filtering are built.** A column group
  decodes to a ty vector. The storage scan prunes row groups,
  filters eligible bounds, and passes each matching row in a
  sealed group to PostgreSQL as datums. PostgreSQL still
  evaluates the full predicate and aggregates row by row (§2).
- **The filter API returns matches.** `sm_filter_next` gives
  row IDs and one match byte per row. A scan that hands column
  vectors to a SQL executor is still planned (§8).
- **The planned executor is `fx`.** Keep PostgreSQL's planner
  and run a columnar subtree under its executor. The first
  stage runs a local scan, filter and projection. Partial
  aggregation and remote workers follow (§7).
- **DuckDB is an alternative from the original study.**
  Embedding it would bring its operators, scheduler and
  buffer manager. It would also require a type bridge and
  checks for PostgreSQL's results and errors (§3, §5).

---

## 1. Terms

| Term | Meaning |
| --- | --- |
| RG | row group: up to 10,000 rows in a release build or 1,024 in a debug build, sealed together |
| CG | column group: the values of one column in one RG, stored in an immutable ty chunk |
| delta store | the table's row store for rows that have yet to be sealed |
| delete marker | a key that marks one row of an RG version deleted |
| annex | a file of long values for one RG version, referenced by its CGs |
| batch | a set of rows processed together, such as one RG or a block of delta rows |
| vector | the values of one column in a batch, with flags and dictionary codes where present |
| validity bitmap | in DuckDB, one bit a row, set for a non-null value |
| selection vector | an array of row positions still in play |
| morsel | the unit of work of one thread in a parallel scan |
| offload | running part of a query on another executor |
| allow list | the plan nodes, types and functions eligible for offload |

---

## 2. The scan today

A scan of `SELECT sum(amount) FROM ev WHERE kind = 'view'`:

1. digres takes projected columns and eligible bounds from the
   plan. It passes them to `sm_row_scanopen_columns`.
2. sm selects the RG versions visible at the snapshot. It
   prunes groups with zonemaps and, for equality or `IN`,
   column filters.
3. `cg_open` uses `ty_chunk_open` to decode the required CGs.
   `cg_vec` exposes the flat values or the dictionary and its
   16-bit codes, with null flags when present.
4. sm combines the RG's validmap and delete markers into a
   dead-row bitmap. It applies eligible bounds to the group's
   values or dictionary codes. It can leave candidates for the
   executor when the bound is wider or the scan cannot test it.
5. `col_scan_row` reads the surviving RG rows as datums.
   `sm_row_scannxt` with a ref alone pins those datums.
   `sm_pin_deform` copies attributes into the slot on demand.
6. sm reads delta tuples and tests their eligible bounds as it
   goes. PostgreSQL applies the full predicate to each row
   returned and computes the aggregate.

A sequential read of a sealed row now avoids an sm2 tuple
round trip. A caller can still request tuple bytes through
the row API. By-reference datums can borrow the decoded CG's
storage until the row ref goes stale.
[Scan and pin contracts](sm/COLSTORE.md#12-scans)

### 2.1 Measured scan costs

The original array decode cut instructions per row by 8–16%
across five SQL scans over 100,000 rows. These measurements
precede the move of the chunk reader into ty and the datum
pin.
[Array decode measurements](sm/COLDECODE_PLAN.md#10-measured)

On 2026-12-18, one release-build run with 2,000,000 rows
measured 34.4 ms for `count(*) WHERE x < 1000` and 291.1 ms
with `x + 0 < 1000`, which prevents pushdown and adds
expression work. The pushed scan returned 2,000 rows.
[Filter benchmark](bench/README.md#4-cost-of-one-code-path)

On 2026-12-19, the datum pin cut `count(*)` from 197 to
116 ms and the pushed count with `x < 1000001` from 285 to
175 ms. Each result is the mean of three five-second runs
on the release build with 2,000,000 rows. These times measure
PostgreSQL's row executor over digres's column store.
[Datum-pin timings](sm/COLSTORE.md#123-a-row-of-an-rg-as-datums)

### 2.2 Correctness findings

The 2026-12-19 review of `d7b68224` found three scan issues.
A strict decimal bound outside the column's range can drop a
matching delta row. A long conjunction can hit the filter
parser's depth limit. Rewinding a datum-backed pin can leave
earlier attributes stale. The review is no longer in the tree:
`git show 93f8c785:REVIEW.md`.

---

## 3. DuckDB's executor

The findings in this section are from the November study.
The type table compares native representations. Section 8.5
covers the conversions from the current chunk arrays.

### 3.1 The data format

- **A `DataChunk` is a list of vectors**, at most
  `STANDARD_VECTOR_SIZE` rows, 2048, set at compile time
  (`duckdb/src/include/duckdb/common/vector_size.hpp:16`). An RG
  of 10k rows is five chunks.
- **A vector is flat, constant, dictionary, sequence or FSST**
  (`enums/vector_type.hpp:15-22`). A dictionary vector is a
  dictionary and a selection vector of `uint32_t` codes
  (`vector.hpp:92-96`).
- **The validity bitmap is `uint64_t` words, bit 1 for a valid
  row**, and absent when no row is null
  (`validity_mask.hpp:50`, `:73`).
- **A string is a 16-byte `string_t`**: a `uint32_t` length,
  then 12 bytes in line for a string of 12 bytes or less, or a
  4-byte prefix and a pointer (`string_type.hpp:24-37`).
- **A vector can borrow memory.** `FlatVector::SetData` points a
  vector at outside memory, and `AddAuxiliaryData` keeps an
  object alive for as long as the vector's buffer lives
  (`flat_vector.cpp:472-487`, `vector_buffer.hpp:119`). DuckDB's
  own Arrow scan works so
  (`function/table/arrow_conversion.cpp:93`).
- **Its physical types match sm's widths**, but not all of
  sm's encodings:

| Type | sm2's native form (`sm/sm2/TYPE.md` §3) | DuckDB's | To convert |
| --- | --- | --- | --- |
| int2, int4, int8, float4, float8, bool | the C type | the C type | nothing |
| decimal64, decimal128 | value × 10^s, shifted left 5 or 6 bits, with s in the low bits | value × 10^s, int64 or int128 | an arithmetic shift right |
| date | int32 days since 2000-01-01 | int32 days since 1970-01-01 | add 10,957 |
| timestamp, timestamptz | int64 µs since 2000-01-01 | int64 µs since 1970-01-01 | add 946,684,800,000,000 |
| uuid | 16 bytes, big-endian | int128, top bit flipped (`uuid.cpp:68`) | a byte swap and a bit flip |
| text, varchar, bytea | a varlena: a header, then the bytes | `string_t` | a 16-byte header a row; the bytes stay |
| bpchar | padded with blanks | plain VARCHAR, no padding rules | not equal: keep out (§5) |

### 3.2 The execution model

- **Push-based pipelines.** A pipeline runs a source, then
  operators, then a sink (`parallel/pipeline.hpp:121`).
  `PipelineExecutor` pushes each chunk through the operators
  before it asks the source for the next one
  (`parallel/pipeline_executor.cpp:560-653`).
- **Morsel-driven parallelism.** A pipeline's threads are the
  least of its source's, operators' and sink's `MaxThreads`
  (`parallel/pipeline.cpp:128-163`).
- **The calling thread works too.** `Executor::ExecuteTask` makes
  the caller run the query's tasks
  (`parallel/executor.cpp:468-512`). With `threads=1` DuckDB
  starts no worker thread, so a query runs on its session's
  thread (`parallel/task_scheduler.cpp:387-402`). Also set
  `async_threads=0`: its pool starts at startup
  (`main/database.cpp:335-337`).
- **Spill to disk.** Hash join, hash aggregate and sort spill
  through DuckDB's buffer manager to `temp_directory`. Its
  default is `.tmp` in the current directory
  (`main/config.cpp:674-681`), so digres must set it under the
  data directory. `memory_limit` defaults to 80% of the
  machine's memory (`config.cpp:664-670`).
- **Cancel.** `ClientContext::Interrupt()` sets a flag, which
  long loops poll (`main/client_context.cpp:1141-1144`).

### 3.3 The scan seam

A **`TableFunction`** is the smallest seam
(`function/table_function.hpp:430-596`):

- `bind` gives the column types; `init_global` and
  `init_local` make the scan's state; `function` fills one
  chunk of at most 2048 rows, and 0 rows ends the scan.
- With `projection_pushdown`, `init_global` gets the columns to
  read (`column_ids`).
- With `filter_pushdown`, it gets the filters (`TableFilterSet`).
  **A filter the scan takes is not applied again above it**
  (`optimizer/pushdown/pushdown_get.cpp:113-170`): the scan must
  apply it exactly, or decline it with `supports_pushdown_type`.
- `ExpressionFilter::CheckStatistics` tests a filter against min
  and max, and Parquet's reader uses it to skip row groups
  (`extension/parquet/parquet_reader.cpp:1670`).
- `statistics` and `cardinality` give the optimizer column
  statistics and a row count.
- `GlobalTableFunctionState::MaxThreads()` sets the scan's
  threads: the morsels.

A **`StorageExtension`** with a `Catalog` of its own is needed
only if DuckDB looks up tables by name, as for SQL text. That is
about 15 functions to write, and a copy of digres's catalog
(`catalog/catalog.hpp:140-405`).

### 3.4 Coupling and size

- **The operators are not separable.** 97 of the 229 `.cpp`
  files of `src/execution` use `ClientContext` (529 uses).
  `PhysicalHashJoin` is made from a `LogicalOperator`
  (`execution/operator/join/physical_hash_join.hpp:44`). The
  expression executor takes a `ClientContext`
  (`execution/expression_executor.hpp:27-30`).
- **A plan can skip the parser and binder.** A
  `LogicalPlanStatement` takes a `LogicalOperator` tree built by
  hand (`parser/statement/logical_plan_statement.hpp:16`). It
  still goes through the optimizer, whose passes can be turned
  off one at a time.
- **Physical plans built by hand save little.** The planner of
  physical operators is about 4,500 lines
  (`execution/physical_plan_generator.cpp`,
  `execution/physical_plan/`).
- **Substrait is not in the tree.**
- **`sum`, `avg` and most aggregates are in the
  `core_functions` extension**, which is linked by default.
- **License MIT; C++17 or later; exceptions required; RTTI
  used.** Its settings, scheduler and allocator belong to one
  `DatabaseInstance`; no global singleton was found.

| Part of DuckDB `src` | Lines |
| --- | --- |
| all of `src` | 675,977 |
| execution (operators 45,156) | 66,860 |
| function | 61,649 |
| common | 88,475 |
| storage | 54,618 |
| parser | 50,035 |
| planner | 48,052 |
| optimizer (48 passes) | 44,248 |
| third_party | 372,185 |

---

## 4. pg_duckdb: what it does

pg_duckdb is a PostgreSQL extension that runs queries on
DuckDB. It pins DuckDB v2.0.1, the version studied here.

- **The query goes to DuckDB as SQL text.** A planner hook
  turns the `Query` back into SQL with PostgreSQL's ruleutils,
  copied once for each PostgreSQL version (13,696 lines for 18),
  and DuckDB parses it again
  (`pg_duckdb/src/pgduckdb_planner.cpp:179-234`). The plan is one
  CustomScan.
- **DuckDB never reads a heap page.** Each scan of a PostgreSQL
  table is turned back into SQL text, which PostgreSQL's own
  executor runs, row by row
  (`src/scan/postgres_table_reader.cpp:56-103`).
- **Every call into PostgreSQL holds one global mutex**, as
  PostgreSQL is not thread-safe
  (`include/pgduckdb/pgduckdb_process_lock.hpp:12-19`).
- **Results come back one value at a time**, through DuckDB's
  `Value` type. Its own code marks this a FIXME
  (`src/pgduckdb_node.cpp:391-402`).
- **Each DuckDB error is `XX000`.** The SQLSTATE is lost.
- **A query DuckDB cannot prepare falls back** to PostgreSQL
  when DuckDB was optional; it errors when DuckDB was required.
- **It sets `default_null_order='postgres'`** and keeps
  `TimeZone` in step. It does not map collations, nor set
  integer division.
- **No savepoints, no 2PC, no mixed writes.** Those rules exist
  because DuckDB has its own MVCC.
- **Its own code is about 17,800 lines**, and 77 regression
  files, which list the traps of semantics.

**For digres:**

| Copy | Avoid |
| --- | --- |
| a CustomScan that holds the offloaded plan | SQL text in both directions |
| fall back when DuckDB is optional and cannot prepare | the `Value` API on the result path |
| `default_null_order='postgres'`, the time zone kept in step | losing the SQLSTATE |
| the cancel loop: `Interrupt`, cancel tasks, drain | one DuckDB instance a session, with all cores and 4 GB each |
| their regression files, as a list of traps | a row count as the only statistic |

**What is simpler in digres:** one process, so one DuckDB
instance and one memory limit for the server; C++ exceptions, so
no `sigsetjmp` guards; and its own column files, so a scan fills
vectors with no PostgreSQL code at all. Mixed writes are no
problem: DuckDB only reads, at sm's snapshot.

**What is harder:** a DuckDB worker thread has none of a
session's thread-local state. So code that runs on one must be
sm's and ty's only, never PostgreSQL's; the snapshot is taken on
the session's thread and passed in.

---

## 5. Where DuckDB's answers differ from PostgreSQL's

Each difference can change the answer or error of an offloaded
query. The last column records possible fixes to verify in a
DuckDB prototype.

| Case | PostgreSQL | DuckDB, by default | Fix |
| --- | --- | --- | --- |
| `7 / 2` on integers | 3 | 3.5: `/` casts integers to double (`function/scalar/operator/arithmetic.cpp:1503-1513`) | register ty's division as `/` |
| `x / 0.0` on floats | error | infinity or NaN (`ieee_floating_point_ops`) | register ty's, or set it off |
| `sum(int4)` | int8 | 128-bit integer (`core_functions/aggregate/distributive/sum.cpp:407-440`) | register our `sum` |
| `avg(int4)` | numeric | double | register our `avg` |
| NULLs in `ORDER BY x DESC` | first | last | `default_null_order='postgres'` |
| decimal division | digres's rule: the type of the operands | double, or SQL Server's scale rules | register ty's |
| text order and equality under ICU | ICU's, by the column's collation | bytes (`memcmp`); its "icu" collator is its own code | offload text tests only for a `C` collation, or pass sm2's sort keys |
| `bpchar` | trailing blanks ignored | plain VARCHAR | keep out |
| `timestamptz` and time zones | the session's `TimeZone`, PostgreSQL's zone data | UTC in core; the icu extension's own zone table | keep out, or convert in digres |
| `x + 1 = 5` | an overflow error when x is the largest int4 | rewritten to `x = 4`: no error (`optimizer/rule/move_constants.cpp`) | disable the rewrite or keep the expression on PostgreSQL |
| float to text | PostgreSQL's shortest form, `Infinity`, `NaN` | `fmt` (`common/operator/string_cast.cpp:70-72`), not checked | text output stays in digres |
| an error's SQLSTATE | kept | `what()` only (`parallel/executor_task.cpp:57-61`) | keep the error in a thread-local (§8.5) |

What is equal, from the code: integer overflow raises an
error; NaN sorts above every number; a float to integer cast
rounds half to even; an interval's month is 30 days.

**A function we register replaces DuckDB's.** One with the same
name and argument types overrides the built-in one
(`include/duckdb/function/function_set_base.hpp:60`). So `ty`'s
operations can be what DuckDB runs. DuckDB's optimizer still
assumes its own `+`: its rewrite rules match by name
(`optimizer/rule/arithmetic_simplification.cpp:18`).

---

## 6. The options

| Option | What it is | Cost | Risk |
| --- | --- | --- | --- |
| A. DuckDB, a plan built by hand | embed DuckDB; build a `LogicalOperator` tree from PostgreSQL's plan for an allowed part; run it under a CustomScan; the sm scan is a `TableFunction` | a translator, about 5k–15k lines, and a type bridge | §5; DuckDB's optimizer reorders; a dependency of 1M lines whose insides change by version (v2.0 rewrote `Vector`) |
| B. DuckDB, SQL text | as pg_duckdb: deparse to SQL, a `Catalog` of sm's tables | less translator, a copied catalog | the highest: DuckDB binds the query again, with its casts and its functions |
| C. our own operators | a scan, a filter, a projection and a hash aggregate on batches, on ty's vector operations, under PostgreSQL's executor; joins and sorts stay PostgreSQL's | about 5k–10k lines for the first operators | slower to reach joins, sorts, windows and spill |
| D. DuckDB's operators alone | fork `src/execution` | 150k lines or more, tied to all of DuckDB | not recommended |

A and C can both use ty's chunk reader and vector operations
(§8, §9). A also needs a bridge to DuckDB's vectors and SQL
semantics. Its operators include joins, sorts, windows and
spill. The current `fx` plan follows C and places the local
operators in a library that workers can also run.

---

## 7. The recommendation, as steps

The original recommendations to decode CGs into arrays and add
vector operations are built. The current plan adds operators
under PostgreSQL's executor in the order below.
[Executor plan](fx/FX_PLAN.md#6-the-steps)

1. **Translate SQL expressions.** Convert supported quals
   into ty programs and leave the remaining quals in
   PostgreSQL. Verify values, nulls and errors against
   PostgreSQL's evaluation on the same rows.
2. **Run local scan, filter and projection.** Let `fx` process
   the visible RGs and merge the delta rows on the primary.
   Compare rows with the existing scan after updates, deletes,
   seals and compaction. Then measure a TPC-H Q6-like query.
3. **Add partial aggregates.** Start with ungrouped `count`,
   `sum`, `min`, `max` and `avg`, followed by hash grouping.
   Merge states on the primary. Verify PostgreSQL's results,
   including decimal scale and overflow, then measure Q1 and
   Q6.
4. **Run fragments on remote workers.** Place each RG's CGs
   on one cache node. Verify that a three-node ring gives the
   same results as local execution, including after a retry.
5. **Add hash joins.** Start by sending a small build table to
   each worker. The distributed query plan describes
   repartitioning for two large tables.
   [Distributed query plan](fx/DISTQUERY.md)

---

## 8. Interfaces for batches of columns

### 8.1 The public filter API

- `sm_filter_open` takes per-column predicates and an inclusive
  range of row IDs. It opens a filter at the transaction's view.
- `sm_filter_next` returns an `sm_batch_t`. It contains the RG
  ID and version, row IDs, and one match byte per row. RG ID 0
  identifies a batch of delta rows.
- `exact = false` means that a candidate still needs a check
  because its value is in the annex.
- The arrays last until the next call or `sm_filter_close`.

[API](sm/SM_API.md#sm_filter_open-sm_filter_next-sm_filter_close)

### 8.2 The internal column arrays

`ty_chunk_vec` and sm2's `cg_vec` expose `ty_chunk_vec_t`.
A flat array gives one fixed-width value or varlena address
per row. A dictionary gives its values and `uint16_t` codes.
The flags are one byte per row and absent if every value is
non-null. The decoded chunk owns these arrays.
[Chunk header](ty/include/ty_chunk.h)

The November proposal used `sm_batch_scanopen`, a batch hold,
a validity bitmap and an inline string type (`sm_str_t`).
The batch interface remains an executor design decision.
[Column Store scan design](sm/COLSTORE.md#12-scans)

### 8.3 What a fragment takes

1. On the primary, select the RG versions that its snapshot
   sees, prune them, and collect each version's dead rows.
2. Pass the CG keys and dead-row bitmap to the fragment.
3. Open the chunks where the fragment runs. Combine the
   bitmap with the input flags before evaluation.
4. Return the matching rows or partial aggregate state.
5. Scan the delta store on the primary and merge its results.
   [Fragment execution](fx/FX_PLAN.md#4-how-a-query-runs)

### 8.4 Visibility and long values

| Case | Rule for the planned execution path |
| --- | --- |
| An update of a sealed row | The snapshot excludes the marked RG row and can see its replacement in the delta store. |
| A seal or compaction | The primary chooses the RG versions and dead rows at its snapshot. |
| READ COMMITTED or REPEATABLE READ | Use the same visibility as the row scan. Access to a column store in SERIALIZABLE is refused. |
| Writes and row locks | PostgreSQL uses the row path, with all attributes available. |
| A long value in a sealed RG | A CG holds an annex pointer for a value past 2,048 bytes. Evaluate against the value when a predicate needs its bytes. |
| A long value in a delta row | Resolve its TOAST value on the primary when needed. |

[Annex design](sm/COLSTORE.md#54-long-values-the-annex) ·
[Visibility rules](sm/COLSTORE.md#91-locks)

### 8.5 A possible DuckDB bridge

The November proposal would run a `TableFunction` under a
CustomScan, using one DuckDB instance per server and one
connection per session. A prototype would start with
`threads=1` and `async_threads=0` and set the spill directory
under the data directory. It would:

- Read the projected columns and expose compatible fixed-width
  arrays with a buffer owner that keeps each chunk alive.
- Convert ty's flag bytes to a validity bitmap and widen
  dictionary codes to DuckDB's selection indices.
- Make `string_t` headers from varlena addresses and resolve
  annex pointers before passing their value bytes.
- Convert date, timestamp, decimal and UUID representations
  where needed. Apply pushed predicates exactly or leave them
  to the executor.
- Preserve SQLSTATE across the bridge and read result vectors
  into PostgreSQL's slot.

---

## 9. Vector operations in `ty/`

`ty_vec.h` implements arithmetic on integers and floats,
comparisons, Boolean operations and null tests. The inputs
carry flag bytes for null, inactive and failed rows. A
failure marks its row and records its error. The caller can
raise the first active row's error with `tyvec_flag_error`.
The Boolean operations preserve SQL null behavior and can
discard an error in a short-circuited right operand.
[Vector operations](ty/DESIGN.md#21-vectors)

`tyvec_squeeze` compacts the selected rows. The caller raises
any active errors before compaction. `tyvec_dict_mark` finds
the dictionary entries the selected rows use.
[Vector API](ty/include/ty_vec.h)

The ty evaluation engine compiles an expression into
bytecode and runs it on scalars or vectors. The Column Store
filter uses it. Decimal arithmetic, general text expressions
and aggregate state are outside the current evaluator.
[Evaluation engine](ty/EVAL_PLAN.md)

---

## 10. Open questions

1. **Batch size and ownership.** The first local fragment works
   on one RG. The executor still needs a contract for passing
   and retaining vectors across operators.
2. **Exact predicates.** PostgreSQL rechecks the full qual
   today. The executor needs to know which filters can consume
   it entirely, including when an annex holds a value.
3. **Text under ICU.** sm3 filters dictionary codes using the
   collation keys from sm2. A remote fragment needs collation
   support for general text comparisons and sorts.
   [Collation work](sm/NEXT.md#3-not-blocking)
4. **Remote work.** The primary supplies visibility and the
   delta rows. Fragment messages, aggregate states and retry
   still need an implementation.
   [Remote fragments](fx/FX_PLAN.md#10-open-questions)

---

## 11. Not covered

- Joins with row store tables and distributed joins are beyond
  the first local fragment.
- The columnar fragment plan covers reads. PostgreSQL and sm
  perform writes.
- DuckDB's Parquet and CSV readers are outside this study.

---

## 12. Sources

- November study: DuckDB v2.0.1, commit `8d78114e`, and
  pg_duckdb v1.2.1, which pinned the same commit. The study
  used clones under `bench/build/study/`. Paths in sections
  3 to 5 refer to those source trees.
- December update: [Column Store](sm/COLSTORE.md),
  [sm API](sm/include/sm.h),
  [digres scan code](dg/src/backend/access/sm/smstore.c),
  [ty chunk and vector design](ty/DESIGN.md), and the
  [fragment executor plan](fx/FX_PLAN.md).
- Test coverage includes [ty vectors](ty/test/test_vec.cc),
  [chunk decoding](ty/test/test_chunk.cc),
  [sm3 scans and pins](sm/sm3/test/test_colstore.cc),
  [the public filter](sm/rel/test/test_filter.rel), and
  [SQL filter parity](dg/test/columnar_filter.sql).
- This update used existing test and benchmark records.
  The DuckDB findings are from the original source study.
