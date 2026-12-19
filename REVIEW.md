# Check-in review through `d7b68224`

Reviewed 13 commits on `main`, from `f5fac030` through
`d7b68224`. Each reproduction states the expected result.

## P1 — Strict decimal bounds drop matching delta rows

The scan clamps an out-of-range constant to the nearest
representable value and keeps the bound exclusive. The delta
filter then discards a row at that endpoint. Each query below
returned two rows from the column store and three from the row
store. [Bound conversion][decimal-bound] [Delta filter][delta]

```text
# Verify that strict bounds outside the column's range keep all matching rows.
# 1. Create the same numeric column in a row store and a column store.
row = create_table(storage=row, columns=[d: numeric(6,2)])
col = create_table(storage=columnar, columns=[d: numeric(6,2)])

# 2. Insert the two endpoints and zero into each table.
insert(row, [-9999.99, 0.00, 9999.99])
insert(col, [-9999.99, 0.00, 9999.99])
assert row_group_count(col) == 0

# 3. Check that each bound matches all three rows in both stores.
for predicate in ["d > '-10000.00'::numeric(7,2)",
                  "d < '10000.00'::numeric(7,2)"]:
    assert count(row, where=predicate) == 3
    assert count(col, where=predicate) == 3
```

## P2 — Long conjunctions fail on column stores

The scan builds a nested `AND` for each additional predicate.
A conjunction of 300 clauses exceeded the filter parser's
depth limit. The column store returned `lists are nested too
deeply`. The row store returned all three matching rows.
[Filter builder][conjunction]

```text
# Verify that filter pushdown accepts a 300-clause conjunction.
# 1. Create an int column in each storage format.
row = create_table(storage=row, columns=[x: int])
col = create_table(storage=columnar, columns=[x: int])

# 2. Give both tables three matching rows.
insert(row, [400, 401, 402])
insert(col, [400, 401, 402])

# 3. Run the same conjunction against both tables.
predicate = join(" AND ", [f"x >= {i}" for i in range(300)])
assert count(row, where=predicate) == 3
assert count(col, where=predicate) == 3
```

## P3 — A pin rewind leaves earlier attributes stale

`sm_pin_deform` documents that a rewind refills attributes
before `from`. The datum-backed path starts copying at
`from`. A rewind from attribute 1 left the sentinel value and
null flag at attribute 0. The tuple-backed path refilled both.
[Deform implementation][pin-deform] [API contract][pin-api]

```text
# Verify that a rewind refills earlier attributes in both scan modes.
# 1. Bulk load one row group whose first row starts with the integer 0.
table = create_table(storage=columnar, columns=[a: int, b: text])
bulk_load(table, [(i, "value") for i in range(row_group_rows(table))])

# 2. Open a fresh scan for each mode and read its first row.
for mode in [ref_with_tuple_bytes, ref_only]:
    scan = open_scan(table)
    ref = next_row(scan, mode=mode).ref
    assert scan_place(scan).rg_id != 0

    # 3. Deform two attributes to advance the pin to attribute 2.
    first_values, first_nulls = arrays(length=2)
    assert pin_deform(ref, 0, 2, first_values, first_nulls) == OK

    # 4. Rewind from attribute 1 into fresh arrays with sentinel values.
    values = [12345, 0]
    nulls = [true, true]
    assert pin_deform(ref, 1, 2, values, nulls) == OK

    # 5. Check that the rewind also refilled attribute 0.
    assert values[0] == first_values[0] == 0
    assert nulls[0] == first_nulls[0] == false
    close(scan)
```

## P3 — The benchmark succeeds after load failures

`colcursor.sh` ignores the exit status of both SQL load
commands. If the timing commands succeed, the script reports
results for missing data. With both loads forced to fail, it
printed a full timing table and exited 0.
[Benchmark setup][benchmark]

```text
# Verify that the benchmark stops when a load fails.
# 1. Stub the release server so initialization and startup succeed.
server_stub = release_server_stub(ready=true)

# 2. Stub psql to fail each load and return zero for a count query.
psql_stub = stub(show_debug_assertions="off", load_status=1, count=0)

# 3. Stub pgbench to succeed and print a latency if called.
pgbench_stub = stub(exit_status=0, stdout="latency average = 1.00 ms")

# 4. Run colcursor.sh against the stubs and check it stops at the load.
result = run_colcursor(server=server_stub, psql=psql_stub, pgbench=pgbench_stub)
assert result.exit_status != 0
assert pgbench_stub.calls == 0
```

## Verification

- The full debug storage suite passed, including all 150 MVCC
  scenarios in both modes and the `rel` suite.
- The debug digres build passed. All 48 comparisons in
  [`columnar_filter.sql`][sql-test] matched the expected output.
- Two SQL probes, a pin probe and a benchmark stub run
  reproduced the four findings above.

[decimal-bound]: dg/src/backend/access/sm/smstore.c#L886
[delta]: sm/sm3/src/colstore/filter.cc#L674
[conjunction]: sm/sm3/src/colstore/filter.cc#L1093
[pin-deform]: sm/sm3/src/table/pin.cc#L252
[pin-api]: sm/include/sm.h#L1954
[benchmark]: bench/colcursor.sh#L49
[sql-test]: dg/test/columnar_filter.sql
