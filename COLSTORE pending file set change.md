# Task: replace the open-time file sweep with pending file-set
  records, and drop the seal's savepoint

Read `sm/COLSTORE.md` first, then the code it points to
(`sm1/src/fileset.cc`, `sm1/src/gc.cc`,
`sm3/src/colstore/colstore.cc`, `sm3/src/colstore/sealer.cc`,
`sm3/src/table/table.cc`). Check every claim below against the real
code before changing anything. Where the code disagrees with this
brief, stop and tell me instead of guessing.

## Why

1. **The seal does not need a savepoint.** The whole seal is one transaction. If there are too few rows for a full RG, the seal aborts the transaction. At that point only uncommitted tombstones exist, so an abort is enough.
2. **The sweep at open is too expensive.** It lists every file and checks each `(rg_id, ver)` against RocksDB. A crash after the CG files are written but before the commit leaves orphan files, and today only the sweep finds them. Replace the sweep with a record that says which files may exist, so recovery reads a short list and never lists a directory.

## Change 1: remove the savepoint from the seal

- Remove the "set a savepoint" step.
- "Too few rows for a full RG" now aborts the seal's transaction. There is still no partial RG.
- Remove any rollback-to-savepoint code in the seal path. Leave user savepoint handling for table writes alone: that is a different case.

## Change 2: pending file-set records

### The record

- A new key per file set about to be written: `be64(rg_id) ‖ ver` after the relid. It is versioned like the other keys.
- Check which key class and prefix fit sm1's file-set code. `0x05` is the RG key class, so do not reuse it. Pick a free class and tell me which.
- The value holds the id of the transaction that will write the files, so recovery can tell whether that transaction is prepared.

### The seal, new order

1. Read the delta store's `_id`s and bytes. Below 10k rows and 128 MB, stop.
2. For each row until the RG is full: try X on its delta key (a held lock skips the row), erase it with a sealed tombstone, add the exact row the erase gave back to the RG in memory.
3. Too few rows for a full RG: abort. No partial RG.
4. Draw an `rg_id`. **In its own short transaction, put the pending key for `(rg_id, 0)` and commit it.** It must be a separate transaction. A key written in the seal's own transaction would be rolled back by the crash along with everything else.
5. Write the CG files of `(rg_id, 0)`, then fsync the files and the directories.
6. Put the RG key and a filter key for each CG.
7. Erase the TOAST chunks of the rows taken.
8. **Commit.** Tombstones, RG key, filter keys, TOAST erases **and the erase of the pending key** become visible together.

Because the pending key is erased in the same commit that makes the RG key visible, a pending key can survive only if its transaction did not commit.

### Abort without a crash

- Unlink the files from the transaction's file list, as today.
- Then erase the pending key in a new short transaction.
- If that step is lost to a crash, recovery handles it.

### The same pending record elsewhere

- **Bulk load:** pending key first, committed on its own, then files, then keys. Its commit erases the pending key. Its abort unlinks the files and erases the key.
- **RG compaction:** it writes `(rg_id, v+1)` under an existing `rg_id`. Record a pending key for `(rg_id, v+1)` before writing its files. The commit that puts `(rg_id, v+1)` and erases `(rg_id, v)` also erases the pending key.
- **Elimination** writes no files, so it needs nothing.

### Recovery at open (replaces the sweep)

For each pending key:

1. If its owning transaction is **prepared**, leave the files and the key alone. A prepared transaction keeps its files.
2. Otherwise unlink the files of `(rg_id, ver)`. Use the one known directory, `colstore/<storeid>/<rg_id % 64>/<rg_id / 16384>/`, and remove `<rg_id>.<ver>.*`. Do not rely on the table's current column list, since columns may have been dropped. Then erase the pending key.
3. A pending key next to a committed RG key for the same `(rg_id, ver)` must not exist. Assert it, and log it if it happens.

Remove the full directory sweep. Do not keep it as a fallback. If you think a fallback is needed, tell me why instead.

GC is unchanged. It still deletes a version's files once its erase is at or below the watermark.

## Docs to update in `sm/COLSTORE.md`

- The seal's steps: remove the savepoint step and renumber to the 8 steps above.
- The crash table, with the new step ranges:
  - steps 1 to 3: uncommitted tombstones only, nothing to clean;
  - steps 4 to 7: a pending key and CG files no committed key names; an abort unlinks the files and erases the key; after a crash, recovery reads the pending keys, unlinks their files and erases them;
  - after step 8: the new RG is durable, nothing to do.
- The key table: add "pending file sets".
- Every mention of the sweep at open: the seal's crash text, the "A crash is an abort" rule, the sm1 file-set description, the code map.
- Bulk load and RG compaction: the pending record.
- The rule "A file is durable before anything names it": add "Record the files as pending" before the write and fsync.

## Tests

Extend `sm3/test/test_colstore.cc` and the `rel` tests:

- Crash after step 4 (pending key, no files), after step 5 (files), and after step 7 (everything but the commit). Restart. The `<rg_id>.<ver>.*` files are gone, the pending key is gone, and a later seal draws a new `rg_id` and succeeds.
- Seal with too few rows aborts with no savepoint, leaves no pending key, no files and no tombstones.
- A clean abort at steps 5 to 7 unlinks the files and erases the pending key.
- A prepared transaction that wrote a bulk-load RG survives a restart with its files and pending key intact. After `COMMIT PREPARED` the pending key is gone. After `ROLLBACK PREPARED` the files are gone.
- RG compaction crashed between the file write and the commit leaves `(rg_id, v+1)` orphans that recovery removes, while `(rg_id, v)` stays intact.
- Recovery time depends on the number of pending keys, not on the number of files. Add a test or benchmark that opens a store with a large number of RGs and one pending key.

## Report back

Before finishing, tell me:

- which key class and value layout you chose for the pending key;
- every place the old sweep was called and what replaced it;
- anything in the code that disagreed with this brief.
