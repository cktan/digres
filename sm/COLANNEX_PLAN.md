# COLANNEX_PLAN: long values of a column store table

Status: built, by the steps of §10. Two changed as they were
built:

- "sm3: write annexes" and "sm3: delta writes resolve annex
  pointers" are one commit, as either alone would let a delta
  row hold an annex pointer.
- `rg_build_to_delta` does not unlink its annex at once. Its
  file set's key is never put, and the commit unlinks such a
  set's files ([`COLSTORE.md`](COLSTORE.md) §13).

[`COLSTORE.md`](COLSTORE.md) holds the design now; this file
keeps the plan's reasons. What follows describes the work
before it was built.

Today a varlena value of a column store table holds at most
2,048 bytes (`col_max_value`, [`COLSTORE.md`](COLSTORE.md) §5.4).
A longer one is refused with `SM_ERR_VALUETOOLONG`. This plan
lifts the limit to PostgreSQL's, 1 GB. A CG still holds a value
of up to 2,048 bytes in place. It moves a longer one to the
annex of its RG version, and holds an annex pointer to it.

Out of scope: compression of a value, and the 64 KB limit of a
scan's tuple for a row of many values of up to 2,048 bytes
([`NEXT.md`](NEXT.md)). §11 has the details the user decided
after the design.

---

## 1. A worked example

Table `page (url text, body text)` is a column store table. RG 7
gets its version 0 from the seal: file set `(7, 0)`. Three of its
rows:

| row | `body` | Where it is |
| --- | --- | --- |
| 0 | 300 bytes | in place, in the CG of `body` |
| 1 | 5,000,000 bytes | the annex, at address 0 |
| 2 | 3,000 bytes | the annex, at address 5,000,004 |

- **Each value in the annex is a record**: 4 bytes of CRC32C,
  then the value's bytes. So row 1's record is 5,000,004 bytes,
  and row 2's starts after it.
- **The files are `7.0.annex.0`, `7.0.annex.1`, ...** in the
  directory of RG 7, `colstore/<storeid>/7/0/`.
- **Row 1's annex pointer** is 31 bytes. Its size is 5,000,000,
  `0x4C4B40`:

```
01 41                      mark, vartag
40 4b 4c 00                size, le32
<8 bytes>                  storeid, le64
07 00 00 00 00 00 00 00    rg_id 7, le64
00                         ver 0
00 00 00 00 00 00 00 00    address 0, le64
```

- **The CG of `body` has plain encoding**, as it holds a
  pointer. The CG of `url` may still have a dictionary.

**A record can cross into the next file.** Suppose the annex
already holds 1,073,000,000 bytes, and a value of 2,000,000
bytes comes:

1. Its record is 2,000,004 bytes, at address 1,073,000,000.
2. The address is in file 0: `1,073,000,000 >> 30 = 0`.
3. File 0 takes 741,824 bytes, which fill it to exactly 2^30
   bytes past its 4-byte header.
4. File 1 takes the other 1,258,180 bytes, from its offset 4.

A read of it is two reads: 741,824 bytes of `7.0.annex.0` at
1,073,000,004, and 1,258,180 bytes of `7.0.annex.1` at 4. Each
read also checks its file's header.

**RG compaction copies.** Version 1 of RG 7 is file set `(7, 1)`.
It copies each live row's value into `7.1.annex.0` and so on, and
writes new pointers. File set `(7, 0)`'s annex goes with it, in
GC, as its CG files do.

---

## 2. Terms

| Term | Meaning |
| --- | --- |
| annex | the long values of one RG version, in the files `<rg_id>.<ver>.annex.<n>` of its file set |
| annex file | one file of an annex, of 2^30 bytes at most; all but the last are exactly 2^30 |
| annex address | a 64-bit offset into an annex, as if its files were one: file n starts at n × 2^30 |
| record | what the annex holds for a value: CRC32C, 4 bytes little-endian, then the value's bytes |
| annex pointer | a varlena of 31 bytes that names a record: vartag `0x41` (§4) |
| row TOAST | the TOAST of a row store table, and of the delta store, vartag `0x40` ([`TOAST.md`](TOAST.md)) |
| annex threshold | 2,048 bytes, `col_max_value`: a value longer than this, its header not counted, goes to the annex |
| in place | as in COLSTORE.md §2, but an annexed value counts as its pointer, 31 bytes: the count of the limit `rg_max_bytes` |
| in all | the bytes in place, and each annexed value's length: the count of the limit `rg_max_total_bytes`, 4 GB |

---

## 3. Decisions

| Decision | By | Why |
| --- | --- | --- |
| A value holds up to 1 GB | user | as PostgreSQL |
| The annex pointer has PostgreSQL's prefix: `0x01`, then a vartag | user | digres reads it as any external pointer |
| A value past 2,048 bytes goes to the annex | user | the limit of today becomes the threshold |
| One annex for each RG version, in its file set | user | the files go with the file set; sm1 does not change its rules |
| An annex file is at most 1 GB; a record that does not fit goes on in the next file | user | the address is one number; a read is at most two reads |
| A CG with any annex pointer has no dictionary | user | each pointer is distinct, and key order needs the values |
| An annex file is immutable once its file set key is put | user | as every file of a file set (§4.1 of COLSTORE.md) |
| The name is annex, not TOAST | user | row TOAST is another thing, with its own pointer |
| An RG is also full at 4 GB, its annex included | user | it bounds the delta store's row TOAST before a seal, one RG's annex, and one seal's work (§6.1) |
| RG compaction copies each live value into the next version's annex | follows | a file set owns its files alone |
| A delta row never holds an annex pointer | follows | an RG version's files go in GC, and a delta row can outlive it |

---

## 4. The annex pointer

**31 bytes, little-endian**, as sm2's row TOAST pointer is
([`sm2/VARLENA.md`](sm2/VARLENA.md) §2):

| Bytes | Field | Value |
| --- | --- | --- |
| 0 | mark | `0x01`, PostgreSQL's mark of an external pointer |
| 1 | vartag | `0x41`; row TOAST's is `0x40` |
| 2–5 | size | the value's length, its varlena header not counted |
| 6–13 | storeid | the sm1 store of the table |
| 14–21 | rg_id | the RG |
| 22 | ver | the RG's version |
| 23–30 | address | the annex address of the value's record |

- **The size is where row TOAST's length is**, bytes 2 to 5.
  So digres reads the length of either pointer the same way
  (`smstore_toast_size` in `dg/src/backend/access/sm/smstore.c`).
- **The storeid, rg_id and ver are in the pointer.** digres can
  fetch a value after the scan, after a sort for example. By
  then it has the pointer alone.
- **A pointer is valid in the statement that read it**, as a
  row TOAST pointer is (`tbl_fetch` in `sm3/include/sm3.h`). The
  statement's snapshot sees the file set, so GC keeps its files.

---

## 5. The annex files

- **The path is a CG file's, with the name `annex.<n>`**:
  `colstore/<storeid>/<rg_id % 64>/<rg_id / 16384>/<rg_id>.<ver>.annex.<n>`.
  n is `address >> 30`. The offset in the file is
  `4 + (address & (2^30 − 1))`.
- **Each file starts with a header of 4 bytes, its magic
  number**: `SAX1` from a release build, `SAXD` from a debug
  build. A debug build has smaller limits
  ([`BUILDING.md`](../BUILDING.md#limits-of-a-debug-build)), so
  each build refuses the other's file. A read checks the header
  of each file it reads from. A wrong magic is `SM_ERR_CORRUPT`.
- **The writer appends records end to end**, from address 0. It
  has no gap and no padding.
- **A record that does not fit goes on in the next file.** Its
  first part fills file n to exactly 2^30 bytes past the header.
  The rest starts file n + 1 just past its header, at offset 4. A record is at most 1 GB + 4 bytes, so
  it crosses at most one boundary.
- **Each read checks the record's CRC32C**, which covers the
  value's bytes. A mismatch is `SM_ERR_CORRUPT`, as a CG's is.
- **A file set with no long value has no annex file.**
- **sm1's rules hold as they are.** `fileset_unlink`, the open's
  `fileset_recover` and GC take every file whose name starts with
  `<rg_id>.<ver>.`. An annex file is one of them.
- **An annex file can go to S3** as a CG file can: it never
  changes. A read is a ranged GET.

---

## 6. Writes

All writes of RG versions go through `rg_build_add` and
`rg_build_flush` (`sm3/src/colstore/colstore.cc`): the seal, a
bulk load, RG compaction and `rewrite_table`.

**`rg_build_add` with a long value:**

1. Read the value whole, if it is a pointer. A row TOAST pointer
   is read with `tbl_fetch`, as today. An annex pointer is read
   from its annex.
2. If the value is 2,048 bytes or less, keep it, as today.
3. Else, append its record to the annex of the RG version being
   built, and keep the annex pointer in its place.
4. Keep the value's key bytes, cut to 32 bytes, and the hash of
   its whole key, for the CG's statistics and filter (§7).

- **The rg_id is drawn at the first row**, not at the flush, as
  a pointer names it. A compaction sets it at the start.
- **One long value is in memory at a time.** The builder holds
  pointers, not values.
- **`rg_build_flush` makes the annex durable before the RG
  key**: `fileset_put` syncs the annex files first (§10, step
  "sm1: append to a file set").
- **The RG key holds the annex's byte count**, for `col_bytes`
  and `relpages`. The RG key's format version goes up.

**Writes into the delta store resolve annex pointers.** A delta
row holds values or row TOAST pointers, never an annex pointer:

- **An update of a row of an RG** gets the row's annex pointers
  back from digres, for the columns it leaves alone. sm3 reads
  each value and writes it as a value. Row TOAST then takes it
  if the row passes 2,000 bytes.
- **Elimination** moves rows into the delta store
  (`col_eliminate`'s `movein`), and resolves them the same way.
- **The last rows of a bulk load go to the delta store**
  (`rg_build_to_delta`). Their values were appended to an annex
  whose file set key is never put. `rg_build_to_delta` reads
  them back, then unlinks those annex files at once.

**`need_values_fit` goes** (`sm3/src/table/table.cc`). PostgreSQL
refuses a value past 1 GB before sm gets it. In its place, the
writes into the delta store resolve annex pointers.

**`ADD COLUMN` keeps its limit of 2,048 bytes** for its missing
value (`sm3/src/ddl/ddl.cc`). An RG with no CG of the column
gives the missing value to every row, in place in the tuple
(§11, the missing value).

### 6.1 A full RG

Today an RG is full at 10k rows, or at 128 MB of values in
place ([`COLSTORE.md`](COLSTORE.md) §7). The annex adds a third
limit:

| Limit | Counts | Bounds |
| --- | --- | --- |
| 10k rows (`rg_max_rows`) | rows | a scan's unit, and the bitmaps of an RG |
| 128 MB in place (`rg_max_bytes`) | the bytes the CGs hold before encoding; a string longer than 2,048 bytes is not counted, only its 31-byte annex pointer | the memory of the seal and of a bulk load, which build the RG in memory |
| 4 GB in all (`rg_max_total_bytes`) | the bytes in place, and each annexed value's length | the delta store's row TOAST before a seal; one RG's annex, 4 files; how long one seal holds its row locks |

- **An RG is full at the first limit it reaches.** The seal, a
  bulk load and `rewrite_table` close an RG there
  (`rg_build_full`).
- **`row_bytes` gives both byte counts, of what the RG will
  hold.** A value of more than 2,048 bytes counts 31 bytes in
  place, its annex pointer, and its length in all, wherever it
  is in the delta store, in the row or in row TOAST. A value of
  2,048 bytes or less counts its length in both, also from row
  TOAST: the seal reads it back into its CG.
- **The commit's counts hold both** (`col_delta_t`), and queue
  the seal at either limit. The seal's first step checks both.
- **The scan's trigger counts tuples alone**, as today: it
  reads no value. So a delta store of long values waits for the
  counts of new rows after a restart.
- **A test sets each limit lower** (`cat_set_rg_bytes`, and
  `cat_set_rg_total_bytes` with `sm_set_rg_total_bytes`).
- **A value is at most 1 GB**, so an RG full in all holds at
  least 4 rows.

---

## 7. A CG with annex pointers

`cg_build` and `cg_open` (`sm2/src/col/cg.cc`):

- **A CG with any annex pointer uses plain encoding.**
- **`cg_build` gets the keys of the annexed values from the
  caller**: the key cut to 32 bytes, and the hash of the whole
  key. The pointer itself has no key.
- **Min and max stay right with cut keys.** Cutting is
  monotone: if a ≤ b, then cut(a) ≤ cut(b). So the min of the cut
  keys is the cut of the min. The zonemap cuts min and max to 32
  bytes today (`cg_minmax_max`), with `min_cut` and `max_cut`.
- **The filter is a bloom filter**, of the hash of each whole
  key. The bloom filter's hash goes into `sm2.h`, so the caller
  hashes with it. A CG with an annex pointer has no exact set:
  its keys pass 4 KB.
- **The distinct count counts hashes.**
- **`sorted` is false** for a CG with an annex pointer. Equal
  cut keys do not prove order.
- **`cg_open` checks each annex pointer**: its length, 31, and
  its vartag. It reads no annex.
- **`cg.cc` reads and writes no annex.** It links no sm1
  ([`../fx/FX_PLAN.md`](../fx/FX_PLAN.md#7-the-cg-reader-split)
  §7). The annex is a module of its own in sm2, `col/annex.cc`.
  Its read takes a function that reads a range of a file, so a
  worker of FX_PLAN can read an annex from its cache. A wrapper
  reads through `sm1::fileset_read`.

---

## 8. Reads

- **A scan hands out the annex pointer** in the tuple, not the
  value. sm2's tuple codec accepts vartag `0x41`, of 31 bytes
  (`sm2/src/tuple/tuple.cc`).
- **`sm_toast_fetch` reads either pointer**, by its vartag
  (`sm/src/sm.cc`). For an annex pointer it reads the record,
  in one or two ranges, and checks its CRC32C.
- **digres detoasts an annex pointer as a row TOAST pointer**:
  `VARATT_IS_EXTERNAL_SM` is true for both vartags
  (`dg/src/include/varatt.h`), and `detoast.c` calls
  `smstore_fetch_toast` for both.
- **`own_pointer` is not changed** (`smstore.c`). An update
  gives sm the old row's annex pointers back, and sm3 resolves
  them (§6).
- **ANALYZE counts an annexed value as too wide to sort**, and
  fetches none, as for row TOAST (`sm3/src/analyze/estimate.cc`).
- **ty takes no annex pointer**
  ([`../ty/DESIGN.md`](../ty/DESIGN.md) §3). The host fetches
  the value first. A columnar executor fetches the values of a
  CG with annex pointers before a ty operation on them.

---

## 9. The cases

| Case | What happens |
| --- | --- |
| row TOAST in the delta store | as today; the seal reads each value whole, and annexes a value past 2,048 bytes |
| update of a row of an RG | the new version goes to the delta store; sm3 reads each annex pointer digres gives back |
| update A → B → A | each write is a new delta row of values; nothing of the annex |
| delete, then insert again | a delete marker, then a new delta row; nothing of the annex |
| abort, savepoint rollback | annex files are on the transaction's file list from their creation; `fileset_discard` unlinks them |
| bulk load, then rollback | the same; the annex files of every RG of the load go |
| crash | the open unlinks `<rg_id>.<ver>.annex.*` of each pending file set with no committed or prepared put, as for CG files |
| 2PC across a restart | a prepared RG key keeps its annex files; `ROLLBACK PREPARED` unlinks them by the pending key of their file set |
| old RR snapshot, open cursor | the snapshot sees the old version, so GC keeps its annex |
| RC, read again | each statement fetches its own pointers, with its own snapshot |
| SSI | no change: SIREAD is on the RG key, not on files |
| GC watermark | the annex goes with its file set |
| RG compaction | copies each live value; the old version's annex goes with it |
| elimination | rows go to the delta store as values (§6) |
| `TRUNCATE`, `DROP TABLE` | the store's directory goes, annexes too |
| `ALTER` rewrite | `rewrite_table` reads each value, and builds new annexes in the new store |
| temporary table | annexes are under the temporary instance, as its CG files |
| undo-cap overflow | not affected: the file list is not undo |
| indexes, keys | a column store table has none |

---

## 10. The work

Each step is one commit on a `wip-` branch, with its tests.

1. **sm2: the annex pointer.** `annex_ptr_t`, `make_annex_ptr`
   and `parse_annex_ptr` in `sm2.h`, beside `toast_ptr_t`. The
   tuple codec accepts vartag `0x41`, of 31 bytes.
   → verify: sm2 unit tests of the pointer and of a tuple that
   holds one.
2. **sm1: append to a file set.** `fileset_append(session,
   storeid, rg_id, ver, name, bytes)` creates the file at the
   first call, lists it on the transaction's file list, and
   appends. `fileset_put` of that file set syncs each appended
   file and its directory, and closes it. An append after the
   put, or to a file that `fileset_write` made, is
   `SM_ERR_INVALID`. An abort closes and unlinks.
   → verify: sm1 unit tests: append then put; append then
   abort; append then savepoint rollback; append after put;
   the open after a crash before the put.
3. **sm2: the annex module.** `col/annex.cc`: a writer that
   appends records and gives pointers, and crosses into the
   next file; a read of a record by a range-read function, with
   its CRC32C check; a wrapper over `sm1::fileset_read`. The
   file size is a parameter, 2^30 in sm, so a unit test can use
   2^20.
   → verify: sm2 unit tests: a record in one file; a record
   that crosses; a record that ends exactly at 2^30; a bad
   CRC32C; a short file.
4. **sm2: a CG with annex pointers.** `cg_build` takes the cut
   keys and hashes of annexed values, and makes plain encoding,
   a bloom filter and `sorted` false. `cg_open` checks annex
   pointers.
   → verify: sm2 unit tests: a CG of mixed values; its zonemap
   and filter prune right; a CG with no pointer is as before.
5. **sm3: write annexes.** `rg_build_add` annexes values past
   2,048 bytes and reads annex pointers it is given; the rg_id
   is drawn at the first row; `rg_build_to_delta` reads back and
   unlinks; the RG key holds the annex bytes; `col_bytes` counts
   them. An RG is full at 4 GB in all too (§6.1).
   → verify: sm3 unit tests of the seal, a bulk load, RG
   compaction, elimination and `rewrite_table` with long values;
   an RG full in all before it is full in place, with the limit
   set lower.
6. **sm3: delta writes resolve annex pointers.** The update of
   a row of an RG, and elimination's moved-in rows, read each
   annex pointer. `need_values_fit` goes. ANALYZE counts
   annexed values as wide.
   → verify: sm3 unit tests; the rel tests of §10.1.
7. **sm: `sm_toast_fetch` reads annex pointers.**
   → verify: rel tests that fetch through `sm.h`.
8. **dg: the vartag.** `VARTAG_SM_ANNEX = 0x41` of 29 bytes in
   `varatt.h`, in `VARTAG_SIZE` and `VARATT_IS_EXTERNAL_SM`. A
   WORKNOTE step ([`../dg/CODE.md`](../dg/CODE.md) §10).
   → verify: dg tests of §10.1.
9. **Docs.** `COLSTORE.md` as §12 says, `sm2/VARLENA.md` §2,
   `FEATURELIST.md` and `NEXT.md`.
   → verify: none, docs only.

### 10.1 Tests by layer

- **mvcc (`sm1/mvcc`)**: no new scenario. The annex adds no rule
  of visibility: the file set key decides, as it does now.
- **sm (`sm2/test`, `sm1/test`, `sm3/test`)**: as the steps say.
- **rel (`rel/test/test_colannex.rel`)**:
  - positive: values of 2,048 and 2,049 bytes, 5 MB and 100 MB
    through the seal; RG compaction, then each value read back;
    an update of a sealed row with a long value left alone;
    elimination; a rewrite;
  - negative: abort and savepoint rollback of a seal and of a
    bulk load leave no annex file; an old snapshot reads the old
    version after compaction.
- **dg (`dg/test`)**: a `.sql` file: insert long text into a
  column store table, seal it, `length()` and `md5()` of each
  value; `INSERT ... SELECT` into a row store table; an update
  that leaves the long column alone; a row of 40 values of
  10 KB, which is refused today, read back whole.
- **Not testable**: a record that crosses a 2^30 boundary at the
  sm3, rel and dg layers. It needs more than 1 GB of data. sm2's
  unit test of step "sm2: the annex module" covers it, with
  2^20.

---

## 11. Details decided

The user took each of these as recommended:

| Detail | Decision | Why |
| --- | --- | --- |
| The CRC32C in each record | 4 bytes before the value | a CG has one; the pointer stays 31 bytes |
| The key of an annexed value | computed whole at write | the zonemap and the bloom filter need it; the cost is one `key_encode` of the value, which is in memory anyway |
| The missing value of `ADD COLUMN` past 2,048 bytes | refused, as today | it is put in place in every row of an RG without its CG, so the tuple's 64 KB limit binds |
| Compression of a record | none | sm2 does not build the compressed varlena form; a plan of its own |

---

## 12. What changes in COLSTORE.md

- The header: long values no longer make a row fail a scan.
- §2: the terms of §2 here; the longest value becomes the annex
  threshold.
- §4.1, §4.5: a file set holds annex files; an annex file is
  appended to until its file set key is put.
- §4.4: the RG key holds the annex's byte count.
- §5.1, §5.2: a CG may hold annex pointers, and then has plain
  encoding.
- §5.4: replaced by the annex.
- §6.1, §6.3: the zonemap and the filter of a CG with annex
  pointers.
- §7, §10.1, §10.4: an RG is full at 4 GB in all too.
- §10.1, §11: the seal and RG compaction write annexes.
- §15: the tests of §10.1 here.
