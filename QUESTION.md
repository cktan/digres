# Questions

## 11. Split the zonemaps out of the RG key? (2026-12-29)

**Answer (2026-12-29): B, accepted by the user.** It is on `main`.
Part B, two entries for each column, is dropped from
[`sm/COLENTRY_PLAN.md`](sm/COLENTRY_PLAN.md); its §9 says why.

**Question.** Part B gives each column of each row group (RG) two
entries of its own: a zonemap and its `ANALYZE` statistics. Its
reason was the cost of the RG key, which holds the zonemaps of
every column. Is it still wanted, now that the cost is measured?

A table of 1,000,000 rows in 100 RGs, with 100 columns, and one
with 3. Medians of two rounds, in ms:

| Query | 3 columns | 100 columns, now | 100 columns, option B |
| --- | --: | --: | --: |
| `sum(c1)` | 11.0 | 11.1 | 10.3 |
| `sum(c1)`, a bound that leaves one RG | 0.37 | 1.35 | 0.77 |
| `sum(c1)`, a bound that leaves no RG | 0.23 | 1.21 | 0.55 |

In the last query, 82% of the time decodes RG keys, and 6% reads
them from RocksDB. A scan of 2 columns decodes 100 zonemaps, two
strings each. So the bytes of the RG key are not the cost.

| Option | Gain | Cost |
| --- | --- | --- |
| A. Part B as planned: two entries for each column of each RG | the 0.98 ms, less a cursor for each bound; not built, not measured | about 20,000 keys where 200 are, for this table; `SELECT *` and `ANALYZE` read an entry for each column |
| B. Keep the RG key, and decode only the zonemaps that a scan asks for | 0.66 ms of the 0.98 ms | about 20 lines; the layout does not change |
| C. Nothing | nothing | nothing |

The split of the `ANALYZE` statistics has no use from SQL today:
digres refuses `ANALYZE t (a)` ("not supported yet"). A whole
`ANALYZE` of the wide table takes 95 ms.

**Recommended: B**, and drop part B of the plan. Take A up again
if a table has so many RGs that the read of their keys counts, or
when `ANALYZE t (a)` is built.

## 10. A rule's second query, and an RG that others wrote (2026-12-29)

**Answer (2026-12-29): A, accepted by the user.** `COLSTORE.md`
§9 states the case. **Correction:** digres cannot reach it. It
refuses `CREATE RULE`, and `CommandCounterIncrement()` takes a
new snapshot at READ COMMITTED. Only another client of sm can, by
a delete, `sm_stmt_advance` and a read in one statement.

**Question.** A deletes entry holds the deleted rows of a whole
row group (RG). At READ COMMITTED, a write puts its own deletes on
top of the newest entry. So the entry it writes also has the rows
that others deleted after the statement's snapshot. Should a later
query of the same statement, at the same snapshot, see those?

An example, with rows 5 and 7 in RG 1:

1. T, at READ COMMITTED, starts a statement that a rule rewrote
   into two queries. Its snapshot is 100.
2. U updates row 7 and commits at 105. Row 7's old copy in RG 1
   is dead. Its new version is in the delta store.
3. T's first query deletes row 5. The entry it writes has bits 5
   and 7.
4. T's second query reads at snapshot 100. The old copy of row 7
   is dead in the entry, and its new version is too new. The
   query misses row 7.

Only a query that follows a write at the same snapshot is so: a
rule's, by `sm_stmt_advance`. A trigger's, a function's, and the
next statement's take a new snapshot. REPEATABLE READ is not
affected, as the write fails with `SM_ERR_CONFLICT`.

| Option | Cost |
| --- | --- |
| A. Accept it, and say so in `COLSTORE.md` §9 | the case above |
| B. Fail such a write with a retryable error | READ COMMITTED statements fail for a write of another row |
| C. Keep the entry that the snapshot sees too, and give it, with the own deletes, to reads at that snapshot | a third bitmap for each version written, one more read of RocksDB at the first write, and a rule for when a snapshot is that one |

**Recommended: A.** Rules on a column store table are rare, and
the user accepted that writers of one RG meet. C can follow
later, with no change of what is stored.


## 9. Keep a scan's RocksDB iterator across transactions? (2026-12-19)

**Branch:** none. The recommended answer builds nothing; the work
is on `wip-lsmperf`.

**Question.** A probe of an LSM index makes a RocksDB iterator,
seeks it and frees it. q1 and q3 of `bench/` make one a
statement. pgbench runs a statement a transaction, so to save it
the session would keep the iterator after the transaction ends,
and refresh it at the next scan.

Measured with a prototype, not committed: the session kept the
last unchained scan's iterator, and the next scan on the same
column family took it, refreshed it, set its upper bound and
sought. Instructions a statement:

| Query | Now | Iterator kept | PostgreSQL | Ratio, kept |
| --- | --- | --- | --- | --- |
| q1 | 90.2k | 79.9k | 62.1k | 1.29 |
| q2 | 464.1k | 454.7k | 150.8k | 3.02 |
| q3 | 208.2k | 197.5k | 89.1k | 2.22 |

| Option | Saves | Cost |
| --- | --- | --- |
| A. Free it at the scan's end, as now | nothing | nothing |
| B. Keep it to the transaction's end | only for many scans a transaction | nothing new |
| C. Keep it in the session, refreshed at the next scan | about 10,300 a probe: 11% of q1, 5% of q3 | an idle session pins its SuperVersion: memtables flushed since, and SST files a compaction made obsolete, stay until its next statement |
| D. As C, and let go of it when the session has been idle 1 s | as C, for a busy session | obsolete files stay up to 1 s past a session's last statement; dg needs an idle timer that calls sm |

**Recommendation, not built:** D, once you approve the cost. It
holds disk for a bounded time, which CLAUDE.md says to ask about
first. Until then A stays. `git show ea896e29:LSM_DECISIONS.md` §4.4
has the details.

## 8. A delete older than the seal: how it hides the delta row (2026-11-22)

**Branch:** `wip-colstore2-1`.

**Question.** A REPEATABLE READ writer whose snapshot is older than
the seal of a row deleted it in its row group, and then still saw
it: its snapshot reads the delta row, live, and not the row group
(`COLSTORE.md` §16.1 asked this). How does the writer hide the
delta row from its own reads?

```sql
-- R: BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT count(*) -> 100
-- The seal moves the 100 delta rows into RG 1.
DELETE FROM ev WHERE _id = 5;   -- R: the marker in RG 1
SELECT count(*) FROM ev;        -- R: 100 before, 99 now
```

| Option | What changes | Cost |
| --- | --- | --- |
| A. Two writes of sm1 as it is: an empty version over the seal's tombstone, then its erase (`sm2::rel_hide_sealed`) | sm2 and sm3 | two writes, only for a delete by a writer older than the seal of its row |
| B. A new write of sm1, a tombstone over a sealed tombstone | a rule of sm1, and an mvcc scenario | one write; sm1 grows a fourth kind of sealed write |

**Recommendation, built:** A. It needs no rule of sm1: an insert
goes in over a sealed tombstone already (`s01`), and the erase is
of the transaction's own version. No other transaction sees the
empty version. An update needed nothing: its new version at the
delta key hides the old one.

**Answer (2026-12-12): A, confirmed.** The Column Store keeps
REPEATABLE READ writes, with `sm2::rel_hide_sealed` and the
shadow markers as built.

## 7. COLSTORE2: elimination takes the small RGs too (2026-11-21)

**Branch:** `wip-colstore2-1`.

**Question.** Elimination (`COLSTORE2.md` §6.8) is built. It now
also does what the merge of small RGs did, so the merge and its
moved markers are gone. Is this rule right for a small RG?

```sql
-- ev: rg 7, version 0, 10,000 rows; DELETE of 6,000 commits.
-- The sealer's job on rg 7: 4,000 live, under half of 10k, so
-- rg 7 is eliminated: its 4,000 rows go to the delta store as
-- moved-in versions, and rg 7 is gone. The next seal puts them
-- into a new RG with 6,000 other rows.
-- Before: rg 7 was merged with the small RGs next to it into a
-- new RG, with a moved marker for each row.
```

| Option | What changes | Cost |
| --- | --- | --- |
| A. Eliminate an RG under half live, as built | `rg_plan()` in `sm3/src/colstore/sealer.cc`; `merge_set()` and the old path of `col_compact` are gone | the rows of a small RG wait in the delta store, as rows, until the next seal |
| B. Keep the merge for small RGs | the old path stays, with its moved markers | moved markers are never erased (a sealed version); two kinds of compaction to keep correct |

**Recommendation, taken (the user said "eliminate only, no
merging"):** A. It has one way to move rows out of an RG. A writer older than the move finds the row by its `_id` in
the delta store, and first-committer-wins sees through the
moved-in version. Moved markers no longer leak.

Also built, and to know:

- **A writer by `_id` alone now hides the row from its own
  snapshot** after a compaction or an elimination, with a shadow
  marker. Before, its own scans of the old version still showed
  the row. The cost is one lookup by `_id` at the snapshot, only
  for a write that found the row in an RG. A write over a
  moved-in version is told by `sm1::wrote_over_moved_in`, at no
  cost to other writes.
- **`sm1::insert_sealed`** is no longer used by sm3. The mvcc
  scenario `s06` still tests it. Keep it until you decide; removing
  it removes `s06`, which needs your approval.

Built after: RG compaction no longer tries each row's lock, as a
row lock on `_id` survives the renumbering; a `FOR SHARE` holder no
longer stops it. Elimination keeps the tries: its write of the
row's delta key would wait for the holder. The restart pass of
the cleanup is built too: the sealer's first pass finds the old
versions whose hints a restart lost. A prepared writer still
holds the watermark back after a restart, so the cleanup waits
for it.

## 6. COLSTORE2: what versioned compaction keeps of the old one (2026-11-21)

**Branch:** `wip-colstore2-1`.

**Question.** RG compaction now writes the next version of a row
group in place (`COLSTORE2.md` §6.7). Three parts of the old
compaction stay for now. Are they to go next, in this order?

```sql
-- ev: rg 7, version 0, 10,000 rows; 2,000 deleted.
-- The sealer compacts rg 7: version 1, (7, 1), 8,000 rows,
-- renumbered; no moved marker. A FOR SHARE holder of one of its
-- rows makes the compaction give up, as before.
```

| Kept | Why | What would replace it |
| --- | --- | --- |
| a try of each live row's lock on delta key `_id` | row locks stay on `_id` (question 5), so a `FOR SHARE` holder still holds compaction off, as the tests of it say | nothing needed: a renumbering moves no `_id` lock; drop the tries, and change those tests |
| the old path, new row groups and moved markers, for a merge of small row groups and for version 3 | elimination (`COLSTORE2.md` §6.8) needs the moved-in version in sm1 | elimination, with `sm1::chain_insert_moved_in` and its mvcc scenarios |
| the moved markers of a row group that the old path compacted, never erased | a moved marker is a sealed version: `sm1::erase` fails on it | elimination, which writes no moved marker |

The cleanup of a version replaced in place is built (§6.9): the
sealer tries it each second, once no snapshot sees the version,
by `sm1::read_settled_versioned` on the version's `_id` filter
key. A restart loses its hints, and leaves those markers.

**Recommendation, built:** keep all three for this step: each is
correct, and the old path is what the tests cover. Next:
elimination; then drop the row-lock tries; then the restart pass
of the cleanup.

## 5. COLSTORE2: the place at insert waits (2026-11-21)

**Branch:** `wip-colstore2-1`, from `main` at `7e954535`.

**Question.** The plan of `sm/COLSTORE2.md` §9 draws a row's
place, `(rg_id, rno)`, at its insert, as its third step. A delta
row's value then begins with its place (§4). That changes the
value of every delta row, which sm2's row store paths read for
the column store and the row store alike: `tbl_read`, the scans,
TOAST, the seal. The other way is a second key for each delta
row, which costs every insert one more write. Is the place at
insert to be built before the validmap, the RG locks and the
versions?

```sql
-- With the place at insert: _id 900 is at (rg 7, rno 899) from
-- its INSERT; the seal keeps it, and its lock's name with it.
-- Without it: the row has no rno until the seal; its lock is on
-- delta key _id 900, before the seal and after it.
```

| Option | What changes | Cost |
| --- | --- | --- |
| A. Build it later; row locks stay on delta key `_id` | nothing in the delta store | the seal still try-locks each row and passes over a locked one; an insert still waits on nothing |
| B. Build it now, the place at the head of the value | every read of a delta row strips 12 bytes | a change across sm2's and sm3's row paths |
| C. Build it now, a key of its own for each delta row | the insert writes a second key | one more RocksDB write for every insert, a hot path |

**Recommendation, built:** A. The validmap, the fold, the RG
locks and versioned compaction need no place at insert. A row
lock on delta key `_id` does not move when RG compaction
renumbers a row group, so versioned compaction keeps every row
lock as it is. The steps built on this branch are, in order: the
place in the scan and the writes (§6.11) with markers keyed by
`(rg_id, ver, rno)`; then the RG lock, the validmap and the fold.

## 4. TABLESAMPLE on a column store table (2026-11-20)

**Branch:** `wip-colstore-31`, from `wip-colstore-30`.

**Question.** A sample scan (`TABLESAMPLE SYSTEM` or `BERNOULLI`)
reads rows by rising rowno, the `_id`. A column store table's scan
gives its row groups' rows, in `rg_id` order, then its delta
store's, so a row whose `_id` is below one already read is lost:

```sql
-- c: one row group, _id 1 .. 10000.
UPDATE c SET amount = 1 WHERE id = 1;  -- _id 1 to the delta store
SELECT count(*) FROM c TABLESAMPLE BERNOULLI (100);
    -- 9,999: the delta's _id 1 comes after _id 10000.
```

| Option | What changes | Cost |
| --- | --- | --- |
| A. Refuse it, SQLSTATE `0A000`, as SERIALIZABLE is | `smtable_scan_begin()` | no sample of a column store table |
| B. A sample scan in `_id` order | a scan of sm3 that merges the row groups' `_id` CGs and the delta store | a merge across every row group, for a query that is rare on an analytics table |

**Recommendation, built:** A. It is safe, and costs one test.
`ANALYZE` does not use it: sm samples a column store table itself
(`COLSTORE.md` §12.1). B can come when someone asks for it.

## 3. How digres names a row of a row group (2026-11-19)

**Branch:** `wip-colstore-10`, from `wip-colstore-9` at
`2f2e6f27`, the point to return to.

**Question.** A row of a row group is named by `(rg_id, _id)`.
digres's `RowKey` carries the `_id` alone, so an `UPDATE` or a
`DELETE` by it finds no row, and changes nothing, without an
error. Until this is decided, digres refuses `UPDATE`, `DELETE`
and row locks of a column store table. How does the row group
reach sm?

| Option | What changes | Cost |
| --- | --- | --- |
| A. The plan: a second system column, `_rg`, in the `RowKey` | slots (`tts_rg`), the planner's junk columns (`preptlist.c`, `appendinfo.c`), TID scans, `WHERE CURRENT OF`, the retry after `SM_ERR_UPDATED`; `_rg` becomes a reserved name in every table | the most code in shared PostgreSQL paths; no cost a row |
| B. sm finds it: a write by `_id` alone looks in the delta store, then in the row groups whose `_id` zonemap holds it | sm3's `tbl_update`/`tbl_delete`; dg drops its refusals | a lookup a row: the RG keys, and the `_id` CG of each RG that may hold it |
| C. The scan tells: when the scan that read the row is still on it, its row group is taken from the scan (`scan_at()` in `smstore.c`, `sm_row_scan_rg`); else B's lookup | `smstore_update`/`smstore_delete`, `tbl_scan_key`; B's lookup in sm3 | no cost for a scan feeding the write directly; a lookup for a plan that reorders rows (a join, a sort) |

**Recommendation, taken (the user said yes on C):** C. A plain `UPDATE ... WHERE` or `DELETE
... WHERE` is a scan under the write, which C serves at no cost.
It changes no PostgreSQL code outside `access/sm`, and reserves
no column name. B's lookup is its fallback, and is correct for
every plan.

It changes the plan's step 13: the row name is not carried in
the `RowKey`.

## 2. The seal's job: the builder queue, or a worker of its own (2026-11-19)

**Branch:** `wip-colstore-8`, from `wip-colstore-7` at
`a5ba2754`, the point to return to.

**Question.** The plan's decisions say the seal's job goes on the
builder queue, its jobs given a kind. Built, the job is a worker
of its own, the sealer (`sm/sm3/src/colstore/sealer.cc`), as the
btree reaper is. Keep it?

**Recommendation, taken:** keep the sealer. The builder's job is
an index's: its sets of active and building jobs and its waits
are keyed by index oid, and its worker loop checks the index's
state. A kind of job would change each of them, and every index
build with them. The sealer is 200 lines, one thread a catalog,
attached and detached beside the builder in `sm/src/sm.cc`, and
touches no index build.

**Alternative:** give the builder's jobs a kind, as decided: one
pool of threads for index builds, seals and, later, RG compaction.

## 1. Column store tables and SERIALIZABLE (2026-11-19)

**Branch:** `wip-colstore-q1`, from `wip-colstore-1` at
`bf7d7622`.

**Question.** The user said the Column Store may restrict
SERIALIZABLE if that gains much freedom. Restrict it how?

**Recommendation, taken:** a SERIALIZABLE transaction that reads
or writes a column store table fails with `SM_ERR_INVALID`,
which digres reports as a feature not supported
(`sm/COLSTORE.md` §9.1). What it frees:

- no SIREAD lock in a scan, so pruning and a later batch
  interface need no lock rule;
- no report to SSI of a delete that writes only a marker;
- no `sm1::ssi_write_range`, and no report of a bulk load's
  `_id`s: the plan's step "sm1, SSI for moves and loads" is gone.

**Alternative:** run a SERIALIZABLE transaction's reads and
writes of a column store table as REPEATABLE READ, with no
error. Scripts that set `default_transaction_isolation` to
serializable would then work, but SERIALIZABLE would no longer
mean serializable, silently.
