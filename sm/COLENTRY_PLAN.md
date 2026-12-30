# COLENTRY_PLAN: what RocksDB holds for each RG and each CG

Status: a plan of 2026-12-29. Step 1, the baseline, is done.
Part A is built and measured: §1.1 has the numbers. Part B
stopped at its baseline, which does not support it:
`QUESTION.md` 11 has the numbers, and the user decides.
[`COLSTORE.md`](COLSTORE.md) is the design of record.

The plan has two parts, and part A comes first:

- **Part A: one deletes entry for each row group (RG).** It
  replaces the delete marker of each row, and the fold.
- **Part B: two entries for each column group (CG).** One holds
  its zonemap, for scans. One holds its statistics, for
  `ANALYZE`. Today, one entry of each kind covers all the columns
  of an RG.

The user decided these points on 2026-12-29:

1. Deletes are kept for each RG, not for each row.
2. Two transactions that delete or update in one RG block each
   other. At REPEATABLE READ, the second one fails.
3. A CG has two entries, not one.
4. The deadlock with `FOR UPDATE` in §6 is accepted: sm1 finds
   it, and one transaction aborts.

Out of scope: the format of a CG file, the merge of small RGs,
and the filter keys, which have one entry for each CG already.

---

## 1. Why

`sum(a)` on 1,000,000 rows in 100 RGs, on a release build of
2026-12-29. Each time is the median of 21 runs, with the
fastest in brackets. The entries are the marker keys that one
query steps over, live and erased, from a counter in a build of
its own:

| Deleted | At once, ms | 60 s later, ms | Entries at once | Entries 60 s later | Live markers 60 s later |
| --: | --: | --: | --: | --: | --: |
| 0% | 9.7 (7.3) | 10.2 (7.3) | 0 | 0 | 0 |
| 0.5% | 10.7 (8.7) | 11.2 (8.5) | 5,000 | 5,000 | 5,000 |
| 1% | 11.2 (10.5) | 13.4 (10.6) | 11,600 | 20,000 | 0 |
| 6% | 18.4 (15.5) | 23.0 (17.0) | 63,000 | 120,000 | 0 |
| 19% | 32.8 (26.6) | 49.6 (33.7) | 197,600 | 380,000 | 0 |

- **To find the deleted rows is slow.** `col_markers()` takes 34%
  of the query at 6% deleted.
- **The fold makes a scan slower, not faster.** It erases each
  marker, and an erase is one more version of the key. So a scan
  steps over two entries for each deleted row, and finds no
  marker.
- **They stay.** A minute later, and after a `CHECKPOINT`, all of
  them were still there. How long they stay was not measured.
- **Each entry costs a scan about 70 to 110 ns.**
- **The copies of the bitmap take under about 10%.** The bits go
  to a `vector<bool>`, then to `dead`, then to `live`.
- **A row that is not valid costs almost nothing.** In an earlier
  run, a filter that dropped 6% of the rows took 13.5 ms, and one
  that dropped none took 12.9 ms.

For part B, the baseline shows that a scan of a wide table spends
its time on the decode of the RG keys, and not on their read:
`QUESTION.md` 11.

### 1.1 Part A, measured

The same runs, with the deletes entry, on 2026-12-29:

| Deleted | At once, ms | 60 s later, ms | Before, 60 s later, ms |
| --: | --: | --: | --: |
| 0% | 8.6 (7.0) | 8.6 (7.2) | 10.2 |
| 0.5% | 8.1 (7.4) | 8.3 (7.1) | 11.2 |
| 1% | 9.4 (7.4) | 8.6 (7.2) | 13.4 |
| 6% | 8.1 (7.3) | 8.9 (7.5) | 23.0 |
| 19% | 8.6 (7.0) | 9.4 (7.3) | 49.6 |

- **6% deleted costs 3% more than 0%**, a minute later. The goal
  was 10% at most.
- **The medians move by about 1 ms from run to run**, so the
  rows of this table differ by little more than noise.

What a writer pays, on the same 1,000,000 rows in 100 RGs. Each
number is the median of 4 runs, in ms:

| Work | Before | Deletes entry |
| --- | --: | --: |
| one `DELETE` of 5% of the rows | 565 | 250 |
| one `UPDATE` of 5% of the rows | 880 | 565 |
| 2,000 deletes of a row in one RG, one transaction | 1,395 | 970 |
| 2,000 deletes of a row over all RGs, one transaction | 1,030 | 1,040 |
| 2,000 deletes of a row over all RGs, a transaction each | 3,635 | 3,785 |
| 8 sessions, 1,000 deletes each over all RGs, a transaction each | 1,510 | 1,585 |
| 8 sessions, 1,000 deletes each in one RG, a transaction each | 2,890 | 11,405 |

- **Sessions that write one RG are 4 times slower.** Each waits
  for the commit of the one before it, so their commits do not
  share a write to the disk. This is the cost that §2 accepts.
- **A delete of one row costs about 4% more**, which is less
  than the runs differ.

---

## 2. A worked example

Table `ev(id int8, day date, amount int4)` has RG 7, at version
0, with 10,000 rows. Transaction T1 runs:

```sql
DELETE FROM ev WHERE id IN (3, 5);   -- rno 3 and 5 of RG 7
```

| | Keys that T1 writes |
| --- | --- |
| today | marker `(7, 0, 3)` and marker `(7, 0, 5)` |
| part A | deletes entry `(7, 0)` = `{2, bits 3 and 5}` |

T2 then deletes `rno` 9 of RG 7, before T1 commits:

1. T2 waits for the lock of RG 7.
2. T1 commits.
3. At READ COMMITTED, T2 reads the newest entry, adds bit 9, and
   writes `{3, bits 3, 5 and 9}`.
4. At REPEATABLE READ, T2 fails with `SM_ERR_CONFLICT`.

Step 4 is needed for correctness. T2's snapshot must see rows 3
and 5. If T2 wrote an entry with bits 3, 5 and 9, it would read
its own entry, and rows 3 and 5 would be gone.

---

## 3. The keys

`ver` is the version of the RG. `att` is `be16(attnum + 1)`, as
in the filter keys, so the `_id` CG is 0. Each key is versioned
and ends in `~wts ‖ ~seq`.

| Entry | Key | Value | Change |
| --- | --- | --- | --- |
| RG key | class `0x05`: `rg_id ‖ ver` | rows, `_id` range, dropped set, `_id` CG's size and CRC, bytes of all files, list of attnums | loses its data for each CG |
| deletes | relid `0x0003`: `rg_id ‖ ver` | format, dead count, validmap | was the validmap |
| zonemap | relid `0x0007`: `att ‖ rg_id ‖ ver` | min, max, nulls, file size, CRC | new |
| CG statistics | relid `0x0006`: `att ‖ rg_id ‖ ver` | sketch, values of the stored rows | was one for each RG |
| filter | relid `0x0004` | as now | none |
| marker | relid `0x0002` | | removed in part A |

- **`ver` stays in the deletes key.** RG compaction gives rows
  new numbers, and an old snapshot still reads the old version.
- **An RG with no deleted row has no deletes entry.**
- **The dead count saves a count of the bits.** The sealer uses
  it to decide on a compaction.
- **The deletes entry holds no other statistics.** A delete
  rewrites it. A zonemap and a sketch never change.
- **`att` comes first in part B's keys.** All the zonemaps of one
  column are then one range of keys.
- **The RG key keeps the list of attnums.** Without it, a column
  added since looks the same as an entry that is lost. A listed
  CG with no entry is `SM_ERR_CORRUPT`.
- **There is no migration.** No database exists that must be
  kept.

---

## 4. Part A: the deletes entry

### 4.1 The transaction's own bits

A write of the whole entry for each row would write 12.5 MB to
delete the 10,000 rows of one RG. So sm3 collects the bits in
memory, and writes an entry once a statement.

For each `(table, rg_id, ver)` that it changes, a transaction
keeps:

| Field | What it is |
| --- | --- |
| `base` | a bitmap of the rows that others had deleted when it took X on the RG: 8 rows a byte, as the validmap |
| `own` | a bitmap of the rows that this transaction deleted |
| `written` | true if the store has an entry that the transaction sees |
| `dirty` | true if `own` has a bit that is not written yet |

- **The memory is two bits for each row of the RGs it changes**:
  25 MB for a delete of 100,000,000 rows. It needs no limit and
  no spill.
- **An undo list serves the savepoints.** While a savepoint is
  set, each new bit is also put on a list. A rollback to the
  savepoint clears the bits put on the list since.

### 4.2 A delete of a row in an RG

`mark_deleted()` in `sm3/src/table/table.cc` becomes:

1. Take X on the RG's lock name. It was IX.
2. Take X on the row's `_id`, as now.
3. Find the newest place of the row, as now (`newest_place()`).
4. At the transaction's first change of this RG version, compare
   the newest entry with the one that the snapshot sees. Above
   READ COMMITTED, if they differ, fail with `SM_ERR_CONFLICT`.
5. Test the row's bit:
   1. It is in `own`, and the statement does not see it: fail
      with `SM_ERR_SELFMODIFIED`.
   2. It is in the newest entry, and not in `own`: fail as now
      (`row_gone()`).
6. Set the bit in `own`, and set `dirty`.
7. If the snapshot sees the row in an older version, do steps 4
   and 6 for that version too.

- **The RG's lock comes before the row's.** T1 holds RG 7. If T2
  took row 5 and then waited for RG 7, a delete of row 5 by T1
  would be a deadlock.
- **A write by `_id` alone must change its order.** `col_write()`
  locks the row first, to find its RG. It must find the place
  with no lock, lock the RG and the row, and then find the place
  again. If the RG is another one, it starts again.
- **Step 7 replaces the shadow marker.** `shadow_seen()` does the
  same after a write over a moved-in version, and must take X on
  the RG first.

### 4.3 The flush

The flush writes each dirty entry, and is one function:

1. If a statement runs, begin an inner one (`stmt_begin(s,
   outer)`).
2. For each dirty entry, OR `base` and `own`, count the bits, and
   write the entry with `sm1::insert` or `sm1::update`. `base`
   needs no new read, as X on the RG keeps it the newest.
3. If the update fails with `SM_ERR_UPDATED`, read the newest
   entry (`sm1::read_latest`), and update again. At READ
   COMMITTED, sm1 asks this of a write over a commit that is newer
   than the transaction's begin.
4. Clear `dirty`, and end the inner statement.

The flush runs before each of these:

| Event | Why |
| --- | --- |
| a statement begins, inner ones too | it must see the writes before it |
| a statement ends, inner ones too | the next one must see its writes |
| the statement's mark moves (`stmt_advance`) | the next query of a rule must see them |
| a delete with no statement running | the next read must see it |
| a savepoint is set | the write must be older than the savepoint |
| a prepare or a commit | the write must be in the transaction |

- **The flush needs a statement of its own.** An outer statement
  can flush twice. sm1 fails the second write of one key by one
  statement with `SM_ERR_SELFMODIFIED`.
- **DDL needs no rule.** It is a statement, so nothing is dirty
  when it starts.
- **sm1 does not change.** X on the RG keeps other writers of the
  entry out until the commit.

### 4.4 The scan

`col_dead()` reads one entry, and expands it:

1. Read the deletes entry at the snapshot. If there is none, the
   RG has no dead row, and nothing is made.
2. Expand the bits to bytes of `TY_VEC_NOTVALID`, in one
   function that uses vector instructions.
3. Give fx that array as `fx_batch_t::dead`.

- **To ask if any row is dead, OR the words.** Read the array 8
  bytes at a time, OR the words together, and compare the result
  with 0. It has no branch for each word. Load each word with
  `memcpy`, and take the last bytes, under 8, on their own.
- **A whole RG does not need that test.** No entry, or a dead
  count of 0, gives the answer. The test is for a block of an RG
  that has some dead rows, and for flags that have no count.
- **No code of this plan uses `vector<bool>`.** It uses
  `vector<uint8_t>`, by the user's rule. So the type changes in
  `rg_read_t::deleted`, `col_dead()`, `sm_vec_scannxt()`,
  `smstore_next_vec_batch()` and their callers.
- **The other uses in the files that the plan changes go too**,
  such as the lists of columns in `colstore.h` and `filter.cc`.
- **The copy in `fx_scan.c` goes.** `prepare_batch()` in fx
  copies the bytes with `memcpy`, and `fx.h` says that a dead
  row's byte is `TY_VEC_NOTVALID`.

### 4.5 What goes, and what stays

| Part | After |
| --- | --- |
| delete markers, `col_markers()`, `marker_key()` | removed |
| the fold: `col_fold()`, its queue and its counts, `SM_RG_FOLD` | removed |
| `need_not_folded()` | becomes the test of the bit, §4.2 step 5 |
| RG compaction, elimination | stay; X on the RG, NOWAIT, as now |
| the trigger at 20% dead | stays; the dead count gives it, at commit and in a scan |
| the cleanup of an old version | stays; erases one deletes entry |
| `col_orphans()` | reads the deletes entries alone |

---

## 5. Part B: the entries of a CG

### 5.1 The zonemap entry

A scan with the bound `day > '2026-12-01'` that reads `amount`:

1. List the RG keys at the snapshot, as now.
2. Open a cursor on the zonemaps of `day`, one range of keys.
3. Go through both in the order `(rg_id, ver)`, and drop each RG
   whose zonemap cannot match.
4. For each RG that is left, read the zonemap entry of `amount`,
   for its file's size and CRC.

- **A column with a bound uses a cursor.** One that is only read
  uses a point read for each RG that is left.
- **The `_id` CG has no zonemap entry.** Every scan reads that
  CG, so its size and CRC stay in the RG key.
- **`col_bytes()` reads the RG keys alone.** They hold the bytes
  of all files.

### 5.2 The statistics entry

- **The stored rows must stay whole rows.** Each CG stores its
  values of the same 30 rows, in the same order. The entry with
  `att` 0 holds the `rno` of each.
- **`ANALYZE` then works by column:**
	1. Read the entries with `att` 0. Leave out the dead rows, and
	   let the reservoir pick `(rg_id, ver, index)`.
	2. For each column, scan its range of keys once. Merge the
	   sketches, and take the values of the rows picked.
- **`ANALYZE t (a)` reads the entries of `a` alone.**

### 5.3 What writes and erases them

- `rg_build_flush()` puts the entries with the RG key, in one
  transaction. So the seal, a bulk load, RG compaction and
  `rewrite_table` all write them.
- `rg_job_t::end` erases them, by the RG key's list of attnums.

---

## 6. What it costs

| Cost | Today | After |
| --- | --- | --- |
| two writers in one RG, READ COMMITTED | both run | the second waits for the first's end |
| the same at REPEATABLE READ | both run | the second fails, on other rows too |
| two writers that take two RGs in opposite order | both run | a deadlock; one aborts |
| `FOR UPDATE` of a row, then its update, while another writer holds the RG and wants the row | the other waits | a deadlock; one aborts |
| a prepared transaction | blocks its rows | blocks every delete and update in its RGs |
| a statement that deletes one row | about 20 bytes | about 1,250 bytes, mostly zeros |
| N such statements on one RG | N keys | N versions of the entry, until GC |
| keys of 100 RGs of 100 columns, but the filters | 200 | about 20,000 |
| `SELECT *`, and `ANALYZE` of every column | one entry an RG | one entry a CG |

- **Many small updates at once become slow.** A writer holds up
  to 10,000 rows until its commit. The user accepted this, as a
  column store table is for analytics.
- **An insert is not affected.** Neither is a write of a row in
  the delta store. Neither takes a lock on an RG.

---

## 7. The cases

| Case | What happens |
| --- | --- |
| a row is updated, `A -> B -> A` | the first update sets the bit; the row is then in the delta store, and no later one touches the entry |
| delete, then insert of the same values | a new `_id`; the entry does not change |
| abort | the entry's version is dropped as any write's; the memory is freed |
| rollback to a savepoint | sm1 undoes the entry; the undo list clears the bits of `own` |
| past sm1's undo limit | as now: `SM_ERR_UNDOLIMIT` |
| crash | an entry is a committed write or none; bits in memory belong to no commit |
| prepare, then a restart | the entry and X on the RG are in the prepared record; the sealer gives up on the RG |
| an old REPEATABLE READ snapshot reads | it reads the entry's version at its snapshot |
| READ COMMITTED finds its row changed | the bit is in the newest entry; it reads the row again, as now |
| a read at READ COMMITTED after a write and `sm_stmt_advance`, at the same snapshot; digres makes none | it sees the rows that others had deleted when the first took the RG, and can miss a row updated since: accepted, `COLSTORE.md` §9 |
| a cursor open across a delete of its own transaction | its view is fixed, so it does not see the bit |
| a trigger or a function deletes in the same RG | an inner statement: a flush before it and after it |
| RG compaction between the snapshot and the write | the bit goes in both versions (§4.2 step 7) |
| elimination between the snapshot and the write | the row is written in the delta store, and the bit in the old version |
| the GC watermark | the cleanup erases an old version's entry, as now |
| `TRUNCATE`, `DROP TABLE`, a rewrite | the store goes, with its entries |
| `ADD COLUMN` | no entry, and not in the list: the missing value |
| `DROP COLUMN` | the entries stay until the RG is written again |
| a bulk load that rolls back | its entries are undone as its RG keys are |
| a long value (annex) | no change: compaction drops a dead row's value |
| SERIALIZABLE, indexes | a column store table has neither |
| a temporary table | the same code |

---

## 8. The steps

Each step is one commit on a `wip-` branch, and passes its
suites. Benchmarks use the release build.

**Part A**

1. **Record the baseline.** Time `sum(a)` at 0%, 0.5%, 1%, 6% and
   19% deleted, right after the delete and one minute later.
   Count the marker keys, live and erased, that a scan passes.
   → done on 2026-12-29: §1 has the numbers.
2. **Pass dead rows as flag bytes.** Do §4.4, with the markers
   still there. → verify: the suites pass; the same times, or
   better.
3. **Lock the RG before the row.** Take X in place of IX, and
   change the order in `mark_deleted()` and `col_write()`.
   → verify: a `.rel` test in which two writers of one RG block,
   and one in which the old order would be a deadlock.
4. **Write the deletes entry in place of the markers.** Do §4.1
   to §4.3, and read the entry alone. → verify: a `.rel` test for
   each case of §7 that part A touches.
5. **Remove the fold and the markers.** Do §4.5. → verify: no
   code or document names them; the suites pass.
6. **Measure again.** → verify: 6% deleted costs at most 10% more
   than 0%, and a scan with no deleted row is not slower. → done
   on 2026-12-29: §1.1.

**Part B**

7. **Record the baseline of a wide table.** Use 100 columns and
   100 RGs, and a narrow table of 3 columns. Time a scan of 2
   columns, a bound that drops 99% of the RGs, `SELECT *`,
   `ANALYZE`, and the load. → verify: the RG key's read is a cost
   that matters. If it is not, stop, and ask the user. → done on
   2026-12-29: it is not, `QUESTION.md` 11.
8. **Split the zonemaps out of the RG key.** Do §5.1. → verify:
   the suites pass; the wide table gains, and the narrow one is
   within 5%.
9. **Split the statistics by CG.** Do §5.2. → verify: `ANALYZE`
   gives the same statistics as before on the same table.
10. **Correct the documents.** `COLSTORE.md` §4.3, §4.4, §6, §8,
    §9, §11 and §12, `GLOSSARY.md`, `COLSTATS_PLAN.md` §3, and
    §3.4 of `COLSTORE_REVIEW.md`, "Deleted rows are expensive to
    read". Steps 4 and 5 correct what they change themselves.

---

## 9. The tests

| Layer | What it tests |
| --- | --- |
| mvcc | nothing new: sm1 does not change, and a scenario there cannot name an RG |
| sm3 unit | the bitmap, its flush and undo list; the encoding of each entry; a lost entry is `SM_ERR_CORRUPT` |
| `rel` | two sessions in one RG at each level, savepoints, prepare, compaction and elimination under an old snapshot, inner statements |
| dg | `DELETE` and `UPDATE` with triggers, cursors and `FOR UPDATE`; `ANALYZE` of one column |

**Some tests of today must change.** `test_colstore.rel`,
`test_colstore_jobs.rel`, `test_colstore_savepoint.rel` and
`test_colstore.cc` name markers or the fold. Where two writers of
one RG both go through today, the expected output changes too.
Show the user each such change.

---

## 10. What was not chosen

- **Keep a marker for each row, with a fold number in its key.**
  A scan skips the markers folded before. Writers of one RG do
  not block, but a scan still reads up to 100 keys for each RG,
  and the fold stays.
- **Merge the bits at the commit, under a short lock.** Writers
  of one RG do not block. But sm1 has no step before its commit
  for this, and a prepared transaction would need its bits in
  its record. It can follow later, with no change of the entry.
- **One entry for each CG.** A scan that prunes would read each
  sketch, up to 641 bytes, to use about 50.
- **Everything in the RG key.** Each delete would write every
  zonemap and sketch again. A file set key is also put once, as
  its versions decide when the files are deleted.
