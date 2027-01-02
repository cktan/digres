# fx

The columnar executor: a scan, a filter, an aggregation and a
hash join on batches of ty's vectors. It is a library,
`build/libfx.a`, with its interface in `include/fx.h`.
[`FX_DESIGN.md`](FX_DESIGN.md) is the design of record. [`FX_PLAN.md`](FX_PLAN.md) is the
direction.

```
make -j4         build build/libfx.a and its tests
make test        build, and run the tests in test/
make tsan        the tests under the thread sanitizer
make asan        the tests under the address and UB sanitizers
make clean       remove build/
make format      clang-format include/, src/ and test/
```

`DEBUG=1` builds `-O1 -g`, with `assert()`; without it, `-O3
-DNDEBUG`, as the other parts do.

## How it is put together

| File | What it holds |
| --- | --- |
| `include/fx.h` | the interface: plan, source, execution, result |
| `src/fx_text.cc` | the text of a plan: its reader and its compiler |
| `src/fx_tree.cc` | a tree of plans and joins: its check and its open |
| `src/fx_plan.cc` | the check of a plan's shape, and its result types |
| `src/fx_exec.cc` | the pipeline: scan, filter, aggregate, output |
| `src/fx_group.cc` | the hash table of groups (DuckDB's design) |
| `src/fx_join.cc` | the hash join of two sources, with a spill ([`JOIN_PLAN.md`](JOIN_PLAN.md)) |
| `src/fx_spill.cc` | the spill files of a full table or a join, on sm0's spill: their writer and reader |
| `src/fx_error.cc` | the thread's error state |
| `src/fx_internal.h` | what fx's files share |
| `test/` | doctest cases on a source in memory |

## Try it in SQL

dg runs fx for some aggregates of column store tables. digres
links fx in every build, and there is no setting. A statement of
a shape that fx takes runs on fx, unless the planner finds
another plan cheaper ([`FX_DESIGN.md`](FX_DESIGN.md) §9).

```
DEBUG=1 make -C dg -j4             # dg/build/digres
bash dg/test/fx_scan.sh            # the test; "make -C dg test" runs it
```

```sql
CREATE TABLE t (id int, x int) WITH (storage = columnar);
EXPLAIN (COSTS OFF)
SELECT count(*), sum(x), min(x), max(x) FROM t WHERE x < 20000;
-- Custom Scan (FX colstore aggregate)
```

The statement is an aggregate of one column store table, or of
an inner join of two on equal integer columns.
[`FX_DESIGN.md`](FX_DESIGN.md#9-how-dg-calls-fx) §9 lists the
aggregates, quals and `GROUP BY` types that fx takes. A bare
`count(*)`, with no qual and no `GROUP BY`, stays on
PostgreSQL's executor. The columns of an aggregate, a qual and
a key may differ:

```sql
SELECT k, count(*), sum(v), max(f) FROM t WHERE w < 20000 GROUP BY k;
-- Custom Scan (FX colstore aggregate)
```

Anything else stays on PostgreSQL's executor. The groups are
kept in a hash table that follows DuckDB's, and the scan puts
them in a tuplestore, which goes to disk past `work_mem`. The
code is `dg/src/backend/access/sm/fx_scan.c`
([`FX_DESIGN.md`](FX_DESIGN.md#9-how-dg-calls-fx)).

## Also in this directory

[`FX_PLAN.md`](FX_PLAN.md) is the direction, and
[`DISTQUERY.md`](DISTQUERY.md) the plan for remote fragments.
digres does not link DuckDB. Its source, to read, is in
`ext/duckdb-src-2.0.1` (`make -C ext duckdb-src`): the hash
table of groups follows it.
