# MVCC_BUG: a committed row can read as aborted

This is a report on issue 1.91 ([`ISSUE.md`](ISSUE.md)), as of
2026-12-31. The bug is reproduced, and fixed. The report tells of
the code as it was before the fix, but for §5 and §6.
[`MVCC_BUG.html`](MVCC_BUG.html) tells the same in pictures and
animated steps: open it in a browser.

## Prologue: how MVCC is meant to work here

This part is for a reader who knows databases, but not this code.
It describes the design as intended, with no fault in it. The
report itself starts at §1. The full design is in
[`sm/MVCC_OVERVIEW.md`](sm/MVCC_OVERVIEW.md).

digres is a fork of PostgreSQL on a storage stack of its own,
`sm`. The MVCC is in `sm`. RocksDB below it is only a durable,
ordered key-value store: it knows nothing of transactions here.

### Terms

| Term | Meaning | Nearest thing in PostgreSQL |
| --- | --- | --- |
| `xid` | a transaction's id, taken at its first write | `xid` |
| `commit_ts` | the timestamp a transaction takes when it commits; one counter gives every `xid` and `commit_ts` | none: commit order is not in the `xid` |
| snapshot | one number: it sees what committed at or before it | a list of running `xid`s |
| version | one value of a row, with a header that names its writer | a heap tuple |
| CURR | the key that holds a row's newest version | none |
| OLD | the keys that hold a row's older versions, linked from CURR | older tuples in the heap; closer to InnoDB's undo |
| chained store | a store that keeps rows in CURR and OLD; every table is one | the heap |
| versioned store | a store where each version has a key of its own, as in an LSM index | none |
| active table | the running transactions, in memory | `ProcArray` |
| status record | an entry in `CF:txn` that says a transaction committed | a transaction's bits in `pg_xact` |
| commit cache | recent `xid` to `commit_ts` pairs, in memory, of a fixed size | the `pg_xact` buffers |
| stamp | a `commit_ts` written into a version's header, in place of the `xid` | a hint bit, or a frozen tuple |
| watermark | the oldest live snapshot; all snapshots see what committed at or below it | `OldestXmin` |
| compaction filter | code that RocksDB runs on each entry it compacts; it drops dead versions and stamps old ones | the work of `VACUUM` |
| sweep | the job that deletes status records no version needs | the truncation of `pg_xact` after a freeze |
| read epoch | a count of the readers now at work, so that the sweep can wait for them | none |
| latch | a mutex on one key, held while a write checks the key and writes it | a buffer lock |
| timestamp lease | a block of timestamps reserved by one synced write; its renewal can stall a write | none |

The PostgreSQL column is a guide, not an exact match. Two-phase
commit is left out of this prologue.

### Writing and committing

1. **Write.** A transaction puts its new version into RocksDB at
   once, before it commits. The header holds its `xid`, as there
   is no `commit_ts` yet.
2. **Commit.** It takes a `commit_ts`, and writes one status
   record, `xid → COMMITTED, commit_ts`. The sync of that record
   is the commit. It does not go back to its versions.
3. **Abort.** It writes nothing. A crash is the same as an abort.

So a version does not say if its writer committed. A reader must
find that out.

An update of a row does two things in one atomic batch. It copies
the version in CURR to a new OLD key, and it puts the new version
in CURR with a link to that OLD key. If the update aborts, the
link leads readers back to the old version.

### Reading

A reader takes the version in CURR, and asks for its writer's
fate, in this order:

1. The header has a stamp: committed, at that `commit_ts`.
2. The active table has the `xid`: still running.
3. The commit cache has the `xid`: committed.
4. `CF:txn` has a status record: what the record says.
5. Nothing knows the `xid`: **the writer never committed, and the
   version is dead.**

The version is visible if its writer committed at or before the
reader's snapshot, or if it is the reader's own write. If it is
not visible, the reader follows the link to OLD, and asks again.

The rule for an unknown `xid` makes aborts and crash recovery
free, as there is nothing to undo. But it has a price: **a
missing status record means "aborted".** To delete a record too
early is to abort a committed transaction after the fact.

### Deleting status records safely

Each writing transaction leaves a status record, so `CF:txn`
grows for ever unless something deletes them. A record can go
once nothing will ask for it again. The question can come from
two places:

- **A version stored in RocksDB** that still carries the `xid`.
- **A reader's hands.** The reader took its copy of the version
  before the stored one was stamped.

The sweep closes both, in this order:

1. **Note the watermark.** Call it `W0`.
2. **Stamp.** Compact every store in full. The filter stamps or
   drops every version committed at or below `W0`. This closes
   the first place.
3. **Wait.** Start a new read epoch, and wait until the readers
   of the old one have left. A reader enters an epoch before it
   reads, and leaves once it has resolved what it read. This
   closes the second place.
4. **Delete** the status records with `commit_ts <= W0`.

From then on, a reader of these versions finds a stamp, and never
needs the record.

### An example, with no fault

| Event | CURR | OLD | Status record of T1 |
| --- | --- | --- | --- |
| T1 (`xid` 80) inserts `v1` | `v1`, `xid` 80 | | none |
| T1 commits at 90 | `v1`, `xid` 80 | | committed at 90 |
| the sweep stamps `v1` | `v1`, stamp 90 | | committed at 90 |
| the sweep deletes the record | `v1`, stamp 90 | | none |
| T2 (`xid` 101) updates the row | `v2`, `xid` 101 | `v1`, stamp 90 | none |
| T2 aborts | `v2`, `xid` 101 | `v1`, stamp 90 | none |

A reader now finds that `xid` 101 is unknown, so `v2` is dead. It
follows the link to `v1`, whose stamp says "committed at 90". The
row is still there, as it must be.

All depends on one thing: **`v1` in OLD has its stamp.** The bug
is a case where it does not.

## 1. Summary

- **The bug:** when an update overlaps a sweep of `CF:txn`, the
  row's old, committed version can be written back as if its
  writer had aborted.
- **The damage:** if the update then aborts, the committed row is
  lost for good. If it commits, an older snapshot misses the row.
- **The cause:** the proof that makes the sweep safe assumes that
  a committed version is written once. A chained store copies it.
- **How likely:** very rare. No run lost a row with the default
  timestamp lease. But the loss is silent.
- **The fix:** stamp the copy with the commit timestamp that the
  write has already found. It costs no time: it removes a lookup.

## 2. What goes wrong

T1 inserted `v1` and committed, as in the prologue's example.
This time T2's update overlaps the sweep.

| Step | T2, the update | The sweep, and others |
| --- | --- | --- |
| read | `chain_latest()` reads `v1`, unstamped. It finds T1 committed, and leaves its epoch. | |
| sweep | | The pass stamps the `v1` stored in CURR. No reader is left in the old epoch, so T1's status record is deleted. |
| evict | | Other transactions take T1's slot in the commit cache. |
| copy | `stamp_copy()` asks for T1's status again. The answer is "dead". | |
| write | `v1` goes to OLD, unstamped, with the `xid` of T1. | |

The stamped `v1` in CURR is overwritten by the same write. The
only copy left names a writer that nothing knows.

- **Both the sweep and the eviction are needed.** With the sweep
  alone, the commit cache still answers. With the eviction alone,
  the status record does. The issue did not name the eviction.
- **What makes the window longer.** Between the read and the
  copy, the write takes a timestamp, and an `xid` if it is the
  transaction's first write. Now and then, that renews the
  timestamp lease with a synced write to disk.
- **The latch does not help.** T2 holds the key's latch all the
  time. The sweep does not take it.

### 2.1 The damage

| T2 then | Result |
| --- | --- |
| commits | A snapshot older than T2 does not see the row. Newer ones correctly see `v2`. |
| aborts | Every reader sees no row. The Garbage Collector later deletes `v1`. |
| rolls back to a savepoint | The same as an abort. |

An aborted update must change nothing, so the last two break
atomicity and durability. No error is raised, and nothing is
logged.

A delete goes through the same code in `chain_write()`, so it has
the same fault.

## 3. Which part of the design failed

The visibility rule and the read epochs are sound. The failure is
in the proof of the sweep, [`GC.md`](sm/GC.md) §8.1. It says:

> Every committed version with `commit_ts <= W0` was already in
> RocksDB when the pass began.

The pass visits what is in RocksDB, so it stamps all of them, and
the status records can go.

1. **2026-09, the proof is made.** All stores were versioned. A
   version was written once, before its commit. The proof held.
2. **2026-10-24, chained rows arrive (`a5124183`).** An update
   now writes a second copy of a committed version. The copy can
   go in after the pass, which then never visits it. The proof
   was not changed.
3. **2026-11-04, a repair (`88bddc01`).** A review found the
   hole. `stamp_copy()` was added, so that a write stamps its own
   copy. The idea is right, but the function looks up the status
   a second time, after the read epoch has ended.

The repair broke a second assumption, in `GC.md` §8.3: a reader
leaves its epoch "once it is done resolving what it read". A
write that copies a version is not done until the copy has its
stamp.

**The rule that was missing:** a copy of a committed version must
be stamped, and the stamp must come from a status found in the
read epoch in which the version was read.

PostgreSQL has no such case: an update leaves the old tuple where
it is, and does not copy it.

## 4. Evidence

### 4.1 The unit test

`sm/sm1/test/test_chain.cc`, "a CF:txn sweep that overlaps an
update leaves the committed row readable". A hook in the debug
build, `g_copy_hook`, runs the sweep and the eviction at the
exact point of the race.

| Case | Before the fix | With the fix |
| --- | --- | --- |
| the update commits, an older snapshot reads | fails | passes |
| the update aborts | fails | passes |
| rollback to a savepoint | fails | passes |
| a delete aborts | fails | passes |
| the update is over a dead version in CURR, and aborts | fails | passes |
| control: the sweep alone | passes | passes |
| control: the eviction alone | passes | passes |

The case of a dead version needs an unstamped version in OLD, as
a database written before `88bddc01` can hold. The test plants
it.

Two more tests came with the fix: a rollback that puts an
unstamped version back, and a write over a version that `sm`
moved in, whose two timestamps differ. Each part of the fix was
taken out in turn, and each time a test failed.

### 4.2 Threads, with no hook

Each writer updates its own key, commits, updates it again, and
aborts. It then reads the key. One thread sweeps without a pause.
The commit cache has 2 entries, not 65,536.

| Writers | Timestamp lease | Pause between updates | Code | Tries | Rows lost |
| --- | --- | --- | --- | --- | --- |
| 64 | 7 | none | before | 59,897 | 5 |
| 64 | 7 | 0 to 60 ms | before | 41,766 | 0 |
| 200 | 7 | 0 to 60 ms | before | 50,434 | **523** |
| 64 | 1,000,000 (default) | none | before | 506,408 | 0 |
| 200 | 1,000,000 (default) | none | before | 779,861 | 0 |
| 200 | 1,000,000 (default) | 0 to 60 ms | before | 156,707 | 0 |
| 64 | 7 | 0 to 60 ms | trial fix | 39,028 | 0 |
| 200 | 7 | 0 to 60 ms | trial fix | 51,643 | 0 |
| 64 | 7 | 0 to 60 ms | the fix | 31,054 | 0 |
| 200 | 7 | 0 to 60 ms | the fix | 39,603 | 0 |

- **What this shows:** the race is real, and needs no hook.
- **What it does not show:** a rate in production. The settings
  were chosen to make the race likely. The runs with the default
  lease do not prove that the race cannot happen there.
- **The trial fix** was an earlier form of the fix, with the same
  idea.
- Only the rows of 200 writers and a lease of 7 tell much about
  the fix: 523 rows lost before it, and none after it.

### 4.3 `chain_restore()` does not start the fault

The issue also named `chain_restore()`, which a rollback calls.
It can only pass on a copy that is already bad. The version it
puts back was stamped when it moved to OLD, or is the
transaction's own. Over sm1's unit suite, it never met an
unstamped version of another transaction.

Two exceptions are possible in theory, and were not tested:

- A read error on `CF:txn` makes `stamp_copy()` leave the copy
  unstamped, and report nothing.
- A database written before `88bddc01` can hold unstamped copies.

## 5. The fix

`chain_latest()` knows T1's commit timestamp, and found it inside
its epoch. The write keeps it, and stamps the copy with it. This
is the simpler form that the epilogue asks for.

1. **Stamp from what was found.** `chain_write()` gives
   `c.commit_ts` to `stamp_copy()`, at both places where it
   copies a version to OLD. It does not ask for the status again.
2. **Keep the two timestamps apart.** The conflict check of a
   sealed version uses a local `conflict_ts`. So `c.commit_ts`
   stays the writer's own.
3. **Assert it.** A debug build checks that no version of another
   transaction goes to OLD without a stamp.
4. **Tighten `chain_restore()`.** It holds a read epoch, fails if
   it cannot read the status, and stamps the unlinked OLD entry
   too.
5. **Correct the documents.** `GC.md` §8.1 now has the case of a
   copy, and the rule of §3 above. `GC.md` §8.3, `ROWSTORE.md`
   §3.7 and `DBMGR.md` §6.6 follow it.

| Option | Cost on the write path | Closes the bug |
| --- | --- | --- |
| **stamp with the timestamp already found** (done) | one status lookup less | yes |
| hold the read epoch until the copy is written (the issue's proposal) | a longer epoch for each write, also over a lease renewal | yes, by reading; not tried |

The fix prevents new damage. It does not bring back a row that is
already lost, and the Garbage Collector may have deleted it.

## 6. Open points

- **No way to find old damage.** Nothing finds out if an existing
  database has lost a row in this way.
- **No test at the level of SQL, or in the mvcc scenarios.** The
  race needs a hook inside sm1, which neither can set.

## Epilogue

This is the review of the fix as first proposed, which kept the
timestamp in a new field, `writer_ts`. All of it is done, in the
simpler form at the end (§5).

### Suggestions

The proposed fix is sound. Stamping from `writer_ts` removes a
status lookup on each chained write, keeps the read epoch off
timestamp lease syncs, and keeps `writer_ts` separate from
`commit_ts` for sealed versions. Four details make it complete:

1. **Stamp at both copy sites in `chain_write()`.** Update both
   the `c.head` copy to OLD and the `c.version` copy to OLD
   under a dead CURR. Both copy the version that `chain_latest()`
   resolved, so `c.writer_ts` applies to both (`0` only for the
   transaction's own version).
2. **Tighten `chain_restore()`, and remove the old
   `stamp_copy()`.** `chain_restore()` currently calls
   `stamp_copy()` with no read epoch and ignores `XCT_ERROR`. It
   also pushes `keep`'s OLD id onto `passed` and rewrites that
   OLD entry without stamping it. Enter a read epoch around the
   OLD lookup and status check, return `-1` on `XCT_ERROR`, and
   copy the stamp onto `keep`'s unlinked OLD entry too.
3. **Assert the invariant in `chain_write()`.** After stamping
   `moved` and `hid`, assert `(v.flags & version_stamped) ||
   v.xid == s->xid` so no future edit can write another
   transaction's unstamped version to OLD.
4. **Add two test cases to `test_chain.cc`.** Test a `DELETE`
   that overlaps the sweep, and an `UPDATE` over a dead CURR to
   cover the second copy site.

### Improvement/Simplification

Keep `c.commit_ts` as the writer's commit timestamp. This avoids
adding `writer_ts` to `checked_t`. Only the conflict check needs
the timestamp of the version under a sealed version.

In [`chain_write()`](sm/sm1/src/chain.cc#L566), follow the
pattern in [`lock_chained()`](sm/sm1/src/chain.cc#L930).

1. Initialize a local `conflict_ts` from `c.commit_ts`.
2. For a sealed version, pass `&conflict_ts` to
   `chain_under_commit_ts()`.
3. Use `conflict_ts` for the first-committer-wins check.
4. Use `c.commit_ts` for `over_moved_in` and both copies to OLD.
   A zero timestamp leaves the transaction's own copy unstamped.

Add a test in `test_chain.cc` that distinguishes the timestamps.
Give a REPEATABLE READ writer a snapshot after a delete and
before a move into the same key. Its update must succeed because
the snapshot sees the delete. The copy in OLD must carry the
move's commit timestamp.
