# COLSTORE: the Column Store

The Column Store is a second kind of table. It keeps a table's
rows column by column, in immutable files, and answers every
query with a scan. It has no primary key and no secondary index.
Each scan skips the parts of the table that its predicate cannot
match, from statistics kept in RocksDB.

A value past 2,048 bytes, up to 1 GB, is in the annex of its RG
version, and its CG holds an annex pointer to it
([`COLANNEX_PLAN.md`](COLANNEX_PLAN.md)). A row in an RG can be
longer than a tuple holds, 65,535 bytes (§12.3).
[`NEXT.md`](NEXT.md) lists the parts not built. §16 lists the
questions that are still open.

---

## 1. A worked example

Table `ev` is a column store table with three columns: `ts
timestamptz`, `kind text`, `amount int4`.

```sql
INSERT INTO ev VALUES (now(), 'click', 3);
    -- _id 1 is drawn. The row goes to the delta store, a
    -- keyless row store in RocksDB: delta key _id 1.

-- ... 9,999 more inserts: _id 2 .. 10000 ...
    -- The delta store now holds 10k rows: the seal runs.

-- The seal, a transaction of its own:
    -- 1. Erase delta rows 1 .. 10000 with sealed tombstones.
    -- 2. Write three CG files, one for each column, and the
    --    _id CG: RG 1, version 0. Fsync them.
    -- 3. Put the RG key of (RG 1, version 0): the files, and
    --    each CG's min, max, null count and more. Put a filter
    --    key for each CG, a bloom filter or an exact set, and
    --    a stats key for ANALYZE.
    -- 4. Commit.

UPDATE ev SET amount = 4 WHERE _id = 900;
    -- Row 900 is at place (RG 1, version 0, rno 899). Two
    -- writes:
    --   bit 899 of the deletes entry of (RG 1, version 0)
    --   a new version at delta key _id 900
    -- The row keeps _id 900.

DELETE FROM ev WHERE _id <= 2000;
    -- 1,999 more bits in the entry, written once, at the end of
    -- the statement; and the delta row 900 deleted. A fifth of
    -- the RG is dead. The sealer compacts RG 1 into version 1:
    -- its 8,000 live rows, renumbered from rno 0. A
    -- snapshot older than the compaction still reads version 0
    -- and its deletes entry.

SELECT sum(amount) FROM ev WHERE kind = 'view';
    -- 1. Read the RG keys at the snapshot: (RG 1, version 1).
    -- 2. 'view' is between kind's min and max. Read kind's
    --    filter key: 'view' is not in the exact set. Skip the
    --    RG. No file is read.
    -- 3. Scan the delta store.
```

---

## 2. Terms

| Term | Meaning |
| --- | --- |
| row group (RG) | a set of at most 10k rows, or 128 MB of values, of one table, sealed together; the unit of pruning and of a scan's batch |
| column group (CG) | the values of one column in one RG, as an array; one immutable file |
| delta store | the table's keyless row store in RocksDB; new rows and new versions of rows go there first |
| seal | the transaction that moves rows from the delta store into a new RG |
| sealed tombstone | the delta tombstone that the seal writes; a writer sees through it (§10.2) |
| file set | sm1's group of immutable files, named by one versioned key, of `(rg_id, ver)` (§4.5) |
| version | one of the four file sets of an RG: 0 from the seal or a bulk load, 1 to 3 from RG compaction; a snapshot sees one of them |
| `rg_id` | an RG's id, from a sequence of the table, never used again; 0 names no RG |
| `ver` | an RG's version, 0 to 3: 0 from the seal or a bulk load, 1 to 3 from RG compaction |
| `rno` | a row's position in a version; a new version renumbers its rows |
| place | `(rg_id, ver, rno)`: a row's name in a version of an RG; `rg_id` 0 for the delta store |
| dropped set (D) | the `rno`s of version 0 that a version does not hold, as a bitmap, in the version's RG key |
| deletes entry | the versioned key of a version, `(rg_id, ver)`, that says which of its rows are deleted: their count, and the validmap |
| validmap | a bitmap of a version's rows; bit `rno` set means the row is deleted |
| RG lock | a lock-table name of an RG, which a writer of its rows and the sealer's jobs hold X on |
| moved-in version | a delta row that elimination writes, from an RG; a writer sees through it (§11.3) |
| cleanup | the job that erases an old version's deletes entry, once no snapshot sees it |
| RG key | the versioned key that holds a version's metadata and the statistics of its CGs |
| filter key | the versioned key that holds one CG's bloom filter or exact set |
| stats key | the versioned key that holds what `ANALYZE` reads of a version: a sketch of each column and a few random rows |
| zonemap | a CG's statistics in the RG key: min, max, null count and flags |
| key bytes | a datum in its type's order-preserving key encoding (`type_t::key_encode`), of a varlena's payload past its header; memcmp order is SQL order |
| RG compaction | the rewrite of an RG with many dead rows into its next version |
| elimination | the move of an RG's live rows into the delta store, as moved-in versions |
| annex threshold | `col_max_value`, 2,048 bytes: a value longer than this, its header not counted, goes to the annex (§5.4) |
| annex | the long values of one RG version, in the files `<rg_id>.<ver>.annex.<n>` of its file set |
| annex file | one file of an annex, of 2^30 bytes at most; all but the last are exactly 2^30 |
| annex address | a 64-bit offset into an annex, as if its files were one: file n starts at n × 2^30 |
| record | what the annex holds for a value: CRC32C, 4 bytes little-endian, then the value's bytes |
| annex pointer | a varlena of 31 bytes, vartag `0x41`, that names a record (`sm2/VARLENA.md` §2) |
| full RG | an RG at 10k rows (`rg_max_rows`), at 128 MB in place (`rg_max_bytes`), or at 4 GB in all (`rg_max_total_bytes`), whichever comes first (§7) |
| in place | the bytes a row takes in its RG's CGs before encoding (`row_bytes`): 8 for its `_id`, and each non-null value's bytes; a value in TOAST counts at its length, and an annexed value as its 31-byte annex pointer |
| in all | the bytes in place, and each annexed value's length |
| sealer | sm3's worker thread of a catalog, which runs the seal, RG compaction, elimination and the cleanup (§10.4) |

[`COLANNEX_PLAN.md`](COLANNEX_PLAN.md) has the design of the
annex.

---

## 3. Decisions

| Decision | Choice | Section |
| --- | --- | --- |
| where a CG's bytes live | one immutable file for each CG, outside RocksDB; on a local file system, later in S3 with a local file cache | §4 |
| where metadata lives | RocksDB, in the table's one store, on local disk | §4 |
| the write path of small writes | the delta store, a keyless row store in RocksDB | §9 |
| the write path of a bulk load | RGs written directly in the statement's transaction; the rows past the last full RG go to the delta store | §9.2 |
| row identity | `_id`, drawn at insert, kept for the row's life, stored as a hidden CG | §8 |
| a lookup by `_id` | each RG's `_id` min and max, its `_id` filter, then its `_id` CG alone; no map from `_id` to `rg_id` | §8 |
| the TID that digres carries | `_id`; a write takes the row's place from the scan on it | §8 |
| locks | row locks on delta key `_id`; X on the RG for a writer of its rows, and for the sealer's jobs | §9.1 |
| isolation | READ COMMITTED and REPEATABLE READ; a SERIALIZABLE transaction that reads or writes a column store table fails | §9.1 |
| how digres makes one | `CREATE TABLE ev (...) WITH (storage = columnar)`; sm3's catalog records the kind | §3 |
| the executor | fx, in batches, for an aggregate of one column store table, or of a join of two, in the shapes that it takes; PostgreSQL's, a row at a time, for every other statement | §12.4 |
| `relpages` | the bytes of all CGs and of the delta store, divided by 8 KB | §7 |
| an update or delete of a row in an RG | a bit in the deletes entry of the row's newest version, plus a reinsert into the delta store for an update | §9 |
| deleted rows | one versioned entry for each version of an RG: a count and a bitmap. Writers of one RG wait for each other | §4.3, §9.1 |
| metadata keys | one RG key and one stats key for each version; one filter key for each CG | §4.3 |
| pruning statistics | in RocksDB and in each file | §6 |
| min and max | key bytes, cut to 32 bytes | §6.1 |
| dictionary | for each CG, sorted in key order | §5.2 |
| encodings | plain, dictionary, delta for sorted integers; zstd on each CG | §5 |
| long values | past 2,048 bytes, up to 1 GB, in the annex of the RG version; the CG holds an annex pointer | §5.4 |
| RG size | 10k rows, 128 MB of values in place, or 4 GB in all, whichever comes first | §7 |
| the seal | pessimistic; its tombstones are transparent to first-committer-wins | §10 |
| RG compaction | at 20% dead rows, the next version of the same RG, at most 3; then elimination, whose moved-in versions are transparent in the same way | §11 |

The constants (10k rows, 128 MB, 4 GB, 2,048 bytes, 32 bytes, 4 KB,
20%, 50%) may change. An RG key records the real sizes of its
CGs, so a change of a constant does not make an existing file
wrong. A debug build has smaller RGs and annex files, 1k rows, 1
MB in place, 16 MB in all and 4 MB files:
[`BUILDING.md`](../BUILDING.md#limits-of-a-debug-build) lists
each limit of both builds. A test can give a catalog smaller RGs
(`sm3::cat_set_rg_rows`, `sm3::cat_set_rg_bytes`,
`sm3::cat_set_rg_total_bytes`), so that a seal, an RG compaction
and an elimination come after a few hundred rows. The 20% and
50% are of the RG size set.

**Which level owns each part:**

| Part | Level | Why |
| --- | --- | --- |
| the sealed tombstone, and the moved-in version's rule in first-committer-wins | sm1 | rules of the write path; sm1 knows no table |
| file sets: the file I/O of CGs, their key class, their GC and their pending keys; later S3 and the local file cache | sm1, beside the Buffer Manager | sm1 owns the I/O of every byte, the order of fsync and RG key, and GC (§4.5) |
| the CG file format, the encodings, the dictionary, the zonemap and the filter, and the pruning test on key bytes | sm2 | they need types and their key encodings; the pruning test compares key bytes and knows no type |
| the RG keys, the seal, RG compaction, elimination, the cleanup, the scan, the lookup by `_id`, and the locks of §9.1 | sm3 | they need the table, its columns and predicates, as the `tbl_*` calls of a row store table do |

---

## 4. Where bytes live

### 4.1 Files

- **One file for each CG.** A file is written once and never
  changed, renamed, appended to or overwritten.
- **A file's path is
  `colstore/<storeid>/<rg_id % 64>/<rg_id / 16384>/<rg_id>.<ver>.<name>`**,
  under the RocksDB directory of the database, or of the
  temporary instance for a temporary table.
  `<name>` is the column's attnum in the Catalog of sm3, which a
  column keeps for good, and which a dropped column does not
  give back ([`CATALOG.md`](CATALOG.md)). The `_id` CG's name is
  `id`.
  `rg_id`s come from a sequence of the table and are never used
  again, and each version of an RG has its own `ver`. So a path
  is unique for the life of the database. S3's keys will
  take the same path.
- **A CG is never replaced under its `(rg_id, ver)`.** RG
  compaction writes every CG of the next version, under the next
  `ver` (§11.2). So an RG key is put once and erased once.
- **Directories grow with the table, and no file moves.** The
  first level, `rg_id % 64`, spreads consecutive RGs over 64
  directories, so a seal or a scan spreads its load, as S3's
  limits of requests are by key prefix. The second level,
  `rg_id / 16384`, is a range of `rg_id`: a new one starts every
  16,384 RGs. So a directory holds at most 256 RGs, with their
  versions: at most about 31k files for 30 columns, about 7,700
  at version 0. A path stays a function of `(rg_id, ver)`, as a
  move of files would need a rename, which S3 does not have.
  `DROP TABLE` removes the store's directory tree.
- **A file is durable before anything refers to it.** The writer
  first records the file set as pending (§13). It then syncs each
  file (`fdatasync`). The put of the RG key that names the files
  first syncs their directory, once for the set. A new directory
  is synced in its parent, up to the database's directory, once
  for each directory while the database is open. A temporary
  store syncs nothing: a crash takes its instance.
- **A file holds no transaction state.** It has no xid and no
  version. Its RG key decides which snapshots see it.
- **An RG version's long values are in its annex files**,
  `<rg_id>.<ver>.annex.<n>`, in the same directory. An annex file
  is appended to (`sm1::fileset_append`) until its file set key
  is put, which syncs it; it never changes after
  ([`COLANNEX_PLAN.md`](COLANNEX_PLAN.md) §5). A version with no
  long value has none.

### 4.2 S3 and the local file cache

Files will move to S3. Local disk then holds a cache of them.

- **A cached file never becomes stale**, as a file never
  changes. The cache needs eviction and no invalidation.
- **RocksDB stays on local disk**: the delta store, the deletes
  entries, the RG keys and the filter keys. A decision about
  commit, visibility or GC never needs an S3 listing.
- **A scan reads S3 only for a CG that it must read.** Every
  statistic that prunes is in RocksDB (§6).
- **The cache's size, its eviction and its read-through from S3
  are decided with the work on S3.** On a local file system the
  files are the data, and nothing is cached.

### 4.3 Keys in the table's store

A column store table has one sm1 store, as every table has
([`CATALOG.md`](CATALOG.md) §2). It has no indexes, so it uses
the relids of indexes for its own keys. Its RG keys are file
set keys of sm1 (§4.5), in a key class of their own. `ver` is
one byte:

| Class or relid | What | Key in RocksDB | Kind |
| --- | --- | --- | --- |
| relid `0x0001` | delta rows | `0x01 ‖ 0x0001 ‖ be64(_id)` | chained: the keyless row store as it is |
| relid `0x0003` | deletes entries | `0x00 ‖ 0x0003 ‖ be64(rg_id) ‖ ver ‖ ~wts ‖ ~seq` | versioned |
| relid `0x0004` | filter keys | `0x00 ‖ 0x0004 ‖ be64(rg_id) ‖ ver ‖ be16(attnum + 1) ‖ ~wts ‖ ~seq`; the `_id` CG's is 0 | versioned |
| relid `0x0005` | RG lock names | `0x00 ‖ 0x0005 ‖ be64(rg_id)`; never written | a lock-table name only |
| relid `0x0006` | stats keys | `0x00 ‖ 0x0006 ‖ be64(rg_id) ‖ ver ‖ ~wts ‖ ~seq` | versioned |
| relid `0xFFFF` | TOAST of delta rows | as in a row store table | versioned |
| class `0x05` | RG keys: sm1's file set keys | `0x05 ‖ be64(rg_id) ‖ ver ‖ ~wts ‖ ~seq` | versioned, of sm1's file set class |
| class `0x06` | pending file sets: sm1's | `0x06 ‖ be64(rg_id) ‖ ver`; the value is `be64(xid)` of the writer | unversioned (§13) |

- **RG keys, filter keys and stats keys are apart**, so a scan of
  RG keys reads no other.
- **The class is `0x05`, past the pages' `0x04`.** sm1 takes
  every key below `0x04` for a row version: a store's emptiness
  and a rollback's range delete of a load both use that range. A
  file set key must stay out of it.
- **A snapshot's set of RGs is a scan of class `0x05` at the
  snapshot.** It needs no visibility rule of its own.
- **An RG key, its filter keys and its stats key are put once and
  erased once.** The seal, a bulk load or RG compaction puts them. RG
  compaction or elimination erases them. Nothing changes them
  between.
  `TRUNCATE` and `DROP TABLE` erase no key: the table's old
  store goes, with its directory of files (§14).
- **A deletes entry names its version.** A version renumbers its
  rows: `rno` 899 of version 1 is not `rno` 899 of version 0. A
  scan of a version reads the entry of its own `(rg_id, ver)`
  alone.
- **The value of a deletes entry** is a format byte, 1, the be32
  count of the rows deleted, and the validmap. Bit `rno % 8` of
  its byte `rno / 8` is row `rno`'s. It is as long as its last
  bit set needs, at most 1,250 bytes for 10k rows. A version with
  no entry has no row deleted. A reader of the count alone
  decodes no bit.
- **A reader makes a byte of each bit** (`validmap_flags()`):
  `TY_VEC_NOTVALID` for a deleted row, else 0, as the flags of
  ty's vectors are.
- **The RG lock's key is a lock-table name only**
  (`sm1::lock_row` with relid `0x0005`). One name covers every
  version of the RG. No key of data has this name, so a lock on
  it waits for no writer of a key.
- **The newest version of an RG** is the one RG key of its
  versions that is live at the newest state. No key means the RG
  is eliminated.

### 4.4 The value of an RG key

| Field | For each |
| --- | --- |
| format version | RG |
| row count | RG |
| `_id` min and max | RG |
| version 0's row count, and the dropped set D, a bitmap of it | RG, in versions 1 to 3 |
| the count of CGs | RG |
| attnum | CG |
| file size | CG |
| CRC32C of the file | CG |
| zonemap (§6.1) | CG |
| the bytes of its annex's files | RG |

The encoding of a CG is in the CG file's tail (§5.3), not in the
RG key.

The value is about 50 bytes for each column. A table of 30
columns has RG keys of about 1.5 KB.

A scan decodes the zonemaps of the columns that it reads or has a
bound on, and skips the others (`rg_meta_decode`): to decode every
zonemap of a wide table costs more than to read its RG keys.

### 4.5 File sets

A file set is sm1's: a group of immutable files, and the
versioned key that names them. sm1 names a file set by
`(rg_id, ver)`, `ver` 0 to 3 (`sm1::fileset_last_ver`), and
knows nothing else of an RG. A version of an RG of sm3 is one
file set, and `sm1::fileset_put` takes a `(rg_id, ver)` once. An
RG has at most four versions: 0 from the seal or a bulk load, 1
to 3 from RG compaction (§11.2). The RG key's value
(§4.4) is the file set's payload, which sm1 does not read.

sm1 does the whole life of a file:

1. Record the file set as pending: put its key of class `0x06`,
   synced, before its first file is made (§13).
2. Write the files of a file set, and fsync them.
3. Fsync their directory, once, and put the file set key in the
   caller's transaction, with the payload.
4. Erase the pending key when the transaction ends: after its
   commit, or after an abort or a rollback to a savepoint has
   unlinked the files, from the transaction's list (§13). The
   erase comes before the transaction's locks go. They keep a
   drop of the store waiting, and a write to a dropped column
   family fails every later write of the database.
5. Erase the file set key in the caller's transaction.
6. Delete the files in GC, when no version of the key is
   committed and visible to a snapshot, or prepared (§13).
7. At open, read the pending keys of each store, and unlink the
   files of each whose file set has no committed or prepared
   put (§13).

- **sm3 never uses a file path.** It reads a CG through sm1, by
  `(rg_id, ver)` and the file's name (`id`, `3`).
- **S3 and the local file cache are sm1's too.** The levels
  above see no change when files move to S3.
- **The key class is sm1's, so the compaction filter and the GC
  worker know it.** They need no code of sm3.

---

## 5. A CG file

### 5.1 Encodings

| Encoding | For |
| --- | --- |
| plain | every type; the fallback |
| dictionary | where it is smaller than plain (§5.2) |
| delta, bit-packed | `int2`, `int4` and `int8` in ascending order, with no null: the `_id` CG of a sealed or loaded RG |

**A CG holds every value of its column, or an annex pointer for
one past 2,048 bytes (§5.4), and no TOAST pointer.** A CG with an
annex pointer has plain encoding: each pointer is distinct, and
key order needs the values.

After the encoding, the CG is compressed with zstd. The tail
tags the encoding, so a new encoding does not change the format
of an existing file.

The rows of an RG that `rewrite_table` wrote (§9.2) may not be in
`_id` order, so its `_id` CG then gets plain encoding.

### 5.2 The dictionary

- **Each CG has its own dictionary**, in the file. It never
  changes, and it needs no MVCC, no lock and no GC.
- **The dictionary holds datums, sorted in key order.** The codes
  keep the order of the values.
- **The values are bit-packed codes.**
- **A code read is a `uint16_t`.** The writer builds a chunk of
  up to `TY_CHUNK_ITEM_MAX` rows, which is also `rg_max_rows`.
  That is 10,000 rows in release builds and 1,024 in debug
  builds. The reader accepts up to `TY_CHUNK_READ_MAX` rows
  with its build's magic. The dictionary has at most one
  entry per row.
- **The writer of the CG chooses.** It uses a dictionary if the
  dictionary and its codes are smaller than plain.
- **A read decodes it into arrays**, of values and of codes
  (§5.5). digres evaluates a predicate on each row's datums. The
  filter tests a bound on the codes (§12.2).

### 5.3 The layout of a file

A CG file is a chunk of ty
([`../ty/DESIGN.md`](../ty/DESIGN.md) section 27). It holds, in
this order (`../ty/src/chunk.cc`):

1. The body, compressed with zstd: the encoding, the row count,
   a byte that says whether flag bytes follow, a flag byte for
   each row if a row is null, then the values as the encoding
   lays them out, the dictionary first in a CG with one (§5.1,
   §5.2). A flag byte is 2 for a null, as ty's `TY_VEC_NULL`, and
   0 for a value, so a read takes it as it is. A varlena value
   has a 4-byte length before it. A value of a fixed type is its
   bytes alone, and the value of a null row is zeros.
2. The zonemap (§6.1).
3. No filter. A file of an older build has a copy of its filter
   here, which a read passes over. The filter key holds the one
   that prunes (§6.3).
4. A tail of 38 bytes: a magic number, a format number, the
   encoding, a flags byte (0), the row count, four sizes (the
   compressed body, the body before compression, the zonemap and
   the filter, 0 now), the CRC32C of the file before it, and the magic
   number again.

- **The magic number tells the build.** It is `TYC1` from a
  release build and `TYCD` from a debug build, whose limits are
  smaller ([`BUILDING.md`](../BUILDING.md#limits-of-a-debug-build)).
  Each build refuses the other's file with `SM_ERR_CORRUPT`. An
  annex file has the same kind of magic number in its header.

- **A file describes itself without RocksDB.** The tail is read
  with one small read, or one ranged GET from S3.
- **The RG key also holds each file's CRC32C** (§4.4). RocksDB
  is the authority, so the key says what the file must be.
- **Each read of a CG checks it**, from disk now, from S3
  later. sm1's `fileset_read` checks no CRC32C; it fails with
  `SM_ERR_CORRUPT` for a missing file, or one shorter than the
  range read. Its callers check the bytes:
  - sm3 compares the file's size and CRC32C with the RG key's.
  - sm2's `cg_open` checks the tail's CRC32C.

  It costs one pass at memory speed, which is far less than
  zstd's decompression.
- **A mismatch fails the scan** with a data corruption error.
  Nothing repairs the file.
- **An upload to S3 carries the same CRC32C** in S3's checksum
  header, `x-amz-checksum-crc32c`, so S3 checks the upload from
  end to end.

### 5.4 Long values: the annex

**A value past 2,048 bytes, up to 1 GB, goes to the annex of its
RG version, and its CG holds an annex pointer to it**
([`COLANNEX_PLAN.md`](COLANNEX_PLAN.md)). A value of 2,048 bytes
or less is in place (`col_max_value` in
`sm3/src/colstore/colstore.h`).

- **`rg_build_add` annexes a value as the RG is built**, at the
  seal, a bulk load, RG compaction and `rewrite_table`. It reads a
  TOAST pointer or an annex pointer back first, so RG compaction
  copies each live value into the next version's annex. The
  annex's records are written end to end by `sm2::annex_add`
  (`sm2/src/col/annex.cc`), through `sm1::fileset_append`.
- **The first row of a new RG draws its `rg_id`**, as an annex
  pointer names it. RG compaction names its next version at its
  start.
- **A delta row never holds an annex pointer.** An insert, an
  update, an update of a row of an RG, and elimination read an
  annex pointer they are given, and write its value. The delta
  store keeps a row past 2,000 bytes in TOAST, as a row store
  table does.
- **A bulk load's rows past its last RG go to the delta store**
  (`rg_build_to_delta`), their annexed values read back. Their
  annex is never put, and the commit unlinks it (§13).
- **A read of an annex pointer checks its record's CRC32C**
  (`sm3::tbl_fetch`, `sm_tbl_fetch`, `sm_toast_fetch`). digres
  reads it as a TOAST pointer: its vartag `0x41` is one of sm's
  ([`../dg/WORKNOTE.md`](../dg/WORKNOTE.md) step 474).
- **`ADD COLUMN` keeps the limit of 2,048 bytes for its missing
  value** (`sm3/src/ddl/ddl.cc`): an RG with no CG of the column
  gives the value to every row, in place in the tuple.
- **A row of many values in place can pass 64 KB**, the most an
  sm2 tuple holds. A scan, a write and a lock of it read its
  datums, and form no tuple (§12.3).

### 5.5 A CG in memory

`cg_open` decodes a CG into arrays, and `cg_vec` hands them out
([`COLDECODE_PLAN.md`](COLDECODE_PLAN.md)). They are what ty's
vector operations read ([`../ty/DESIGN.md`](../ty/DESIGN.md)
§21). `cg_get` gives one row's datum from them, for a scan that
goes row by row.

| Array | What it holds |
| --- | --- |
| `values`, flat | a value a row: a fixed type's bytes, or the address of a varlena |
| `values`, dictionary | each distinct value once |
| `codes` | a dictionary alone: row i is `values[codes[i]]`, a `uint16_t` |
| `flags` | a flag byte a row; none if no row is null |

- **Plain and delta are flat.** A dictionary stays one: an
  executor may work on its codes.
- **A varlena stays in the body**, which zstd wrote. Only one
  with a 4-byte header that is not aligned to 4 moves, left over
  its length.
- **A null row's value can be read**: zero bytes, an empty
  varlena, or a code of the dictionary. It means nothing.
- **A bad file fails with `SM_ERR_CORRUPT`**, also one whose
  CRC32C is right: each length, each varlena's header, each code
  and each flag byte is checked.

---

## 6. Statistics and pruning

### 6.1 The zonemap of a CG

| Statistic | Encoding | Prunes |
| --- | --- | --- |
| min, max | key bytes; finite values only for the types of `has_nan` and `has_*_inf` | `=`, `<`, `<=`, `>`, `>=`, `BETWEEN`, `IN` |
| `min_cut`, `max_cut` | bits: min, or max, cut to 32 bytes; a cut min is still a lower bound; a cut max compares as its prefix's successor | keeps a long `text` from making the RG key large |
| null count | `uint32`; has-null is `> 0`, all-null is `= row count` | `IS NULL`, `IS NOT NULL`, every strict predicate on an all-null CG |
| distinct count | `uint32`, exact when the CG is written | nothing prunes by it |
| `has_nan` | bit; `float4`, `float8` | `x = 'NaN'`, `x <> 'NaN'`, and ranges with finite min and max |
| `has_pos_inf`, `has_neg_inf` | bits; the types of `has_nan`, and `date`, `timestamp`, `timestamptz`, `interval` | `x = 'infinity'`, and ranges with finite min and max |
| special row counts | three `uint32`: the rows that are NaN, infinity and minus infinity; written only when one is not 0; 0 under a set flag is a CG of the old build, unknown | nothing prunes by them |
| `sorted` | bit: the CG is in ascending key order; clear in a CG with an annex pointer | nothing reads it yet |
| collation version | for each collated column | turns off pruning by value for a CG whose version is not the column's |

These follow and need no field:

- **A CG of one value** has `min = max` and a null count of 0.
- **A string type has no NaN and no infinity.** Its `in` takes
  any text, so `'NaN'` and `'Infinity'` are values as any other,
  in min and max (`has_specials` in `sm2/src/col/cg.cc`).
- **`count(*)` of an RG** is its row count less the
  count of its deletes entry.
- **An annexed value's key is cut to 32 bytes** in min and max,
  from the whole value when it is written (`sm2::cg_annex_key`).
  Cutting keeps order, so a cut min is still a lower bound; a min
  or max an annexed key sets is marked cut. The distinct count of
  a CG with an annex pointer counts the keys' hashes.

### 6.2 The rules of pruning

- **A range test with NaN and infinity.** In sm2's key order,
  NaN is above `+infinity`, as in PostgreSQL. So `x > c` can
  skip a CG if and only if `max <= c`, `has_nan` is clear and
  `has_pos_inf` is clear. The other comparisons follow by
  symmetry.
- **A collation version that is not the column's turns off
  pruning by value for the CG** (`sm2::cg_may_match`). The min
  and max of `text` begin with the collation's sort key, and a
  new ICU version can change it. Without this rule, a scan would
  skip rows that match. The null count still prunes.

### 6.3 The filter of a CG

Each CG has one filter key: an exact set, a bloom filter, or
none, for a CG of nulls alone, which no equality matches.

- **Every value is in the filter**, by its key. A `char(n)` key
  leaves out the trailing spaces, so `'a'` padded to 2,000 bytes
  has the key `'a'`, which an equality on `'a'` finds.
- **An exact set** when the key bytes of the CG's distinct
  values total 4 KB or less: a sorted list of those key bytes,
  apart from any dictionary. It answers `=` and `IN` with no
  false positive.
- **A bloom filter** otherwise: 20 bits for each distinct value,
  for 0.03% false positives, with 6 probes. Each value of an
  `IN` list is a chance of a false positive: a list of 100
  passes 3% of the RGs that hold none of them. The hash of the
  key bytes is FNV-1a, then the finalizer of splitmix64; it is
  part of the format. At 10k rows the filter is at most 25 KB. A
  filter holds its count of bits and of probes, so an older one,
  of 10 bits and 7 probes, is read as it is.
- **The filter is stored once**, in its key. The CG file does not
  hold it (§5.3). It can be made again from the CG's values.
- **Under a non-deterministic collation, equal strings share a
  key**: the key is the sort key alone, with no original string
  after it. So `'a' = 'A'` under a case-insensitive collation
  hashes the same.
- **A CG with an annex pointer has a bloom filter** of the hashes
  of its values' whole keys, the caller's for an annexed value
  (`ty_chunk_key_hash`), as a cut key cannot be in an exact set.
- **Every column has a filter.** There is no option and no GUC.

### 6.4 The stats key of an RG

Each version of an RG has one stats key, for `ANALYZE` (§12.1).
No scan reads it. It holds, with a format version:

| Field | For each |
| --- | --- |
| `be16(attnum)`, `be16(length)`, the sketch | CG but the `_id` CG |
| `be32(rno)`, `be32(length)`, the row's values | stored row |
| `be16(length)` and the bytes, or `0xffff` for null | value of a stored row, by column |

- **A sketch is a HyperLogLog** of 1,024 registers over the CG's
  distinct keys, with the hash that the filter takes (§6.3). ty
  makes it with the chunk, and packs it in at most 641 bytes.
  The sketches of many RGs merge, and a value in many of them
  counts once. An annexed value has the hash of its whole key, so
  equal long values count once.
- **A full RG stores 30 rows** (`rg_stats_rows`), drawn at random
  when it is written. An RG of fewer rows stores its share, and
  at least one row. A share that is not whole is rounded up as
  often as its fraction says, so small RGs do not count for more
  than their rows. A stored row is its values as the CGs hold
  them, not a tuple, so it has no limit for the row's bytes. A
  long value is its annex pointer.
- **The seal, a bulk load and RG compaction put it**, with the RG
  key. RG compaction and elimination erase it.

The reasons, the costs and what was rejected are in
[`COLSTATS_PLAN.md`](COLSTATS_PLAN.md).

---

## 7. The size of an RG

**An RG is full at 10k rows, at 128 MB of values in place, or at
4 GB in all, whichever comes first** (`rg_max_rows`,
`rg_max_bytes`, `rg_max_total_bytes` in
`sm3/src/colstore/colstore.h`). The seal and a bulk load make
only full RGs:

- The seal takes a full RG, or undoes itself (§10.1).
- A bulk load writes full RGs, and sends the rows past the last
  one to the delta store (§9.2).

Only RG compaction makes a version of fewer rows: the live rows
of the version that it rewrites (§11.2).

- **The bytes of a row are what its CGs hold before encoding**
  (`row_bytes`): 8 for its `_id`, and each non-null value's
  bytes, a varlena with its header. A value in TOAST counts as
  the value, not as its pointer.
- **The in-place count does not count a string longer than 2,048
  bytes.** It counts as its 31-byte annex pointer, and only the
  limit of 4 GB in all counts its length
  ([`COLANNEX_PLAN.md`](COLANNEX_PLAN.md) §6.1). That limit
  bounds the delta store's TOAST before a seal, one RG's annex,
  and how long one seal holds its row locks. `row_bytes` gives
  both counts, and so do the commit's counts toward the seal.
- **The bytes bound the memory of the seal and of a bulk load**,
  which build the whole RG in memory. Without them, an RG of
  wide rows, 10k rows of up to 64 KB, would take 640 MB.
- **An RG of wide rows holds fewer rows.** Rows of 6.4 KB or more
  in place make RGs of fewer than 10k rows. One row is at most
  about 3.2 MB in place, so an RG has at least about 40 rows.
- **An RG is a scan's unit**, as a page is to PostgreSQL's
  `heapgetpage()`: a scan reads an RG and applies its deletes
  entry.
- **An RG is not a page of the cost model.** It holds 10k rows,
  and a page of PostgreSQL holds about 100. Counted as pages,
  RGs would make a scan look 100 times cheaper than it is, and
  a nested loop over the table look almost free. So `relpages`
  is the bytes of all the CGs and of the delta store, divided
  by 8 KB. `reltuples` is the count of `ANALYZE`: the row counts
  of the RG keys, less their dead rows, plus the delta store's
  rows. After writes, the planner adds the row counts of the RG
  keys now and a limit on the delta store's rows
  ([`../dg/STATISTICS.md`](../dg/STATISTICS.md#22-a-tables-size-live-bytes-scaled-rows)
  §2.2). Neither needs a CG file read.
- **The cost of a sequential scan does not see the projection.**
  A scan of 2 of 30 columns costs as a scan of all of them. The
  cost of an aggregate on fx does see it
  ([`../fx/FX_DESIGN.md`](../fx/FX_DESIGN.md#rows-and-cost) §9).

---

## 8. Row identity

- **A row's name is its `_id`**, a 64-bit number from the
  table's `_id` sequence, as in a keyless row store table
  ([`ROWSTORE.md`](ROWSTORE.md) §2.3).
- **An update keeps the `_id`.** So "the newest version of
  `_id` 900" is one question with one answer, wherever the row
  is.
- **Each RG stores its rows' `_id`s as a hidden CG.** It is
  sorted and delta-encoded in an RG of the seal or a bulk load,
  and RG compaction keeps its order. In an RG that
  `rewrite_table` wrote (§9.2), it may not be sorted, and is
  plain.
- **The `_id` CG is like any other CG.** It has a zonemap and a
  filter key (§6), and nothing more. There is no map from `_id`
  to `rg_id`. A batch scan, which fx reads, gives no `_id`: it
  does not read the `_id` CG, and takes the row count from the RG
  key.
- **The `_id` ranges of RGs can overlap.** An updated row has a
  dead copy in an old RG, and a later seal puts its new version
  into a new RG. The deletes entries decide which copy is
  live.
- **A row's place is its position in a version**, `(rg_id, ver,
  rno)`. It is not stable: RG compaction renumbers a version's
  rows, and elimination moves them into the delta store. The
  `_id` is stable, and names the row for its life.

A lookup of `_id` `n` (`col_lookup`) reads the CGs of the
version that holds the row live, and of no other version but
its `_id` CG:

1. Read the delta key `n`.
2. Read the RG keys at the snapshot.
3. Skip each RG whose `_id` min and max do not hold `n`.
4. Read its `_id` filter key, and skip the version if the filter
   does not hold `n`.
5. Read its `_id` CG alone. Find `n` by a binary search if the
   CG is sorted, else by a walk row by row. No `n`: skip the
   version.
6. Read the version's deletes entry. The bit of `n`'s `rno` is
   a dead copy: skip the version.
7. The row is live here. For a read of the row (`col_read`), read
   the other CGs of the version, and decode the row at `rno`.

- **Steps 1 to 4 and 6 read RocksDB alone.** An RG that holds
  only a dead copy costs its `_id` CG and one read of RocksDB.
- **The read of the RG keys reads every RG key**, so a lookup
  still costs in proportion to the RGs of the table.
- **A CG is read and decoded whole**, for the one row it gives.

**digres carries the `_id` alone**, as for a keyless row store
table. A write takes the row's place from the scan instead:

1. If the scan that read the row is still on it, the write names
   the row `(place, _id)`, with the scan's place
   (`sm_row_scan_place`): no lookup. A plain `UPDATE ... WHERE`
   or `DELETE ... WHERE` is so.
2. Else, as after a join, a sort or a TID scan, the write names
   the row by its `_id`, and sm reads the delta key `n`. If the
   delta store has no version of it, or a seal's tombstone, sm
   takes the row's lock, then looks up the row's place as above,
   at the newest committed state (`col_find_latest`). An
   elimination only tries the lock, and gives up on it if it is
   held. So a row found in an RG stays there, and the old row
   that sm reads there for the write is the one it writes. No row
   there may be a row that an elimination moved back into the
   delta store before the lock: the delta key is read at the
   newest state, and a live row there is written again
   (`moved_back`). Else, of
   a row the transaction sees, it is a row changed since:
   `SM_ERR_CONFLICT` above READ COMMITTED, and `SM_ERR_NOTFOUND`
   at it.
3. A follow after `SM_ERR_SEALED` is a lookup too.

- **The place's `rg_id` is 0 for a row in the delta store.**
- **The place is the one the scan's snapshot sees.** The write
  maps it to the newest version (§8.1, §9).
- **A read by `_id` is the same**: the delta store, then the
  lookup, at the snapshot, or newest for `sm_tbl_read_latest`. A
  seal's tombstone, read newest (`SM_ERR_SEALED`), sends the read to
  the lookup too.
- **A row lock is on the delta key `_id`** wherever the row is
  (§9.1), so it needs no place, and a renumbering moves no lock.

| Call | What |
| --- | --- |
| `sm_row_place_t sm_row_scan_place(const sm_row_scan_t*)` | the place of the row the scan handed out last |
| `int sm_tbl_delete_at(sm_tbl_t*, sm_row_place_t, uint64_t id)` | a delete by name |
| `int sm_tbl_update_at(sm_tbl_t*, sm_row_place_t, uint64_t id, values, isnull, n)` | an update by name |

### 8.1 The map of an `rno` to a newer version

Each version `k` of 1 to 3 keeps `D_k`, the `rno`s of version 0
that it does not hold. A version holds the rows of version 0
that are not in its D, in their order. So, for an `rno` of
version `i` and a newer version `k` (`rg_map_rno`):

1. Map `rno_i` to version 0: the `rno_i`-th `rno` of version 0
   not in `D_i`. For version 0 itself, it is `rno_i`.
2. If that `rno_0` is in `D_k`, the row is not in version `k`.
3. Else `rno_k` is `rno_0` less the count of `D_k`'s bits below
   `rno_0`.

The writer reads `D_i` from the RG key its snapshot sees, and
`D_k` from the newest. Each is 1,250 bytes for 10k rows. The map
costs a test of each bit below `rno_0` in each.

---

## 9. Writes

| Statement | The row is in the delta store | The row is in a version of an RG |
| --- | --- | --- |
| `INSERT` | a new `_id`; `insert_new` at its delta key | — |
| `DELETE` | a tombstone at its delta key | the row's bit in the deletes entry of its newest version |
| `UPDATE` | a new version at its delta key | the row's bit in the deletes entry of its newest version, and the new version at delta key `_id` |

**A transaction holds the deletes of each version it writes in
memory** (`rg_deletes_t` in `sm3/src/catalog/internal.h`), as two
bitmaps: `base`, the rows that others had deleted when it took the
RG's lock, and `own`, the rows it deleted. A write of a row of an
RG, at the place its snapshot sees (`mark_deleted` in
`sm3/src/table/table.cc`):

1. Take X on the RG (§9.1). It waits for another writer of the
   RG, and for RG compaction or elimination, and keeps them out
   to the commit.
2. Take the row's exclusive lock on its delta key `_id`, as any
   write does. A `FOR UPDATE` holder is waited for.
3. Read the RG's newest version at the newest state
   (`newest_place`):
   1. It is the version the snapshot sees: the newest place is
      the snapshot's place. One read of the version's `_id` CG
      filter key tells it, and no RG key is listed.
   2. It is newer, and the snapshot sees the place's version: map
      the `rno` (§8.1). A row in the newest version's dropped
      set was deleted or updated since: the write fails as over
      another's delete (step 5).
   3. It is newer, and the snapshot does not see the place's
      version, as for a place an earlier transaction read: find
      the row by its `_id`, at the newest state.
   4. The RG has no version: it is eliminated. Write the row at
      its delta key, as for a row of the delta store, where it is
      a moved-in version or a newer one (§11.3).
4. At the transaction's first write of the version, read its
   deletes entry at the newest state into `base`
   (`col_hold_deletes`). Above READ COMMITTED, an entry other
   than the one the snapshot sees is `SM_ERR_CONFLICT`: another
   transaction deleted a row of this version since. If the newest
   place is not the snapshot's, do so for the snapshot's version
   too.
5. Test the row's bit (`need_live`):
   1. In `own`, and not in the entry the statement sees: the
      statement changed the row already, `SM_ERR_SELFMODIFIED`,
      which digres skips, as for a row store table.
   2. In `own` otherwise, or in `base` at READ COMMITTED: the row
      was deleted (`SM_ERR_NOTFOUND`), or updated, with its new
      version in the delta store (`SM_ERR_UPDATED`, which the
      caller answers by a read of the newest version).
   3. In `base` above READ COMMITTED: `SM_ERR_NOTFOUND`.
6. Set the bit in `own` (`col_put_delete`), and the bit at the
   snapshot's place, if it is another.

**The entry is written once a statement** (`col_flush_deletes`):
`base` and `own` together, at the end of the statement. So a
statement that deletes 2,000 rows of an RG writes one entry, and
not 2,000. The entry is also written before a statement inside
begins or ends, at a savepoint, before the commit and the
prepare, and at once if no statement runs.

- **A statement does not see its own deletes**, as they are not
  written yet, or are written past its mark
  ([`XCTMGR.md`](XCTMGR.md)).
- **The write runs in a statement of sm1's own**, inside the one
  that runs. sm1 refuses a second write of a key by one
  statement, and a statement can write its entry twice: before a
  statement inside it, and at its end.
- **At READ COMMITTED, sm1 can answer the write with
  `SM_ERR_UPDATED`**: another transaction committed the entry
  since this one began. `base` has that commit already, as it was
  read under X. So the write reads the newest entry, as sm1 asks,
  and goes again.
- **At REPEATABLE READ, first-committer-wins judges the version,
  not the row.** A write of any row of a version fails if another
  transaction deleted any row of it since the snapshot. A write
  over the newest entry would show the transaction the deletes
  that its snapshot must not see.
- **A bit at the snapshot's place is for the writer's own
  reads.** It commits after every snapshot that sees its version,
  except the writer's. So no other transaction sees it.
- **At READ COMMITTED, a statement's own entry brings `base` with
  it.** A read after `sm_stmt_advance`, which keeps the
  statement's snapshot and shows it its own writes, sees the rows
  that others had deleted when the write took the RG's lock.
  **So it can miss a row**: one of that RG that another
  transaction updated after the snapshot. The old copy is deleted
  in the entry, and the new version is too new for the snapshot.
  This is accepted. digres does not do it: each of its commands
  takes a new snapshot, and its one `sm_stmt_advance` in a
  statement, in `CREATE TABLE AS`, comes before any write of a
  row. The next statement sees the row, and REPEATABLE READ is
  not affected.
- **A write by `_id` alone hides the row too.** After it writes
  the row at its newest place, or over a moved-in version that
  its snapshot does not see (`sm1::wrote_over_moved_in`), it
  finds the place its snapshot sees the row at. A place other
  than the one it wrote gets a bit there too (`hide_seen`).
- **A delete older than the seal hides the delta row.** A writer
  whose snapshot is older than the seal of the row reads the row
  in the delta store, live, and deletes it by its bit in
  version 0, which its snapshot cannot see. So it puts a tombstone
  of its own over the seal's (`sm2::rel_hide_sealed`), in one
  write, as a statement may change a row only once. Another
  transaction sees a plain tombstone over the
  seal's, and the bit in version 0. An update needs none: its
  new version at the delta key hides the old one.
- **An update of a row in an RG writes two keys in one
  transaction.** The delta key may hold a sealed tombstone. The
  insert goes in over it, as over any tombstone.
- **A savepoint rollback undoes the deletes and the delta
  writes.** The entry and the delta rows go with the undo list,
  as for any key. In memory, `col_undo_deletes` clears each bit
  set since the savepoint, and drops each version first written
  since.
- **A wide update copies whole rows into the delta store.** The
  seal later puts them into new RGs.

### 9.1 Locks

Rows move: the seal moves them from the delta store into an RG,
RG compaction renumbers them in a new version, and elimination
moves them back into the delta store. A lock on a location misses
a write after a move. So every row lock names the `_id`, in the
key space of the delta store, `0x0001 ‖ be64(_id)`. That key
space is `_id` space.

**Row locks.** `FOR UPDATE` and `FOR SHARE` lock delta key
`_id` with `sm2::rel_lock`, which is `sm1::chain_lock_row` on the
table's chained store, wherever the row is. A move never
takes a lock's row away.

**RG locks.** A writer of a row of an RG takes X on the RG's lock
name (§4.3), to its commit. So writers of one RG wait for each
other, as they share its deletes entry. The jobs of the sealer
that change an RG take X, NOWAIT, and give up on a conflict. The
lock modes are sm1's ([`LOCKMGR.md`](LOCKMGR.md) §1.4).

| Action | Table | RG | Row |
| --- | --- | --- | --- |
| `INSERT` | IX | none | none: the `_id` is new |
| `DELETE`, `UPDATE` of a row of an RG | IX | X | X on delta key `_id`, after the RG's |
| `DELETE`, `UPDATE` of a delta row | IX | none | X on delta key `_id` |
| `FOR UPDATE`, `FOR SHARE` | IX, IS | none | X, S on delta key `_id` |
| plain `SELECT` | IS | none | none |
| the seal | IX | none | a try of X on each row's delta key; a holder's row is passed over |
| RG compaction | IX | X, NOWAIT | none |
| elimination | IX | X, NOWAIT | a try of X on each row's delta key; a holder makes it give up |
| the cleanup | IX | none | none |

- **NOWAIT keeps the sealer out of deadlocks.** The sealer's
  jobs never wait.
- **The RG's lock comes before the row's.** A writer that held a
  row and waited for the RG would deadlock with the RG's holder,
  when that one comes to the same row. A write by `_id` alone
  finds the row's RG first, takes both locks, and finds the row
  again if it is no longer live there (`col_write`,
  `col_live_at`).
- **Three deadlocks stay possible**, as between any two writers,
  and the Lock Manager ends them. One transaction aborts, and no
  write is left half done:
  1. Two transactions write two RGs in opposite orders.
  2. A transaction takes a `FOR UPDATE` of a row, which takes no
     lock on the RG, and then writes the row.
  3. A writer by `_id` holds the row before it finds the RG: a
     move took the row while it waited (`col_write`), or its
     snapshot is older than the move, and it must still hide the
     row's old version (`hide_seen`). This is rare. To take the
     locks in order would need a savepoint for each row written.
- **A writer checks the newest version after X.** A writer can
  wait for X while RG compaction or elimination holds it, and get
  it after that commits. So after X, it reads the RG's newest
  version (§9).
- **A prepared transaction keeps its X**, so the sealer's jobs
  give up on its RG, and other writers of it wait, until `COMMIT
  PREPARED` or `ROLLBACK PREPARED`.

**No SERIALIZABLE transaction uses a column store table.** A
read or a write of one in a SERIALIZABLE transaction fails with
`SM_ERR_UNSUPPORTED`, and digres reports it as a feature not
supported, SQLSTATE `0A000`. A column store table is for
analytics, which runs at READ COMMITTED or REPEATABLE READ. The
refusal frees the Column Store from SSI:

- A scan takes no SIREAD lock, so pruning, the read of the
  deletes entry, and the batch scan (§12.4) need no lock rule.
- A delete of a row in an RG, which writes a deletes entry and no
  delta key, needs no report to SSI of the delta key.
- A bulk load needs no report of the `_id`s of its RGs.
- A move of a row never meets a SIREAD lock.

### 9.2 A bulk load

`COPY`, `CREATE TABLE AS`, `INSERT ... SELECT` and
`rewrite_table` write RGs directly, in the transaction of the
statement. They do not pass through the delta store.

1. Draw each row's `_id` from the table's sequence, one at a
   time, as sm1 has no draw of a batch. `rewrite_table`
   (`copy_rows`) keeps each row's old `_id` instead.
2. Add rows to the RG being built, in memory, until it is full
   (§7).
3. Write the CG files, and put the file set key and the filter
   keys of a new RG (§4.5).
4. Repeat until the rows left do not make a full RG.
5. Insert the rows that are left into the delta store, as
   `INSERT` does. A later seal takes them.

- **A table with rows can take a bulk load.** A new RG
  conflicts with no key that is there, so the load takes no
  lock beyond what an `INSERT` takes.
- **An RG's `_id`s ascend**, as they come from the sequence in
  the load's order. So its `_id` range is tight. An RG of
  `rewrite_table` holds old `_id`s, in the order it reads the
  old RGs and then the delta store.
- **An abort or a rollback to a savepoint** unlinks the files,
  from the transaction's list, and the undo list removes the
  keys. sm1 then erases the pending keys. After a crash, the open
  unlinks the files (§13).
- **The memory is one RG**: 10k rows or 128 MB of values, until
  the RG is written.

---

## 10. The seal

### 10.1 The steps

The seal moves rows from the delta store into a new RG. It is a
READ COMMITTED transaction of its own, which `sm3::tbl_seal`
begins and ends.

1. Read the delta store's `_id`s in order, and the bytes of its
   rows (§7). With fewer than 10k rows and fewer than 128 MB,
   stop: there is nothing to seal.
2. For each row, until the RG is full (§7):
   1. Try the row's exclusive lock. If another transaction holds
      a lock on the row, a reader's `FOR SHARE` included, skip
      the row. It stays in the delta store, and a later seal
      takes it.
   2. Erase the row with a sealed tombstone. The erase gives
      back the exact row it replaced. A row changed or gone
      since step 1 is skipped.
   3. Add the row to the RG being built. A value out of line in
      TOAST is read back whole.
3. With too few rows taken for a full RG, abort: no partial RG.
   Only the uncommitted sealed tombstones exist, and the abort
   leaves nothing.
4. Write each CG's file of version 0, `(rg_id, 0)`, of the
   `rg_id` its first row drew, and fsync the files and the
   directory. Its long values went to its annex as the rows were
   added (§5.4). Before the first file, sm1 records `(rg_id, 0)`
   as pending (§13).
5. Put the RG key, a filter key for each CG, and the stats key
   (§6.4). The new version has no deletes entry.
6. Erase the TOAST chunks of the rows taken, at once. A
   snapshot older than the seal's commit still sees them.
7. Commit. sm1 then erases the pending key.

| A crash after | What is left | What settles it |
| --- | --- | --- |
| steps 1 to 3 | uncommitted sealed tombstones | nothing: they are dead |
| steps 4 to 6 | a pending key, and CG files that no committed key names | the open: it unlinks the files, and erases the key |
| step 7 | the new RG, durable, and maybe its pending key | the open erases a pending key left, and keeps the files |


- **The seal is pessimistic.** Its tombstones lock the rows
  from their erase until the commit. A writer of one of those
  rows waits for that time.
- **A snapshot sees each row once.** A snapshot older than the
  seal's commit sees the delta rows and no RG key. A newer one
  sees the sealed tombstones and the RG key. One commit changes
  both.
- **An abort of the seal unlinks its files** and erases its
  pending key (§13). The next seal draws a new `rg_id`.

### 10.2 The sealed tombstone

The seal does not change a row's content. So it must not fail a
user's transaction. PostgreSQL does not fail a transaction
because VACUUM ran, and the seal keeps to the same rule.

A sealed tombstone is a tombstone with a new flag, `0x40`,
`version_sealed`. The flags `0x01` to `0x08` of a version, and
`0x10` and `0x20` of an OLD entry, are in use, and a CURR
version keeps its flags when it moves to OLD. In the write path
([`ROWSTORE.md`](ROWSTORE.md) §4):

- **A reader** sees it as any tombstone. The row is in the RG.
- **First-committer-wins sees through it.** The check of a
  newer commit, step 8 of the write path, judges the write
  against the version under it, the row's own commit, in
  `prev`. It does not judge against the seal's commit.
- **A writer that passes that check gets `SM_ERR_SEALED`.** The
  Column Store then finds `_id` in the RGs, and writes the
  row's bit, and the new version for an update.
- **At READ COMMITTED**, a writer that waited on the seal finds
  the committed sealed tombstone, and follows `_id` in the
  same way.
- **An insert** goes in over a sealed tombstone, as over any
  tombstone.
- **The Garbage Collector** treats it as a moved tombstone
  ([`ROWSTORE.md`](ROWSTORE.md) §2.5).

An example at REPEATABLE READ:

```sql
-- Session U, snapshot 100. Row 900 committed at 80.
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT count(*) FROM ev;
-- The seal commits at 105: delta rows 1 .. 10000 go to RG 1.
UPDATE ev SET amount = 4 WHERE _id = 900;
    -- Delta key 900: a sealed tombstone at 105. Under it, the
    -- version committed at 80 <= 100: no conflict.
    -- SM_ERR_SEALED: find _id 900 in RG 1.
    -- Set the row's bit in the deletes entry of RG 1, and write
    -- delta key 900.
```

### 10.3 Isolation of the seal

**The seal runs at READ COMMITTED.** No SERIALIZABLE transaction
uses the table (§9.1), and a writer below SERIALIZABLE takes no
part in SSI ([`XCTMGR.md`](XCTMGR.md) §7.5). So the seal makes
no rw-edge.

### 10.4 When the seal runs

- **A seal job runs on the sealer of sm3**
  (`sm3/src/colstore/sealer.cc`): one worker thread for each
  catalog, with a queue of jobs, as the btree reaper has its
  own: a seal of a table, and an RG compaction or an
  elimination of a version (§11.5). A job is queued once until it
  starts. The cleanups wait in a set of their own, tried each
  second (§11.4). It has its own thread, not one of the reapers'
  pool: a seal writes and fsyncs an RG's files, which would delay
  the passes of the btree and row reapers.
- **No job waits for a table's lock** (`tbl_tryopen()`), as one
  that did would stop the jobs of every other table. A job whose
  table is locked goes to a set of waiting jobs, which are queued
  again after a second. So does a job for which no session opens.
- **A queue that is never empty holds neither set back.** The
  sealer keeps the time of the next try, by the monotonic clock.
  At that time it queues the waiting jobs and makes one pass over
  the cleanups, before the next job. The next time is a second
  after the pass, so a long pass does not hold the queue back.
- **The insert path counts, for each table, in memory,** the rows
  of its delta store and their bytes (§7), an update's new
  version of a row of an RG among them. At 10k rows or 128 MB
  the table is queued, and both counts start again at 0.
- **Each transaction counts its own rows**, and hands the counts
  to the sealer at its commit. So a seal never starts before the
  rows it is to take are committed. A rollback to a savepoint
  drops what was counted since it. The deleted rows of §11 are
  counted in the same way.
- **A delete of a delta row does not take its row off the
  count**, so a job can find too few rows. It then puts the rows
  it found back into the count. A table that has two such jobs in
  a row has a fifth of an RG taken off the count, so that it is
  not read at each commit (dg issue 52).
- **A row is counted once** (dg issue 91). A commit reports its
  count after it is visible, so a job's scan can see rows whose
  count comes later. Each count has the `commit_ts` of its
  transaction (`sm1::committed_ts`). With the table locked, a
  job does these steps in one hold of the sealer's mutex:
  1. Take the scan's snapshot (`sm1::stmt_snapshot`).
  2. Clear the table's count: the rows it holds are committed,
     and the scan sees them.
  3. Set the table's cut to the snapshot. A count that comes
     later with a `commit_ts` at or below the cut is dropped, as
     the scan has counted its rows. A count above it is of rows
     that the scan does not see, and counts.
- **A seal is best effort.** It passes over a row that is locked
  or changed since the scan. A job with too few rows left takes
  none, and keeps no count of the lock (dg issue 92).
- **A dropped table's counts go** at the commit of its drop
  (`sealer_forget()`). A count that comes later finds no such
  table in the catalog, and is passed over. So is a count of a
  temporary table, which no job seals.
- **A prepared transaction's counts go with it**, in a function
  that sm1 runs when its `COMMIT PREPARED` commits it
  (`sm3::commit_prepared`). The function is added once to a
  transaction, also if its prepare fails and is tried again.
  `ROLLBACK PREPARED` drops it. A restart loses the counts, and a
  scan catches the rows.
- **A scan that reads 10k rows or more of a delta store, or
  128 MB of its tuples, also queues a seal job.** The counts
  start at 0 when the database opens, so this catches a delta
  store that grew before a restart. Until then, a delta store can
  hold up to twice the limit. The scan counts a value in TOAST as
  its pointer, as a read of the value would cost the scan. So a
  delta store of rows in TOAST waits for the counts of new rows.
- **The seal takes no partial RG.** An idle table keeps fewer
  than 10k rows in its delta store. A scan reads them as rows of
  a row store table.
- **One transaction for each RG.** A job that finds more than one
  RG's worth of rows seals them one RG at a time, until the delta
  store is below the limit. So the seal's row locks last for one
  RG only.

---

## 11. RG compaction

RG compaction, and the jobs beside it, rewrite an RG that has
many dead rows. They are GC, not a write path. Each is a job of
the sealer (§10.4), in a READ COMMITTED transaction of its own
(§10.3), at the newest committed state, and each holds X on the
RG, NOWAIT (§9.1): a writer of the RG makes it give up. The next
commit that deletes from the RG queues it again, as does a scan
that meets it.

RG compaction and elimination each run in a statement of their
own, under a savepoint (`rg_job_t`). So a job sees every delete
that its transaction made before it. A job that gives up or fails
leaves nothing written, no savepoint and no statement.

| Job | When | What |
| --- | --- | --- |
| RG compaction | 20% of a version's rows dead, versions 0 to 2 | the next version, with the live rows alone |
| elimination | 20% of version 3's rows dead, or an RG under half of its version 0's rows live | the live rows into the delta store |
| the cleanup | no snapshot sees an old version | its deletes entry erased |

### 11.1 The threshold

- **An RG is rewritten at 20% of a version's rows dead.** Below
  it, the dead rows cost a scan less than a rewrite of the RG
  costs.
- **No job runs below the threshold.** A scan reads one deletes
  entry of a version, whatever the count of its dead rows is.

### 11.2 RG compaction into the next version

`col_compact` (`sm3/src/colstore/colstore.cc`), on version `v`
of 0 to 2:

1. Take X on the RG, NOWAIT.
2. Read version `v`'s RG key and deletes entry at the newest
   state: its dead rows. `D_{v+1}` is `D_v` with the dead rows
   mapped to version 0.
3. Write every CG of version `v+1`, with the live rows alone, in
   their order, each long value copied into its own annex (§5.4).
   Fsync the files and the directory. Before the
   first file, sm1 records `(rg_id, v+1)` as pending (§13). After
   a crash before the commit, the open unlinks the files of
   `(rg_id, v+1)`, and `(rg_id, v)` stays as it is.
4. Put the RG key of `(rg_id, v+1)`, with its zonemap and
   `D_{v+1}`, its filter keys and its stats key. The new version
   has no deletes entry.
5. Erase the RG key of `(rg_id, v)`, its filter keys and its
   stats key.
6. Commit; then give the sealer a cleanup of `(rg_id, v)`
   (§11.4).

- **A snapshot older than the commit reads version `v`**, and its
  deletes entry, which step 5 does not erase. A newer one reads
  version `v+1`. RG compaction does not wait for old snapshots,
  and a reader takes no lock: analytic queries are long, and they
  would hold back a compaction that waited for them.
- **No row lock is tried.** A row lock is on the row's `_id`,
  which the next version keeps. A `FOR SHARE` or `FOR UPDATE`
  holder keeps its lock, and does not stop RG compaction.
- **A writer older than the compaction** maps its `rno` (§8.1),
  and sets a bit at the newest place and one at its own (§9). It
  conflicts if a row of the version it sees was deleted since its
  snapshot.
- **Every CG is written again.** The new version holds no dead
  row. Its `_id` CG stays in order if the old one was.

### 11.3 Elimination

`col_eliminate`, on the newest version of an RG:

1. Take X on the RG, NOWAIT.
2. Read the version's live rows at the newest state.
3. For each, try the exclusive lock of its delta key `_id`. A
   holder, a reader's `FOR SHARE` included, makes it give up: the
   write of the delta key would wait for it.
4. Put each at delta key `_id` as a moved-in version
   (`sm2::rel_movein_at`, through `sm1::chain_insert_moved_in`,
   as the table's store is chained). A row longer than 2,000
   bytes has its longest values moved to TOAST, as an insert's
   has, their chunks moved-in versions too: a writer older than
   the elimination erases them with no conflict. The rows count
   toward the next seal.
5. Erase the version's RG key, its filter keys and its stats key.
6. Commit; then give the sealer a cleanup of the version (§11.4).

**A moved-in version** is a live version with the flags
`version_sealed` and `version_moved_in`. Elimination changes no
row's content, so it must not fail a user's transaction:

- **A reader** sees it as any version.
- **First-committer-wins sees through it**, and through a sealed
  tombstone under it, as for a sealed tombstone (§10.2). It
  judges a write by the first committed version under them that
  is neither. With no such version, as for a row of a bulk load,
  a write does not conflict.
- **A write that passes** goes on over it as over any live
  version: it does not fail with `SM_ERR_SEALED`, and
  `sm1::chain_read_latest` returns it.
- **A writer older than it is told**
  (`sm1::wrote_over_moved_in`): the write went over a moved-in
  version that its snapshot does not see. The writer sets a bit
  at the place its snapshot sees the row at (§9).
- **The Garbage Collector** treats it as any version.

- **The rows are written twice**, into the delta store now, and
  into a new RG at the next seal. Fewer than half of the RG's
  10,000 rows are left by then. A version is queued when a fifth
  of its own rows are dead: 10,000, then 8,000, 6,400, 5,120, and
  4,096 live, which is under half.
- **An RG under half live is eliminated** at any version. Its
  rows wait in the delta store, as rows, until the next seal
  puts them into a full RG with others. There is no merge of
  small RGs.
- **A snapshot older than the commit reads the version.** A
  newer one reads the moved-in delta rows. Each sees each row
  once.

### 11.4 The cleanup of an old version

A version's deletes entry outlives its RG key: a snapshot that
sees the version reads it, and a writer of that snapshot can
write it. The cleanup (`col_cleanup`):

1. Ask sm1 whether the version's `_id` filter key is settled
   gone (`sm1::read_settled_versioned`): its newest version is a
   committed erase at or below the GC watermark. RG compaction
   and elimination erase it in the commit that erases the RG key,
   so no snapshot then sees the version. If not, keep the hint.
2. Erase the version's deletes entry, at the newest state.
   Commit.

- **One transaction cleans up to 64 versions of a table**
  (`cleanup_rgs()`). Each commit waits for a sync of the log, so
  one for each version made 1,000 of them take 445 ms, and not 32
  ms. If the transaction fails, each of its versions is tried in
  one of its own.
- **The erase is a version**, as any erase. The compaction filter
  drops it and the key's versions under it later.
- **sm1 needs no new call.** `sm1::read_settled` cannot judge a
  file set key, of class `0x05`. The filter key is a versioned
  key, and its erase commits with the RG key's.
- **A prepared writer holds the watermark back**, across a
  restart too, so the cleanup waits for its write of the entry.
- **A restart loses the hints.** The sealer's first pass finds
  each old version with a deletes entry left, and no RG key
  (`col_orphans()`), and gives each a hint. It tries a table
  that is locked again each second (§10.4).

### 11.5 When the jobs run

- **A commit knows a version's dead rows exactly.** They are the
  rows that the deletes entry counted when the transaction first
  deleted from the version, and the rows that it deleted since. X
  on the RG keeps other writers out until the commit. At 20% of
  the version's own rows, the commit queues a job that compacts or
  eliminates. A prepared transaction does so at its `COMMIT
  PREPARED` (§10.4).
  - So an RG of few wide rows is compacted as one of 10k rows is,
    and a restart loses no count.
  - The version's rows are read from its RG key, once for each
    version in a transaction that deletes from it (`col_rows()`).
    It is about a tenth of the instructions of a transaction that
    deletes one row.
- **A scan counts too.** A scan reads each version's deletes
  entry, so it has the count at no cost, and queues a job at 20%
  of that version's rows. It catches an RG whose job gave up, or
  was lost in a restart.
- **The job decides** (`rg_plan()` in
  `sm3/src/colstore/sealer.cc`): an RG under half of its
  version 0's rows live is eliminated, as version 0 was a full
  RG (§7); else one 20% dead is compacted, or
  eliminated at version 3; else nothing is done.
- **The cleanups are tried each second**, while any is left, as
  the reapers' passes are.
- **GC keeps an old version's files** until the erase of its key
  is at or below the watermark (§13).

---

## 12. Scans

All access is by scan. A scan takes three things from digres:

| Input | What it is |
| --- | --- |
| a snapshot | as every scan takes |
| the projection | the set of columns that the plan needs; the scan reads only their CGs, and the `_id` CG if it gives rows (a batch scan does not) |
| the bounds | a conjunction of predicates (`sm_pred_t`), one or more for each column: a comparison with a value, an `IN` set, `IS NULL` or `IS NOT NULL` |

- **digres derives the bounds when the scan begins**
  (`qual_preds()` in `dg/src/backend/access/sm/smstore.c`),
  from the scan's quals of the forms `Var op Const`, `Const op
  Var`, `Var = ANY (array)`, `IS NULL` and `IS NOT NULL`. `op` is
  `<`, `<=`, `=`, `>=` or `>` of the default btree operator
  family of the column's type, with the column's collation. A
  constant of another type of the family, as the `int4` of `b =
  10` on a `bigint`, is moved to the nearest value of the
  column's type (`move_constant()`). If the two are not equal,
  an equality matches nothing, and a range includes or excludes
  the value by its side of the constant. A decimal constant is
  the column's integer at or below it for a lower bound or an
  equality, at or above it for an upper bound, within the
  column's precision (`numeric_bound()`), so a bound takes in
  every row the qual would. An inclusive end on an `interval` is
  an exclusive one a microsecond past it (`interval_preds()`),
  as intervals that PostgreSQL calls equal have different keys
  ([`TYPE.md`](sm2/TYPE.md#310-interval) §3.10); `= ANY` on an
  `interval` gives no bound. sm encodes the values to key bytes
  (`sm_row_scanopen_columns`). A qual of another form, such as
  an `OR`, an expression, a `Param` or `LIKE`, gives no bound.
- **A scan prunes, and it filters rows as far as it can tell
  cheaply.** A scan skips RGs that cannot match. In the other
  RGs, it hands out only the rows that meet each bound, by the
  filter of §12.2, on a number or on the codes of a dictionary.
  It does not make the key of each row of a CG with no
  dictionary: the scan hands those out. It tests each delta row
  by its value, as it reads it.
  The executor of digres applies the whole qual to each row,
  the bounded columns too, so a bound wider than the qual is
  safe ([`sm3/SM3_DESIGN.md`](sm3/SM3_DESIGN.md) §5).
- **A column of a bound is read,** though the projection does
  not name it: the filter tests it.
- **A scan hands out one row at a time** through `sm.h`. A
  cursor read by ref alone gives an RG's row as the projected
  columns' datums, with null for a column not read (§12.3).
  Another gives it as an sm2 tuple that sm3 forms from them.
  The tuple has a 64 KiB limit and holds a pointer for each
  annexed value. The row's name is `(place, _id)` (§8).
- **PostgreSQL's table access method has no projection
  argument for a sequential scan.** digres takes the columns
  from the scan's plan: its target list and quals. Its planner
  gives a column store table's scan no physical target list
  (`use_physical_tlist()`), which would name every column.
- **A scan of a table the statement writes or locks reads every
  column.** The write takes the old row from the scan on it.
  digres never takes a row of a scan of some columns as the
  table's row.
- **`TABLESAMPLE` is refused**, with SQLSTATE `0A000`
  (`smtable_scan_begin()`). A sample scan reads rows by rising
  `_id`, and a column store table's scan gives its RGs' rows,
  then the delta store's: rows would be lost
  ([`../QUESTION.md`](../QUESTION.md) 4).
- **A batch scan hands out whole RGs**, for the columnar executor
  (§12.4).

A scan at a snapshot:

1. Reads the RG keys at the snapshot: of each RG, the one
   version that the snapshot sees. It reads them in batches of
   at most 64 keys, or about 256 kB (`sm1::fileset_next`), as
   steps 2 to 6 use them up. A scan that stops early does not
   read them all, and none holds them all.
2. Skips the RG if the zonemap of a bounded column proves there
   is no match (`may_hold`, §6.2). The zonemaps are in memory.
3. For each bounded column whose bound is an equality or `IN`,
   reads its filter key, and skips the RG if the filter proves
   there is no match. An RG that a zonemap skips costs no read.
4. Reads the CGs that the query needs.
5. Reads the version's deletes entry into a byte for each row
   (`col_dead`), and skips each row whose byte is set. A batch
   scan hands out the bytes in place of a skip.
6. Queues a job that compacts or eliminates the version at 20%
   dead (§11.5).
7. Scans the delta store, as a keyless row store table.

The RG keys of step 1 and the delta store of step 7 are read at
one snapshot. A seal between them would otherwise lose the rows
it moves, or give them twice. Under READ COMMITTED, the
statement's snapshot is that one. With no statement, the scan
opens both in a statement of its own (`at_one_snapshot()` in
`sm3/src/colstore/colstore.h`). The delta store's cursor keeps
that snapshot after the statement ends. The scan keeps the
statement, and reads each RG's filter keys and deletes entry
in it (`at_snapshot()`). At the newest state, a row updated
after the opens would be dead in its RG and missing from the
delta store. A sample for `ANALYZE` (§12.1) runs in one such
statement too.

### 12.1 ANALYZE

`ANALYZE` reads the stats key of every RG (§6.4), and opens no
file.

| Statistic | How |
| --- | --- |
| row count | exact: the row counts of the RG keys, less the counts of their deletes entries, plus the delta store's count |
| distinct counts | the sketches of every RG, merged for each column |
| null fraction, most common values, histogram, correlation | the rows that the RGs store, less the dead ones: all of them, or `300 * target` at random; their order is that of the RGs and of the `rno`s |
| the size, for `relpages` | the bytes of the delta store and of every CG, from the RG keys |
| the estimators | those of sm3, on the sample, as for a row store table |

- **Every RG counts.** The rows of an RG were inserted together,
  and are alike. A sample of some RGs leaves gaps in the
  histogram of a column that grows with the `_id` (dg issue 96),
  and misses the values of the other RGs (dg issues 37 and 53).
- **The values in the delta store are left out.** The seal keeps
  it at about one RG's rows. Its rows are counted, as the
  planner's row count needs them, so it is read whole.
- **A table with no RG gets no column statistics**, and the
  planner uses its defaults. Its row count is recorded.
- **A deleted value counts until its RG is compacted**, at a fifth
  of its rows dead. A deleted row is not in the sample.
- **An RG with no CG of a column added since** adds the column's
  missing value to the sketch.
- **A collation's new version makes new keys.** If an RG's keys of
  a column are of another version, the column has no sketch, and
  its count is the sample's.

The estimator takes the distinct count in this order:

1. No value repeats in the sample, and the sketch counts nine
   tenths of the rows that are not null, or more: unique.
2. Every value in the sample repeats, none is too wide to compare,
   and the sketch is within three of its standard errors of the
   sample's count: the sample's count. A column of few values
   keeps its exact count and its whole list of common values.
3. The sketch's count, at least the sample's distinct values, and
   at most the rows that are not null.

### 12.2 The filter

`tbl_filter_open`, `tbl_filter_next` and `tbl_filter_close`
(`sm3/include/sm3.h`; `sm_filter_open`, `sm_filter_next` and
`sm_filter_close` in [`SM_API.md`](SM_API.md)) run a program of
ty's evaluation engine
([`../ty/EVAL_PLAN.md`](../ty/EVAL_PLAN.md)) on the rows of a
table, and give a byte for each row: 1 where the program is true.
The caller decides what to do with the bytes, such as to count
them. sm3 does not know the query. `tbl_filter_open` takes a
program, or predicates from which sm3 makes it; `sm_filter_open`
takes predicates alone. A scan of rows with predicates
(`sm_row_scanopen_columns`) drops rows by the same filter, and
the batch scan (§12.4) takes the same predicates to prune.
[`SM_API.md`](SM_API.md#sm_row_scanopen_columns) lists what the
caller of each scan must test again.

```sql
SELECT count(*) FROM t WHERE t.x = 10;
```

The program is
`(fn [x:i32.v] (cmp.eq.i32.vs x 10))`, on the column `x`, with the bound `x = 10`. A test of a text column, such as
`t = 'abc'`, goes as a keyed bound with no program.

1. Compile the program, and check its parameters against the
   columns: `int2` is `i16`, `int4` is `i32`, `int8` is `i64`,
   `float4` is `f32`, `float8` is `f64`, and `bool` is `bool`.
   The result must be a vector of `bool`.
2. For each RG version, skip it if its zonemap or its filter
   proves that no row meets the bounds (§6.2). No CG is read.
3. Read the CGs of the program's columns only. A dictionary CG is
   made flat first.
4. Mark each deleted row, and each row outside the `_id` range,
   as not valid on input. The program does not compute it, and it
   cannot raise an error.
5. Run the program on the RG's rows. A row is 1 if its result is
   true, and not null.
6. After the RGs, run the program on each delta row. Return
   the rows in batches of up to `TY_CHUNK_ITEM_MAX`.

- **The bounds prune; the program decides.** The caller passes
  both. A bound that is too wide costs a read of an RG, never a
  wrong row.
- **A valid row that fails raises.** `tbl_filter_next` returns -1
  with ty's message, as PostgreSQL would for a division by zero.
- **A keyed bound is tested on the codes** of a dictionary CG.
  It is for a column of any type, text included: `t = 'abc'` is
  an integer test on `t`'s codes, and ty needs no text type.
  1. Search the dictionary by key. It is in key order, so this
     is a binary search (`sm2::cg_code_ranges`).
  2. The bound is a run of codes: one for `=`, one for each
     key of an `IN` (joined where they touch), and one for a
     range. The values of one key are one run: `'a'` and `'A'`
     under a case-insensitive collation, or `char(n)` values
     that differ in trailing spaces.
  3. Run `lo <= code < hi` on the `uint16_t` codes, as `i16`.
     The CG's codes are not copied.
  4. No run, no value of the dictionary meets the bound: the
     RG has no batch.
- **Where a CG has no dictionary, the keyed bound is tested by the
  key of each row's value.** A writer chooses a dictionary only if
  it is smaller than plain (§5.2), so a column with many distinct
  values has none. Its keys may also be of another version of the
  collation's order, which a search of the dictionary cannot use.
  The delta store has no dictionary either. A key is made for each
  row, which costs more, most with a collation's sort key. A
  `<>` is a keyed bound of the one key a value must not have.
- **A long value, kept in the annex, is not tested:** its key is
  not at hand. Its row is 1, and the batch says `exact` is false.
- **A column added since the seal has no CG:** its rows have the
  missing value, or are null if it was added with none. The
  filter tests the value once for the row group.
- **The caller gives predicates, a list for each column.** For a
  table `(a, b, c, d)` and `b = 10 AND c = 20 AND d = 40`, the
  lists are `{}`, `{eq 10}`, `{eq 20}`, `{eq 40}`
  (`col_filters_t`). A predicate is `eq`, `ne`, `lt`, `le`, `gt`,
  `ge`, `in`, `is_null` or `not_null`, with its constants as
  datums of the column's type. sm3 makes the rest:
  1. A bound for each predicate but `ne`, to prune by the
     zonemap and the filter. A comparison also says the row is
     not null.
  2. For a column of `int2`, `int4`, `int8`, `float4`, `float8`
     or `bool`, a ty program: the predicates joined by `and`,
     each constant a scalar parameter, so a float has no text
     form.
  3. For a column of another type, a keyed bound, tested on the
     codes or on the keys of the values. `ne` is a keyed bound
     of the key a value must not have.
- **A column that no predicate names is not read.**
- **A dictionary CG of a numeric column is still expanded** for
  the program, which reads flat values.

### 12.3 A row of an RG as datums

A row read by ref alone, as digres reads, is handed out as the
datums that the RG decodes to, with no sm2 tuple formed. A pin
([`SM_API.md`](SM_API.md)) has a kind, bytes or datums:

1. `col_scan_row()` leaves the row's datums and null flags in the
   cursor (`col_scan_t::values`, `isnull`).
2. `tbl_scannxt()` with a ref alone points the pin at them
   (`pin_scan_datums()`).
3. `pin_deform()` and `pin_decode()` of a datums pin copy datums
   out. They parse nothing.
4. `pin_tuple()` of a datums pin encodes the tuple at its first
   call, into a string of the pin. digres does not ask for it.
5. `tbl_scannxt()` with a `tuple` gives the bytes, with a ref or
   without.
6. A read by `_id` into a pin, and a delete or an update that
   hands back the old row, copy the row into the pin
   (`row_copy()`): the RG closes before the call returns.
   `pin_copy()` copies a cursor's row the same way. digres keeps
   the row that it deletes so, for `RETURNING`.

- **A row longer than a tuple, 65,535 bytes, is read, written and
  locked as any other**, by its ref. Only a call that asks for
  its bytes fails: `pin_tuple()`, or a read with no ref. An
  annexed value counts as its 31-byte pointer, so only a row of
  many values in place is so long. In the delta store, the row's
  long values are in TOAST, and its tuple is short.
- **A lock tells whether the row changed since the snapshot** by
  a compare of the two versions' columns, not of their tuples.
- **A datum by reference of a cursor's row points into the CG's
  decoded body** (§5.5). It lasts as long as the ref, as any value does. The
  next `tbl_scannxt()` makes the ref stale, and the RG closes
  only in a later call (`rg_read_close()`).
- **A rollback to a savepoint** leaves a column cursor open, so
  the datums stay. `release_all_pins()`, the cursor's next row
  and the end of the transaction make the ref stale.
- **A varlena's bytes are those of its tuple**, its header
  included, also with a 4-byte header: `datumIsEqual()` compares
  the header too.
- **digres copies only the columns that it deforms**, as its slot
  is lazy (`TTSOpsSmRow`). A call that filled the slot would copy
  every column read, at each row.
- **The tuple is what the datums save.** `count(*)` of 2,000,000
  rows takes 116 ms, and 197 ms with a tuple formed for each row
  (`../bench/micro/colcursor.sh`, release build, 2026-12-19).
- **PostgreSQL's executor tests the qual again** on each row,
  also one that the filter applied exactly (§12.2).

### 12.4 The batch scan

`sm_vec_scanopen`, `sm_vec_scannxt` and `sm_vec_scanclose`
([`SM_API.md`](SM_API.md); `tbl_scan_pruned` and
`tbl_vec_batch_next` in sm3) hand out the rows of a column store
table in batches of ty's vectors. fx, the columnar executor,
reads them ([`../fx/FX_DESIGN.md`](../fx/FX_DESIGN.md#9-how-dg-calls-fx)
§9 lists the statements that run on it).

1. For each RG that the bounds do not rule out, give one batch: a
   `ty_chunk_vec_t` for each column, and a byte for each row that
   says whether it is deleted (§4.3). An RG with every row
   deleted gives none. A batch has no `_id`: the `_id` CG is not
   read, and the RG key gives the row count.
2. Then pack the delta store's rows into batches, each of at most
   the caller's `max_delta` rows.

- **A column's vector is its CG's arrays** (§5.5), with no copy:
  a dictionary stays one. An owner, a shared pointer, keeps them
  alive after the scan goes on or closes.
- **With no row deleted, there are no delete bytes.** The caller
  tests for that once a batch, and not once a row.
- **A bound prunes, and drops no row.** It skips an RG by its
  zonemaps and its filter keys, as a scan of rows does. The
  caller tests each row of a batch.
- **A column added since the seal** has its missing value, or
  null, in each row of the RG.
- **An annexed value is its annex pointer** in the vector, and a
  delta row's value in TOAST is its TOAST pointer.
- **The types** are `bool`, `int2`, `int4`, `int8`, `float4`,
  `float8`, `date`, `decimal64`, `bpchar`, `varchar` and `text`.
  A column of another type is `SM_ERR_INVALID`.
- **The snapshot, and the job that a fifth of dead rows queues,**
  are as for a scan of rows (§12).

---

## 13. Durability and GC of files

**RocksDB is the authority over files.** A file's presence on
disk or in S3 proves nothing: it can be from a transaction in
flight or aborted, or be one that an old snapshot still reads.
Which files are live is decided from the RG key versions alone.
A listing of a directory or of S3 never decides it.

- **A commit is still the status record**
  ([`XCTMGR.md`](XCTMGR.md)). A file is durable before the RG
  key that names it is put, so a committed RG key never names a
  missing file.
- **A pending key names a file set whose files may exist**
  before its key commits. It is sm1's, of class `0x06`:
  `0x06 ‖ be64(rg_id) ‖ ver`, unversioned, and its value is the
  `xid` of the writer.
  - `sm1::fileset_write` puts it, synced, before the first file
    of the set is made, once for each set. So a file that a
    crash leaves always has a pending key. Its directories are
    synced before it.
  - A temporary store has none: a crash takes its instance. The
    transaction still lists its file sets, so a commit unlinks
    one that no key names, as for a permanent store.
  - It is erased, unsynced, when the transaction ends: after the
    commit point, or after an abort or a rollback to a savepoint
    has unlinked the files. A prepare hands it to the prepared
    transaction, whose `COMMIT PREPARED` erases it, and whose
    `ROLLBACK PREPARED` unlinks the files of its file sets, then
    erases it.
  - A commit first unlinks the files of each pending set whose
    key it did not put, or whose put a rollback to a savepoint
    undid: no key names them.
  - A crash between the commit and the erase leaves a pending
    key beside a committed key. That is no error: the open keeps
    the files.
- **A transaction keeps a list of the files it wrote.** An
  abort or a rollback to a savepoint unlinks them, as an abort
  of a bulk load unlinks its files
  ([`BULKLOAD.md`](BULKLOAD.md) §5.6), and then erases their
  pending keys.
- **A crash is an abort, except for a prepared transaction.**
  When the database opens, after recovery, `fileset_recover`
  does these steps:
  1. List `colstore/`: one directory for each store with file
     sets.
  2. Remove the directory of a store that is gone: its drop did
     not finish before the crash.
  3. Read the pending keys of each store. Hand a key whose
     writer is prepared, and put the set's key, to the prepared
     transaction. A set it did not put goes as in the next step.
  4. Else, judge the file set's key by its newest committed or
     prepared version. A committed or prepared put keeps the
     files. A committed erase, or no such version, unlinks
     them. A version in flight at the crash is dead.
  5. Erase the pending key.

  No snapshot is older than the open, so a committed erase
  leaves no reader. The open lists no file set's directory, so
  its time grows with the pending keys, not with the files. A
  file that no pending key names stays, but no writer makes one.
- **GC deletes the files of a version when no RG key version of
  it is committed and visible to a snapshot, or prepared.** The
  erase of the RG key, by RG compaction or elimination, is at or
  below the watermark ([`GC.md`](GC.md)). GC unlinks the files
  first, and then deletes the key's versions, so a crash between
  leaves no file that no key names. A dead put needs no GC of
  files: its abort unlinked them, or the open does.
- **An unlink that fails keeps what names the file**: an abort's
  pending key, until the next open; GC's erased key, until a
  later compaction queues its purge again.
- **Online backup is out of scope**, as for a row store table
  ([`DBMGR.md`](DBMGR.md) §1). An offline copy of the database
  home holds `colstore/` with the rest.

---

## 14. DDL

| Statement | What it does |
| --- | --- |
| `TRUNCATE` | swaps the store, as for a row store table ([`CATALOG.md`](CATALOG.md)); when sm1 drops the old store, it removes the store's directory `colstore/<storeid>/` with it; an abort brings the old store back, its files too |
| `ADD COLUMN` with a constant default, or none | no rewrite: an RG key with no CG for the column's attnum gives every row of the RG the column's missing value, as PostgreSQL's `attmissingval` does; a new RG has a CG for the column |
| `ADD COLUMN` with a volatile default | a rewrite into a new store |
| `DROP COLUMN` | no rewrite: a scan ignores the CG of a dropped attnum, and RG compaction leaves it out of the next version; an attnum is never used again, so an old CG is never taken for a new column |
| `ALTER COLUMN TYPE`, and every other rewrite | `rewrite_table` into a new store: it reads every row and writes RGs as a bulk load does (§9.2); the old store is dropped at commit |

- **Each reader of an RG key handles a CG that is not there.**
  It is the cost of an `ADD COLUMN` with no rewrite.
- **A temporary table is a temporary store** in the temporary
  instance, as for a row store table
  ([`TEMPTABLE.md`](TEMPTABLE.md)). Its files are in
  `colstore/` under the temporary instance's home, and never go
  to S3.

### 14.1 Keys, indexes and constraints

A column store table is for analytics. It has no index, no
primary key, no unique key and no foreign key. digres takes the
SQL that would make one, does not make it, and gives a
warning, so a script written for a row store table runs.

| SQL on a column store table | What digres does |
| --- | --- |
| `PRIMARY KEY` | ignored, with a warning; the `NOT NULL` that it implies on its columns is kept, as it needs no index |
| `UNIQUE`, `EXCLUDE` | ignored, with a warning |
| `REFERENCES`, `FOREIGN KEY`, from the table | ignored, with a warning |
| `CREATE INDEX` | ignored, with a warning; no index is made |
| `NOT NULL`, `CHECK`, generated columns | applied, as for a row store table |

- **A foreign key of a row store table that references a column
  store table fails**, as PostgreSQL's does when the referenced
  columns have no unique key. The statement is on the row store
  table, and nothing in it is ignored.

---

## 15. Tests

A test goes to each layer that can express its scenario
([`DESIGN.md`](DESIGN.md#4-testing-across-levels) §4). The tests
not written yet are in [`NEXT.md`](NEXT.md).

### 15.1 mvcc: the rules of sm1

The scenarios `s01` to `s13` in `sm1/mvcc/in`. Each runs twice,
on versioned and on chained stores, as every scenario does. The
driver has the verbs `seal <row>`, an erase with a sealed
tombstone, `sealput <row> <value>`, a live sealed version,
`movein <row> <value>`, a moved-in version, and `hide <row>`, a
tombstone over the seal's. The sessions that
seal run at READ COMMITTED.

| Scenario | Expected |
| --- | --- |
| `s01`: an RR writer, whose snapshot is older than the seal of its row, writes the row; an insert over a sealed tombstone | `sealed`, not `conflict`; the insert is `ok` |
| `s02`: an RR writer, whose row changed after its snapshot and was then sealed, writes the row | `conflict`: the change under the tombstone decides |
| `s03`: an RC writer waits on a seal in flight, and the seal commits | `BLOCK`, then `sealed` |
| `s04`: an RC writer waits on a seal in flight, and the seal aborts | `BLOCK`, then the write succeeds |
| `s05`: a reader before and after the seal's commit | the row, then no row |
| `s06`: a moved marker | every write over it is `sealed`; a reader sees it as any version |
| `s07`: a plain erase in the seal's place (negative) | the RR writer gets `conflict` |
| `s08`: a row lock over a sealed tombstone | judged by the version under it |
| `s09`: a seal waits on a writer in flight, which commits, then on one that aborts | `updated`, and the row keeps the writer's value; then `ok`, and the row is sealed |
| `s10`: a moved-in version, over a sealed tombstone and where no version is | a reader sees it; an RR writer older than it writes over it; an insert is `dupkey` |
| `s11`: a moved-in version over a change committed after the writer's snapshot | `conflict`, for a write and for a row lock |
| `s12`: an RC writer waits on a moved-in version in flight | `BLOCK`, then `ok` over it |
| `s13`: a statement older than the seal hides the row, in one write | `ok`; the statement still reads the row, and the next does not; a second change is `selfmodified`; over a live row, `dupkey` |

The Column Store's notions above sm1, such as RGs, scans and
pruning, cannot be expressed here. §15.3 and §15.4 test them.

### 15.2 sm1 and sm2: unit tests

`sm1/test/test_fileset.cc`, file sets (§4.5, §13): a committed
file set read back; an abort and a rollback to a savepoint
unlink its files, and erase their pending keys; the open unlinks
a crashed transaction's files; it settles a pending key with no
files, and one beside a committed key; it removes a dropped
store's directory; it lists no file set's directory; a file that
cannot be unlinked keeps its key; a prepared file set across
a restart; an erased file set's files kept for an old snapshot,
then deleted by GC; an erase judged by newer commits; a missing
file is corruption; a dropped store's directory goes; a commit
unlinks a pending set it did not put; appends read back once put,
and unlinked by an abort, a rollback and a crash.

`sm2/test/test_annex.cc`, the annex (§5.4): the annex pointer's
form; the tuple codec stores it as it is; records end to end,
across one and two file boundaries, and one that ends at a file's
end, with files of 2^20 bytes; a changed byte or a short file is
corruption; an annex through sm1's file set.

`sm2/test/test_cg.cc`, the CG file and the statistics (§5, §6):
a CG of each encoding read back; a changed byte is corruption;
NaN and infinity in the flags; a string CG takes `'NaN'` and
the infinities as text; pruning skips only CGs that cannot
match; a bpchar CG's filter matches a padded value; a CG
of another collation version is not pruned by value; a
dictionary only where it is smaller than plain; the exact set to
4 KB of keys and a bloom filter above, with few
false positives; a case-insensitive collation's filter, which
matches another case; **pruning never skips a match**, for
random CGs and random bounds, against a test of every value; a
CG with annex pointers prunes by their keys, with a cut max; a
CG refuses a pointer that is not an annex pointer with its key.

### 15.3 sm3: unit tests

`sm3/test/test_colstore.cc`:

1. The kind across a restart; an index refused; a SERIALIZABLE
   transaction refused; a dropped table's sequence.
2. A bulk load: whole RGs, the rest in the delta store; an
   abort; a prepared load's RGs across a restart, kept by
   `COMMIT PREPARED`, and their files gone at once by
   `ROLLBACK PREPARED`.
3. A scan: every row, its columns, and the bounds that skip RGs.
4. An update and a delete of a row in an RG, by `(place, _id)`
   and by `_id` alone; concurrent writers at each level.
5. The seal: no partial RG; a locked row passed over; a seal that
   a locked row leaves short of a full RG aborts, with no RG and
   no file; a seal refused inside a transaction; a writer that
   follows a sealed row; the job at an RG's worth of rows; an
   update's new version counted.
6. RG compaction: the live rows rewritten into the next version;
   the give-up on a writer; a writer older than one compaction,
   and than two; the trigger at 20%; the cleanup; the
   elimination of version 3 and of an RG under half live, with
   writers older than it, by place and by `_id`.
7. `ANALYZE`: the sample of the rows that the RGs store; the stats
   key over a seal, a load, a compaction, an elimination, an
   abort and a savepoint's rollback; a uniform draw; distinct
   counts from the sketches; a clustered column's histogram has
   no gap; a table with no RG.
8. DDL: `TRUNCATE`, `ADD COLUMN`, `DROP COLUMN` and a rewrite.
9. A changed byte in a CG file fails a scan of its column, and
   not a scan of the others. A lookup by `_id` reads no CG of an
   RG that its `_id` filter rules out, and only the `_id` CG of
   an RG that holds a dead copy of the row.
10. A reader's `FOR SHARE` lock holds off elimination, not RG
    compaction, which keeps the lock; a prepared writer holds off
    RG compaction and the seal until it ends.
11. A bulk load rolled back to a savepoint leaves no row, no RG
    and no file.
12. **A column store table agrees with a row store table.** One
    random workload of inserts, updates by `_id` and by `(place,
    _id)`, and deletes, at READ COMMITTED and REPEATABLE READ,
    with seals and RG compactions between, runs on both; every
    50 steps a scan of each gives the model, and an old
    REPEATABLE READ snapshot gives the model as it was.
13. `ANALYZE`'s null fraction is of the RGs' rows, and its row
    count has the delta store's too.
14. With TOAST on, the seal reads each value out of line whole,
    erases its chunks, and a snapshot older than the seal still
    reads them.
15. A scan's bounds on a text column, a range and an equality,
    skip only the RGs that cannot match.
16. A second delete or update of a row of an RG in one statement
    fails with `SM_ERR_SELFMODIFIED`; in the next statement, the
    first one's result is seen.
17. A prepared transaction's delta rows and deleted rows count
    toward the seal and RG compaction at its `COMMIT PREPARED`,
    and not after `ROLLBACK PREPARED`.
18. A value past 2,048 bytes is taken, and `ADD COLUMN` refuses a
    missing value of 2,049; a bulk load and the seal annex long
    values, whose RG keys count the annex's bytes, and the rows
    past a load's last RG leave no annex; RG compaction copies
    annexed values; an update by name and elimination write
    values, not annex pointers; an RG full at its bytes in all.
19. The deletes entry: the flags of a version's deleted rows; a
    snapshot older than a delete reads the older entry; writers
    of one RG wait for each other and do not deadlock on a row of
    it; a REPEATABLE READ writer of an RG that another wrote
    since its snapshot conflicts, and a READ COMMITTED one keeps
    both deletes; a rollback to a savepoint, a statement inside a
    statement, and a second delete in one.
20. RG compaction into the next version: an old snapshot reads
    the version it saw; a writer older than one compaction, and
    than two, deletes the right row and no longer sees it; two
    writers on each side of a compaction conflict.
21. The cleanup: an old version's entry goes once no snapshot
    sees it, and not before; it waits for a prepared writer
    across a restart; the sealer's first pass finds an old
    version that a restart left.
22. Elimination: of version 3, with an RR writer older than it,
    by place and by `_id`, and one whose row changed since, which
    fails with `SM_ERR_CONFLICT`; of an RG under half live, whose
    rows a later seal takes; a write by `_id` in a statement
    marks its row once.
23. A delete by a writer older than the seal hides the delta row,
    and an update's new version hides the old one; the newest
    version of a sealed row is read from its RG; a READ COMMITTED
    write of a row updated since is `SM_ERR_UPDATED`;
    an RR write by `_id` of a row deleted since conflicts; a write
    by `_id` of a row an elimination moves back meanwhile
    (`col_write_hook`) is written there, not lost; an elimination
    tried after the lookup of a write by `_id` gives up
    (`col_found_hook`); a writer
    older than an elimination of a row out of line writes it with
    no conflict; a statement older than the seal deletes a row
    the seal took, at READ COMMITTED and at REPEATABLE READ;
    a writer of a row that a newer version dropped fails, at each
    level; an older writer's update, out of line, over a moved-in
    row hides the row; a writer of a row deleted before an
    elimination fails; RG compaction of a version with no live row
    leaves none.
24. **Random workloads across the sealer's jobs**, run by hand
    between the steps: a REPEATABLE READ writer and a reader of the
    same age, whose views are their snapshots and the writer's own
    writes, each row once, with savepoints rolled back and rounds
    prepared before `COMMIT PREPARED`; READ COMMITTED writers of the
    same rows, retried after `SM_ERR_UPDATED` as digres retries,
    which end as one after the other; a REPEATABLE READ writer of
    any row, whose write fails with `SM_ERR_CONFLICT` on a row
    changed since, and else only on an RG deleted from since; and
    ANALYZE's count of live rows exact after
    each round. `SM3_SEED` picks another workload, `SM3_SEALER`
    runs the sealer's own jobs too, and `SM3_TOAST` writes values
    out of line.
25. **An RG full at its bytes** (§7): the bytes of a full RG are
    set in range only; the seal makes an RG of fewer than 10k
    rows at its bytes, and no partial one; a value in TOAST
    counts at its length; a commit queues the seal at an RG's
    bytes, and a bulk load writes RGs full at their bytes; such
    an RG is compacted while half of its own rows live, and
    eliminated under half.
26. The batch scan (§12.4): the columns of a batch keep their
    rows together; a vector outlives the scan; text as pointers
    to varlenas; delta rows with nulls, a `uuid`, and varlenas
    with aligned headers; a column added after the seal; bounds
    that prune RGs and drop no row; the `_id` CG not read.
27. A row read by ref (§12.3): its datums are those of its tuple,
    byte for byte; its ref goes stale as a ref to bytes does.
28. The filter (§12.2): numbers by a program, and text by the
    codes of a dictionary or by the keys of a plain CG; nulls,
    deleted rows and an added column; an `IN` list; a program
    that does not fit its columns; a row cursor with filters.
29. One snapshot for a scan with no statement, a filter and a
    sample: a seal or an update after the scan opens hides no row
    from it.
30. The sealer: a locked table stops only its own job; a job
    whose session does not open is kept; a queue that is never
    empty stops neither a waiting job nor a cleanup.

A test can give its catalog smaller RGs (§3), so that a seal or
an RG compaction comes after a few hundred rows.

### 15.4 rel and digres

`rel/test/test_colstore.rel`, through `sm.h`: a load and a scan
across a restart; SERIALIZABLE and an index refused; a delete by
name and an abort; the seal's job; an update and a delete by
`_id` alone; a scan of some columns, with bounds; an update
counted toward the seal; two loads prepared across a restart,
one committed and one aborted; bounds on a text column, with
`"NaN"` and `"-Infinity"` as text in an RG; a
prepared transaction's inserts sealed after `COMMIT PREPARED`;
a second delete of a row; RG compaction into the next version,
and a REPEATABLE READ writer older than its deletes, which
conflicts; elimination of an RG under half live,
with such a writer too; a `FOR SHARE` holder across an RG
compaction, which keeps its lock.
`rel/test/test_colstore_jobs.rel` runs the sealer's jobs by hand
(`compact-rg`, `eliminate-rg`, `cleanup-rg`), on RGs of 1,000
rows (`set-rg-rows`), and reads each version's dead rows
(`row-groups`, `deletes-of`): the deletes entry, with a snapshot
older than it; writers of one RG, which wait at READ COMMITTED
and conflict at REPEATABLE READ, and hold off RG compaction; a
delete of a deleted row; RG compaction into versions 1 to 3, with
a writer older than two of them; the elimination of version 3,
with an older writer's update by name (`update-at`) and the
cleanup that waits for it; a `FOR SHARE` holder, which stops
elimination and not RG compaction; `SM_ERR_CONFLICT` and
`SM_ERR_UPDATED` for a row changed since; a prepared delete
across a restart; a delete older than the seal, in a statement
too. `rel/test/test_colstore_bytes.rel` gives RGs full at 100
wide rows' bytes (`set-rg-bytes`): too few bytes seal nothing; a
commit that makes them enough queues the seal; the rows past a
full RG stay in the delta store.
`rel/test/test_colstore_savepoint.rel`: a savepoint's rollback
takes its rows and its deletes out of the counts that queue the
sealer's jobs. `rel/test/test_colanalyze.rel`: `ANALYZE` counts a
skewed column's values from the sketch of every RG.
`rel/test/test_toast.rel`, with
TOAST on: 10k rows of values of 2,000 bytes inserted one at a
time, sealed by the seal's job, read back whole; a value of 2,049
bytes taken; a REPEATABLE READ session older than an RG's
elimination deletes and updates rows whose values elimination put
out of line again. `rel/test/test_colannex.rel`, with TOAST on:
values of 2,048 and 2,049 bytes, 5 MB and 100 MB through the
seal, read back; RG compaction under an older snapshot, which
reads the old version; an update by name; elimination; an aborted
load and one rolled back to a savepoint leave no annex file; a
rewrite.

`dg/test/columnar.sql`: `CREATE TABLE ... WITH (storage =
columnar)`; the warnings of §14.1 but `EXCLUDE`'s, and the `NOT
NULL` kept from an ignored `PRIMARY KEY`; `INSERT ... SELECT`
into RGs; `UPDATE`, `DELETE ... RETURNING` and `SELECT ... FOR
UPDATE`; a `DELETE` by `_id`, which sm finds in its RG; an
`UPDATE` at REPEATABLE READ; `EXPLAIN VERBOSE` of a scan of some
columns; an `UPDATE` whose scan reads every column, checked by
its `RETURNING`;
queries with bounds, whose results equal a row store table's;
`ALTER TABLE` and `TRUNCATE`; `CREATE TABLE AS` and `COPY`; a
SERIALIZABLE transaction refused with `0A000`; `storage =
'row'`, and another value refused; a foreign key that
references a column store table, which fails; bounds on a
`numeric(10,2)` column of constants at a finer scale or past its
precision, against a row store copy; `TABLESAMPLE` refused with
`0A000`; a `DELETE ... USING` that matches a row of an RG twice,
at REPEATABLE READ, deletes it once; a value of 2,049 bytes
taken; bounds on a text column whose RG holds
`'NaN'` and `'-Infinity'`, against a row store copy.
`dg/test/columnar_annex.sql`: `INSERT ... SELECT` of 12,000 rows,
every tenth of 3,000 to 102,900 bytes, into an RG and the delta
store, read back by their md5; copied into a row store table; an
`UPDATE` that leaves the long column alone; a row of 40 values of
10,000 bytes.
`dg/test/columnar_deletes.sql`: deletes and updates in one RG
against PostgreSQL's counts: a join that finds a row twice, a
`DELETE` in a `WITH`, savepoints, an open cursor, REPEATABLE
READ, and a change of the table after a delete in one
transaction.
`dg/test/columnar_filter.sql`: a scan with quals of each type
that a scan can test gives the rows of a row store copy, with
nulls, NaN, the infinities, deleted rows and delta rows.
`dg/test/columnar_jobs.sql`: `DELETE`s and `UPDATE`s of a quarter of
a table's rows each, which queue the sealer to compact and then
eliminate its RGs while the statements that follow write them; a
REPEATABLE READ transaction across them. The jobs run when they
run, alone and in 8 sessions at once; every result is the same
whenever they do.
`dg/test/server.sh`: a `DELETE` and an `UPDATE` at REPEATABLE
READ, older than the seal of their rows, change every row.
`dg/test/estimate_drift.sh` deletes rows while the sealer may be
taking them.
`dg/test/fx_scan.sh` and `dg/test/fx_decimal.sh`: aggregates and
joins on fx give the answers of PostgreSQL's executor on row
store copies, over sealed, deleted and delta rows.

### 15.5 Layers with no test

- **aa** has no change.
- **sq** has no change: `WITH (storage = columnar)` is a
  reloption, which its grammar parses already: `columnar` is an
  identifier, as any value of a reloption may be.
- **pgregress** has no test of a column store table, as
  PostgreSQL has no such table.

---

## 16. Open questions

Each question of §16.1 has a proposal where there is one. None
is decided. §16.2 lists what is deferred.

### 16.1 The seal and RG compaction

1. **Do the seal's locks last too long on S3?** The pessimistic
   seal holds its tombstones through the file writes. With
   S3, that is hundreds of ms. The alternative is optimistic:
   write the files first, then erase, and redo the files on a
   conflict.

### 16.2 Deferred

1. **The place at insert** ([`../QUESTION.md`](../QUESTION.md)
   5). A row would get its place, `(rg_id, rno)` of an open RG,
   at its insert, and keep it through the seal. Row locks would
   then be on the place, and the seal would take S on the RG,
   NOWAIT, and every row of it, a hole for each `rno` whose
   insert aborted. It changes the value of every delta row, or
   costs every insert a second key; row locks on `_id` need
   neither.
2. **Logical decoding** ([`LOGICALDECODE.md`](LOGICALDECODE.md)),
   which is not built. When it is: an insert into the delta store
   or a bulk load's RG emits an insert for each row; a bit in a
   deletes entry emits a delete, with the row's values read from
   the RG's CGs; an update emits one update; a bit at an older
   version, the seal, RG compaction, elimination and the cleanup
   emit nothing, as they change no row.
3. **Deferred features:** column patches for wide updates, a
   `sum` in the zonemap, the byte length of varlena values,
   `LIKE 'abc%'` pruning, RLE, frame-of-reference and FSST.
