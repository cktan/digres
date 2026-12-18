# Missing regression tests

Static review of recent changes on `main` through `0a4f148e`.

## Read a legacy debug chunk

The current test checks the writer limit and rejects a chunk
with 10,001 rows. The old reader also rejects that chunk.
[Chunk tests](ty/test/test_chunk.cc#L660)

1. Use the debug writer at `60fa0b37` to save a `TYCD` chunk
   with 1,025 `int4` values, each equal to 17.
2. Open the fixture with the current debug reader.
3. Verify that the reader returns all 1,025 values.

## Recheck annexed values after filtering

The current filter tests assert `exact=true`. The API also
returns candidates whose annexed values need a recheck.
[Filter API](sm/SM_API.md#L1448)

1. Load two distinct text values longer than 2,048 bytes into
   the same row group. Verify that both values use the annex.
2. Filter for one value. Verify that its `_id` is marked and
   the row group's batch reports `exact=false`.
3. Read and recheck the marked rows. Verify that only the
   requested `_id` matches.

## Reject an unknown operator with a nil operand

The `nil` branch skips operator validation and returns an empty
match set for an unknown operator.
[Predicate parsing](sm/rel/src/rel_ops.cc#L3419)

1. Create a column store table `t` with an `int4` column `x`.
2. Call `(scan-filter t [[:x :bogus nil]])`.
3. Verify that the call reports `scan-filter: no op bogus`.

## Restart lock_timeout for each wait

The server tests cover individual lock waits and statements
that run without waiting. A statement that waits twice tests
whether the timer restarts for its second wait.
[Server tests](dg/test/server.sh#L1457)

1. Use two sessions to lock two rows that a third session will
   update in a fixed order in one statement.
2. Start the update with `lock_timeout` enabled.
3. Release each lock before its wait reaches `lock_timeout`.
4. Verify that the update succeeds even though the two waits
   together exceed `lock_timeout`.
