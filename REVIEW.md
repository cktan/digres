# Check-in review through `5911e251`

Reviewed the three commits after `6708bf58` on `main`.

## P2 — Failed measurements report success

The `pgbench` pipeline sends errors to `sed`, which keeps
only the latency line. The script uses `sed`'s exit status
and continues with empty timing values. In an isolated
check, each `pgbench` call exited 2. The script exited 0
and printed a table with blank timings.
[Measurement pipeline](bench/colcursor.sh#L49)

## P2 — Concurrent runs share a data directory

All invocations use `bench/build/colcursor` for server data,
logs and query files. A second invocation removes this
directory on startup, even when it uses a different `PORT`.
It can remove the first server's data and logs while that
server is still running.
[Work directory and startup](bench/colcursor.sh#L27)

## Verification

- The debug build passed.
- All 17 focused sm3 filter tests passed.
- All 48 SQL comparisons with a row store copy passed.
- The decimal example produced the documented overflow and
  the expected result with the wider cast.

The recorded release timings were outside this verification.

---

# Check-in review through `921146cd`

Reviewed five check-ins from the preceding 48 hours, through
`921146cd` on `main`. Each test below gives the expected result.
The observations describe the result at the reviewed revision.

## P1 — A concurrent seal can hide rows from a filter

The filter lists row groups at open. It opens the delta cursor
after it processes that list. A `READ COMMITTED` filter can
therefore use a newer snapshot for the delta store. In the
reproduction, a seal moved eight rows between the two reads.
The filter returned zero rows. [Delta cursor][delta-cursor]

```text
# Verify that a seal after filter open preserves the reader's rows.
# 1. Put eight rows in the delta store and leave them unsealed.
table = create_column_store(row_group_rows=8, background_sealer=false)
ids = insert_and_commit(table, values=0..7)
assert row_group_count(table) == 0

# 2. Open a filter in a READ COMMITTED statement.
reader.begin(READ_COMMITTED)
reader.begin_statement()
filter = reader.open_filter(table, predicates=[])

# 3. Seal the rows in another session before the reader fetches a batch.
assert writer.seal_and_commit(table) == true

# 4. Check that the reader sees each original row once.
status, matches = drain(filter)
assert status == END_OF_SCAN
assert sorted(matches) == sorted(ids)
```

## P2 — A large integer `IN` list fails to compile

Each additional constant adds a nested `OR`. A list of 300
integers exceeds the evaluator's parser depth. Filter open
returned `lists are nested too deeply`.
[Program generation][program-generation]

```text
# Verify that a 300-element integer IN list can match rows.
# 1. Load one row group of eight integer values.
table = create_column_store(schema=[x: int4], row_group_rows=8)
ids = bulk_load_and_commit(table, values=0..7)

# 2. Open a filter with 300 distinct integer constants.
filter = open_filter(table, predicates=[x IN (0..299)])
assert filter.open_succeeded

# 3. Check that the filter returns all eight rows once.
status, matches = drain(filter)
assert status == END_OF_SCAN
assert sorted(matches) == sorted(ids)
```

## P2 — A filter can raise an error for a deleted row

The evaluator receives excluded rows through column flags.
A constant expression can run without reading those flags.
The filter applied its own row mask after evaluation. A scan
whose range contained only a deleted row raised division by
zero. [Batch evaluation][batch-evaluation]

```text
# Verify that the filter suppresses errors from excluded rows.
# 1. Seal one row group and delete one row in its interior.
table = create_column_store(schema=[x: int4], row_group_rows=8)
ids = bulk_load_and_commit(table, values=0..7)
deleted_id = ids[1]
delete_and_commit(table, deleted_id)

# 2. Open a program filter over the deleted row's ID alone.
program = "(fn [] (cmp.eq.i32.v (div.i32.v (splat.i32 1) "
          "(splat.i32 0)) (splat.i32 1)))"
filter = open_program_filter(table, program, columns=[],
                             first=deleted_id, last=deleted_id)

# 3. Check that the filter reports no error and returns no matches.
status, matches = drain(filter)
assert status == END_OF_SCAN
assert matches == []
```

## P2 — `scan-filter` treats a `nil` integer constant as zero

The `rel` driver discards the null flag when it converts a
predicate constant. With rows `0` and `1`, `x = nil` matched
the row with `0`. `x IN (nil, 1)` matched both rows.
[Predicate conversion][predicate-conversion]

```text
# Verify that nil predicate constants preserve NULL semantics.
# 1. Load two distinct integer values into a column store.
table = create_column_store(schema=[x: int4])
zero_id, one_id = load_and_commit(table, rows=[[0], [1]])

# 2. Check that equality with nil matches no row.
assert matched_ids(scan_filter(table, [[:x := nil]])) == []

# 3. Check that an IN list with nil matches only the listed value.
assert matched_ids(scan_filter(table, [[:x :in [nil 1]]])) == [one_id]
```

## P3 — The new reader rejects previously valid debug chunks

The read limit now follows the debug writer's 1,024-row limit.
The debug build at `60fa0b37` wrote and reopened a 1,025-row
chunk. The debug build at `921146cd` rejected the same bytes
with `chunk: too many rows`.
[Chunk reader][chunk-reader]

```text
# Verify that the debug reader can open a chunk from the old writer.
# 1. Write 1,025 rows with the old debug build and verify the file.
old = build_ty(revision="60fa0b37", debug=true)
path = scratch_directory / "legacy.chunk"
old.write_chunk(path, type=int4, values=[17] * 1025)
assert old.read_chunk(path) == [17] * 1025

# 2. Read the same file with the new debug build.
new = build_ty(revision_under_test, debug=true)
assert new.read_chunk(path) == [17] * 1025
```

## Verification

The five reproductions ran against `921146cd`. The debug `ty`
and `rel` suites and the focused `sm2` and `sm3` tests passed
at that revision. A server restart interrupted the earlier
full `sm3` run.

[delta-cursor]: sm/sm3/src/colstore/filter.cc#L502
[program-generation]: sm/sm3/src/colstore/filter.cc#L887
[batch-evaluation]: sm/sm3/src/colstore/filter.cc#L172
[predicate-conversion]: sm/rel/src/rel_ops.cc#L3388
[chunk-reader]: ty/src/chunk.cc#L1020
