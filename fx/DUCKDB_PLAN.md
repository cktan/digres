# DUCKDB_PLAN: a local executor for the Column Store

This plan evaluates DuckDB as an optional backend for `fx`.
The first target is a read-only subtree whose base tables all
use the Column Store. Digres plans the statement, sm supplies
visible rows, and DuckDB runs the eligible subtree.

Use an in-memory DuckDB v2.0.1 instance with its scheduler,
buffer manager and operators. The November study found direct
`ClientContext` use in 97 of 229 executor source files.
Keeping the upstream library gives the prototype its hash
operators and spill support. The adapter pins the version.
[DuckDB coupling study](../REPORT.md#34-coupling-and-size)

## Current prototype

Build and test from the repository root.

```sh
make -C ext -j4 duckdb
DEBUG=1 make -C dg -j4 DUCKDB=1
bash dg/test/duckdb_count.sh
```

In `digres-duckdb`, set `digres.duckdb_count` to `on` for
DuckDB, `sm` for the direct filter count, or `off` for the
ordinary executor. The prototype accepts an ungrouped
`COUNT(*)` with one `int4_column < int4_constant` predicate.
`EXPLAIN` names the selected path.

The adapter binds the integer to a fixed DuckDB statement.
It reads one ty column vector per sealed row group. DuckDB
borrows the values through the Arrow C Data Interface. A
batch owner keeps the values alive until DuckDB releases its
last reference. The adapter packs validity bits and adapts
dictionary codes and delete masks. sm packs delta tuples into
ty's flat layout. The prototype runs in memory.

## Code reuse

Write the scan adapter in `fx` against DuckDB's public
Arrow C API. Link the pinned release so DuckDB runs its own
operators, scheduler and buffer manager.

For internal vector changes, fork the pinned DuckDB source.
Adapt its operators in place to preserve their algorithms,
tests and spill behavior. Keep the upstream copyright and
license notices in every adapted file. If a helper moves
into `fx`, keep its notice and name the source file.

## Later phase: ty vectors inside operators

Make ty's format the input, output and intermediate format
of selected DuckDB operators in a source fork. Start with
one fixed-width type and follow it through filtering and
aggregation. Measure against the borrowed input path before
extending the format through hash joins, sorting and spill.
The scan interface keeps ownership and selection independent
of DuckDB so both implementations can use it.

## 1. Execution boundary

| Part | Responsibility |
| --- | --- |
| dg | PostgreSQL binding, permissions, planning, snapshot selection, and the `CustomScan` that runs the subtree |
| fx | Translate the typed subtree, adapt sm batches to DuckDB chunks, and return result chunks to dg |
| sm | Supply projected columns and candidate rows at the statement's snapshot, with pruning, deletes and the delta store |
| DuckDB | Run the local pipelines, allocate memory for operators, and manage their spill files |

dg passes a typed plan and batch sources to `fx`. The adapter
uses those sources through callbacks. dg owns the sm cursors,
so `fx` can build without PostgreSQL or sm1.

Determine eligibility from the bottom up during PostgreSQL
planning.

1. Offer a costed DuckDB path for a supported scan of a
   column store table.
2. Extend that path through a filter, aggregate, or join
   when each input has a DuckDB path and the operator and
   its expressions have verified translations.
3. Make a `CustomScan` for each DuckDB path the planner
   selects. PostgreSQL's executor runs the chosen plan.

For a join between a column store table and a row-store
table, PostgreSQL can run the colstore scan and its filter
in DuckDB. PostgreSQL runs the join. Use the existing
executor for writes and row locks.

Start with fixed-width integers and booleans, comparisons
with typed constants, null tests, and `COUNT(*)`. Add grouping
and an inner equijoin on integer keys. Resolve operators and
aggregates by PostgreSQL function identity. Keep expressions
with unverified casts, collations or error behavior in dg.
Keep scans with security quals in dg for the first prototype.

## 2. Feed visible rows to DuckDB

The public filter API gives row IDs and match bytes. The
batch source also needs projected values. Use sm's existing
row group scan logic and expose a cursor over its decoded
columns. Keep the batch contract independent of DuckDB.
[Column Store scans](../sm/COLSTORE.md#12-scans)

1. Open each source in the digres session at the statement's
   sm snapshot. Pass the attributes and candidate bounds.
2. Ask sm to select visible row group versions and prune
   those that cannot match.
3. Open the needed column groups. Use sm's validmap and
   delete markers to select the live rows.
4. Stream batches of live rows from the sealed groups through
   the table function. Apply translated predicates to each
   candidate.
5. Continue the stream with visible delta rows in batches of
   the same schema.
6. Close the source when the subtree ends. Release each
   retained batch before the session releases its snapshot.

A batch carries column views, null flags, and its live-row
selection. Keep the decoded group alive while DuckDB borrows
any view. Borrow the value buffers for compatible layouts.
Convert layouts that differ. Build DuckDB's validity mask
from ty flags and adapt dictionary codes when a batch uses
a dictionary.

Use bounds to reduce candidates. Count sm match bytes for the
direct baseline only when the filter is exact and covers the
full SQL predicate.
[Filter API](../sm/COLSTORE.md#122-the-filter)

## 3. Run the subtree under PostgreSQL

1. Store a typed description of the eligible subtree in the
   `CustomScan` plan. Carry relation identity, attributes,
   types, and the expressions selected by dg.
2. Resolve statement parameters and open sources at executor
   start. Give the bound inputs to the adapter.
3. Build the DuckDB plan through the pinned adapter. Control
   optimizer rewrites that can change observable semantics.
4. Pull DuckDB result chunks. Fill PostgreSQL slots using the
   planned types and null flags.
5. Reset inputs and parameters on rescan. On end or cancel,
   stop DuckDB and release its chunks before closing sm.

Keep one in-memory DuckDB instance in the server. Use a
connection per participating digres session. Start with
one DuckDB execution thread per query and no asynchronous
workers. Set memory and spill limits alongside the digres
budget. Keep spill files under the server's data directory.

If planning finds an unsupported subtree, use the existing
PostgreSQL path. Once execution begins, propagate errors
through dg with the expected SQLSTATE. Verify this for query
cancellation and sm read errors as well as SQL errors.
[Semantic cases][semantics]

## 4. Build and verify the prototype

1. **Prove the plan boundary.** Run a typed one-table filter
   and `COUNT(*)` through a `CustomScan`. Confirm that the
   selected input is an sm table function. Compare with the
   current path and with counting exact sm match bytes.
2. **Prove snapshot parity.** Compare the same scan with
   offload on and off. Include sealed rows, delta-only and
   mixed inputs, nulls, updates, deletes, and a seal or
   compaction during a read. Check READ COMMITTED and
   REPEATABLE READ, including an older snapshot.
3. **Add grouped aggregation.** Start with integer keys and
   `COUNT(*)`. Include null keys, empty input, and skew.
   Enable other aggregates only after matching PostgreSQL's
   result type, null rules, and overflow behavior.
4. **Add a two-table hash join.** Use same-type integer keys
   and an inner join. Check duplicates, null keys, and rows
   from the sealed and delta parts of each input. Lower the
   memory limit to force spill. Verify the same result.
5. **Exercise execution lifecycle.** Test prepared execution,
   rescans, cancellation, and fallback for an unsupported
   type or a row-store input. Check that errors and early
   termination release sm pins and DuckDB spill files.

Put batch parity and buffer lifetime tests in sm3 and
`rel`. Check expected rows independently where the two paths
share filtering or visibility code. Put SQL parity, fallback,
and lifecycle tests in `dg/test` and the PostgreSQL regression
port where applicable.

## 5. Decide from the measurements

Use the optimized build. Run the existing executor and the
DuckDB path on the same data and equivalent snapshots. Use
the exact-match count as a third baseline for filtered
counts. Measure elapsed time, bytes copied at each boundary,
peak process memory, and spill bytes. Include a concurrent
run to measure the memory cost under normal server load.

Define the workload and its query frequencies before
measuring coverage. Sum the baseline time spent in the plan
subtrees that can offload and pass parity checks. Count each
subtree's time once and weight it by query frequency. Divide
by total baseline colstore query time for the workload.
Compare that share with the 80% target. Report actual time
saved as a separate measure.

Use the spill join and grouped aggregate to decide whether
the adapter and dependency cost pay off. The cache ring and
remote fragments remain a separate design decision after
the local measurements.
[Fragment executor plan](FX_PLAN.md)

[semantics]:
  ../REPORT.md#5-where-duckdbs-answers-differ-from-postgresqls
