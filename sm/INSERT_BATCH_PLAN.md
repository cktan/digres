# One RocksDB write for a row and its index entries

The design for [`ISSUE.md`](../ISSUE.md) §2.22, built on
2026-12-29. §7 has the measured result.

## 1. The problem

An insert into a table with 3 non-unique LSM indexes makes 4
RocksDB writes: the row, then each entry. Each write goes
through the write queue on its own, and takes 0.56 ms on the
mean at 64 clients
([profile](../bench/results/20261229-insert64.md)). Each entry
also costs an iterator `Seek`, in `latest_version()`, to check
that its key is free.

## 2. The idea

The row's write is already a `WriteBatch`, in `chain_write()`.
Put the non-unique entries into that batch.

Such an entry needs no check and no latch of its own:

- Its key holds the index's columns and the row's key. So only
  a writer of that row writes it. No one locks it either: a lock
  taken beside the insert could be missed (`sm1::put_t`).
- A writer of a row holds the row's latch while it writes. Then
  its uncommitted version of the row is the lock on the row,
  until the transaction ends.
- One batch is atomic. No one sees the row without its entries,
  or an entry without its row.

So one latch stays enough, and the rule that a thread holds one
latch at a time stands ([`LOCKMGR.md`](LOCKMGR.md) §3.5).

## 3. What goes into the batch

| Write | In the row's batch? |
| --- | --- |
| the row, in a chained row store table | yes, it is the batch |
| an entry of a non-unique LSM index | **yes** |
| the same, of an index that is being built | yes |
| an entry of a unique LSM index | no, as today |
| an entry of a B-tree index | no, it is a page write |
| TOAST chunks and the annex | no, as today |
| a column store table, or a table with no chain | no, as today |

- A unique entry's key does not hold the row's key. Two rows
  can want it, so it needs its own latch and check.
- An index that is being built needs no exception. The builder
  takes the row's lock before it adds an entry
  ([`INDEXBUILD.md`](INDEXBUILD.md) §2.3).

## 4. The changes

1. **sm1: take extra puts.** `chain_insert()` takes a list of
   (store, key, value) to write with the row.
2. **sm2: encode without writing.** `entry_of()` already makes
   an entry's key and value. Export it. `rel_insert()` takes a
   function that it calls with the row's key, before the write,
   to collect the entries.
3. **sm3: split the indexes.** `insert_row()` gives the
   non-unique LSM entries to that function. It adds all other
   entries after the row, as today.

`chain_write()` does these steps for an insert with entries:

1. Take the row's latch.
2. Check the row's key, as today.
3. Check the explicit locks of the row and of each entry. If one
   conflicts, release the latch, wait, and start again.
4. Put the row's version and each entry's version into one
   batch. Each gets its own `seq`: the row first.
5. Write the batch.
6. For each entry, do what `access_write()` does after its put:
   count its bytes, add an undo record, call `ssi_on_write()`.
7. Release the latch.

## 5. What stays the same

- **Savepoint rollback.** Each entry has its own undo record.
  Rollback goes newest first, so it removes the entries before
  the row, and the row stays locked until then.
- **SSI.** Each key still gets `ssi_on_write()` after its put.
- **Recovery.** One batch is one log record. A crash keeps all
  of it or none of it.
- **The other isolation checks.** They are on the row's key. A
  conflict on an entry's key means a conflict on its row.

## 6. What changes

- **No duplicate check for a non-unique entry.** Today sm1
  fails with a duplicate key if a live entry is there and the
  row is not. That can only be a damaged index. The new write
  replaces it without an error. A debug build keeps the read,
  as for `chain_insert_new()`.
- **Errors come earlier.** An entry that cannot be encoded now
  fails before the row is written.
- **The latch covers a larger write.** It already covers one
  RocksDB write.

## 7. Measured gain

The `idx3` insert, a primary key and 3 non-unique LSM indexes,
old and new release builds in turn on copies of one base
([results](../bench/results/20261229-insert-batch.md)).

| Clients | tps before | tps after | Change |
| --: | --: | --: | --: |
| 1 | 1588 | 1805 | +14% |
| 16 | 6426 | 9196 | +43% |
| 64 | 12283 | 16839 | +37% |

An insert now makes 1 RocksDB write before its commit, not 4,
and 1 iterator seek, not 4. The server's CPU for a transaction
at 64 clients fell from 185 µs to 107 µs.

The plan gives nothing to a table with a primary key alone, to
a unique index, or to an update or delete.

## 8. Other ways

- **Unique entries in the batch too.** Take the latches of all
  keys in a fixed order. This covers more indexes. It changes
  the one-latch rule, and needs a deadlock argument. Do it only
  if a unique index shows the cost.
- **Keep a transaction's writes until the commit.** Rejected.
  An uncommitted version is the row's lock, and a statement
  reads its own writes.
- **Change RocksDB's write options**, such as pipelined writes.
  This can make each write cheaper with no new code in sm. Not
  tried.

## 9. Tests and measures

1. **Rollback.** Abort, and roll back to a savepoint, after an
   insert with 3 entries. The row and the entries are gone.
2. **Reinsert.** Delete a row, then insert it again with the
   same key and values. The index finds it once.
3. **Conflicts.** Two sessions insert one primary key. One
   waits, then fails with a duplicate key. The row's check is
   unchanged, so the existing tests cover it.
4. **Index build.** Insert while an index is built. The built
   index matches the table. No new test: the existing ones run.
5. **Recovery.** `kill -9` under load. After the restart, each
   index matches the table. Run by hand, 3 times.
6. **Isolation scenarios.** They pass with no change.
7. **Count.** 1 RocksDB write before the commit, by probe.
8. **Speed.** The `idx3` insert of
   [`bench/rowstore/`](../bench/rowstore/README.md),
   at 1, 16 and 64 clients.
