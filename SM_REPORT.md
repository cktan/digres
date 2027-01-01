# SM_REPORT: remaining work in `sm/`

The follow-up at `485813cb` excluded sensitive and security
topics. [ISSUE.md](ISSUE.md) tracks ICU upgrades in 1.119,
costs in 2.9 and 2.33–2.42, API changes in 7.1–7.8 and tests
in 8.1–8.4.

## Correctness

- **ICU upgrades.** sm warns when a collation version changes.
  An index built with the old version can still miss rows or
  accept duplicate keys. Rebuild affected indexes before use.
  digres does not yet support ICU collations.
- **Index seeks.** A tree cursor allows a backward seek. An LSM
  cursor rejects it. If either index shortens a lower bound,
  callers must recheck the keys. The API does not report when
  it shortens the bound.

## Performance and memory

These costs need measurement before a change to a hot path.

- **Index drops.** `drop_index()` collects all the keys of an
  LSM index in memory before it erases them.
- **Shared locks.** DDL holds the catalog mutex across commit.
  All sequences share a mutex during lease writes. A column
  family drop holds the store map lock. `lock_wake()` wakes
  every waiting writer.
- **Row groups.** The sealer queues compaction after deletes
  reach a fifth of the configured row count. A group that fills
  its byte budget first can have fewer rows than that threshold.
  Cleanup starts a transaction for each old version.
- **Scans.** `rg_read_next()` visits every column for each row.
  `may_hold()` searches the column metadata twice per bound.
  Some catalog lookups still scan or copy a whole map.
- **Repeated work.** `ssi_read_range()` records duplicate ranges.
  `page_drop()` scans the buffer pool. The sealer keeps entries
  for dropped tables until it detaches.

## API

- Move test calls out of `sm.h`. Group the settings for opening
  a database and the arguments for creating tables and indexes.
  Remove the unused `group_commit_us` option.
- Unify column scans, row identifiers and return codes. Use
  enums for the options that take a letter.
- Let an index key name a collation. Expose the column in a
  `NOT NULL` error separately from the message.
- Support cancellation during `sm_checkpoint()`,
  `sm_tbl_compact()` and compaction in the transaction status
  sweep.

## Missing tests

- Add a DELETE case to the SERIALIZABLE write skew test.
  A temporary test passed on chained and versioned stores.
- Add direct sm2 tests for row and tree operations, including
  `rel_seal()`, `rel_read_batch()` and `idx_drop_tree()`.
- Test a disk error during a file set scan, a failed update
  after mixed `hold` settings and a failed truncate followed by
  a read through the same handle.
- Test `sm_rmdb()` while a session waits for an index build.
- Test compaction after deletes reach a fifth of the actual
  rows in a group that filled its byte budget first.
