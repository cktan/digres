# MVCC: what sm detects, and what it does not

This directory is an argument, in two parts. This document
states the rules sm's concurrency control follows and
enumerates every scenario those rules decide. Beside it, one
file per scenario runs that scenario against the engine, in
each pairing of isolation levels, and asserts the outcome
this document claims.

Nothing here is a proof in the formal-methods sense: these
are finite schedules, driven call by call, not a model
checker exploring every interleaving. What it does give is
coverage that can be read and audited — every pair of
operations on a row, every read-write shape known to produce
an anomaly under snapshot isolation, and, for each one, the
answer at every level pairing.

[`../LOCKMGR.md`](../../LOCKMGR.md#17-a-write) §1.7,
[`../XCTMGR.md`](../../XCTMGR.md#7-ssi-serializable-snapshot-isolation)
§7 defines the mechanisms;
[`../XCTMGR.md`](../../XCTMGR.md) explains the serializable
theory they implement.
This document is about behaviour: given a history, which calls
fail and which commit.

## 1. The model

**Versions and snapshots.** A row is a chain of versions.
A transaction takes a snapshot when it begins (REPEATABLE
READ and SERIALIZABLE) and sees a version if the version's
writer committed at or before that snapshot, or is the
transaction itself. Nothing a transaction does changes what
it sees afterwards, except its own writes.

**Reads never block.** A read takes no lock and waits for
nobody. It cannot fail with a conflict.

**Writers of one row wait their turn.** A write leaves its
version uncommitted until the transaction ends, and a second
writer of the same row waits for that transaction, rather
than producing a version nobody asked for. This is what
makes a dirty write impossible. No lock is recorded for it:
the uncommitted version is what the second writer waits on
([`../LOCKMGR.md`](../../LOCKMGR.md)). Two writers that wait on
each other's rows
would wait forever, so the engine breaks the cycle itself:
the youngest transaction on it fails with
`SM_ERR_DEADLOCK`, and the others go on.

**First-committer-wins.** Once its wait is over, the
writer compares the row's newest committed version against
its own snapshot. If that version committed after the
snapshot, the write fails with `SM_ERR_CONFLICT`, which is
retryable and aborts the transaction. This applies at
REPEATABLE READ and SERIALIZABLE, to every pair of writes —
update, delete, and insert alike. READ COMMITTED does not
abort the loser: family F.

**SIREAD and rw-edges (SERIALIZABLE only).** A SERIALIZABLE
transaction records what it read: a point read records the
row whether or not one was found, and a scan records the
range. When another transaction writes into something
recorded, that is a read-write conflict, an edge
`Tr --rw--> Tw` from the reader to the writer.

**The dangerous structure.** A cycle in the serialization
graph always contains a transaction with an incoming and an
outgoing rw-edge — the pivot — where the transaction the
outgoing edge points at commits first. sm keeps the edges of
each transaction and fails one that would complete such a
structure, at commit, with `SM_ERR_SERIALIZATION`. This is
Cahill's rule with Ports and Grittner's commit-order and
read-only refinements, as PostgreSQL implements it: the check
is conservative, so a failure does not prove a cycle existed,
but no cycle escapes.

**What each level promises.**

| Level | Promise |
|---|---|
| `sm1::xctlevel_t::repeatable_read` | Snapshot isolation: no dirty read, no dirty write, no non-repeatable read, no phantom within the snapshot, no lost update. Write skew and the read-only anomaly are allowed. Never fails with `SM_ERR_SERIALIZATION`. |
| `sm1::xctlevel_t::serializable` | Everything above, plus: every committed set of transactions is equivalent to some serial order. Pays for it with `SM_ERR_SERIALIZATION` failures at commit. |

## 2. Notation

Transactions are **T1**, **T2**, **T3**. Rows are **R1**
through **R5**, each holding `"0"` unless a scenario says
otherwise. **P** is a predicate: the key range of a scan.

| Operation | Meaning |
|---|---|
| `r(R)` | point read of a row; `-` means no row is visible |
| `s(P)` | scan of a range, read to the end unless said otherwise |
| `w(R)` | update an existing row |
| `i(R)` | insert a row that is not there |
| `d(R)` | delete a row |
| `c` | commit |
| `a` | abort |

| Outcome | Meaning |
|---|---|
| `OK` | the call succeeds; for `c`, the transaction commits |
| `CONFLICT` | `SM_ERR_CONFLICT` at the write: first-committer-wins. Retryable, and it aborts the transaction |
| `UPDATED` | `SM_ERR_UPDATED` at a READ COMMITTED write: the row changed after the transaction began. Not retryable, and the transaction stays active; `readlatest` reads the newest version |
| `SERIALIZATION` | `SM_ERR_SERIALIZATION` at commit: the dangerous structure. Retryable |
| `BLOCK` | the call waits for another transaction, the writer of its row or the holder of a lock on it, until that one ends |
| `DEADLOCK` | `SM_ERR_DEADLOCK` at the write: the transaction was the youngest on a cycle of waits. Retryable, and it aborts the transaction |
| `DUPKEY` | `SM_ERR_DUPKEY`: the row exists in this transaction's own snapshot. Not retryable |
| `NOTFOUND` | `SM_ERR_NOTFOUND`: the row does not exist in this transaction's own snapshot. Not retryable |

**Pairings.** Every scenario runs at each combination of
levels, because SSI tracks only SERIALIZABLE transactions
and a mixed pair therefore behaves like neither pure case:

| Pairing | T1 | T2 (and T3) |
|---|---|---|
| **RR** | REPEATABLE READ | REPEATABLE READ |
| **RR+S** | REPEATABLE READ | SERIALIZABLE |
| **RR+S** (mirror) | SERIALIZABLE | REPEATABLE READ |
| **S+S** | SERIALIZABLE | SERIALIZABLE |

A scenario's table below gives one column per pairing group;
the two mirrors of RR+S always agree, and each scenario file
runs both.

## 3. How a scenario is written and run

Each scenario is a script in `in/`, written as a timeline.
The driver runs it once per pairing and prints a transcript;
`good/` holds the transcript each script must produce, and
`make test` diffs the two. [`DRIVER.md`](DRIVER.md) is the
reference for
the command and the language;
`in/b09_dirty_write_blocks_commit.t` reads:

```
@1 T1 begin
@1 T2 begin
@2 T1 write R1 t1
@3 T2 write R1 t2 blocks
@4 T1 commit
@5 check last T2 conflict
@6 check row R1 t1
```

and produces, for each pairing:

```
@1 T1 begin -> ok
@1 T2 begin -> ok
@2 T1 write R1 t1 -> ok
@3 T2 write R1 t2 blocks -> blocked
@4 T1 commit -> ok
@3 T2 write R1 t2 blocks -> conflict (resumed)
@5 check last T2 conflict -> satisfied
@6 check row R1 t1 -> satisfied
```

A blocked step is printed where it blocked and again where it
resumed, so the transcript reads causally: the line between
the two is the step that released the lock. Blocking is
claimed by the script rather than measured by the driver --
the trailing `blocks` -- so a slow machine cannot turn an
ordinary step into a "blocked" one and change the
transcript.

```
make test                     # everything, scenarios included
make scenarios                # just the scripts, with diffs
make accept                   # take the current transcripts as
                              #   expected -- a deliberate act,
                              #   never run by make test
build/mvcc_driver mvcc/in/c02_write_skew_point_reads.t
```

Comments in a script are echoed into the transcript, so the
expected output says what it is proving and not only what
happened. Where an outcome may differ from run to run -- at
S+S either side of a write skew may be the one doomed -- the
script writes `commit?`, which records the result without
printing it, and states what must hold with a `check`.

Five scenarios are not timelines and stay in C++, built into
`build/mvcc_tests`: `e01` reaches into the database object to
prove SSI state is released, `e02` and `e03` run four threads
for fifty rounds each, with retries, `e06` runs four READ
COMMITTED threads for forty rounds each, with compaction
running, and `e07` runs eight threads taking table locks.
The other scenarios are the scripts in `in/`. The harness
invokes each script in versioned and chained mode. A script
can restrict which store mode it exercises
([`DRIVER.md`](DRIVER.md#7-chained-mode)).

## 4. Family A — visibility

What a transaction sees. No conflict is detected in any of
these; the question is only which version each read returns.
The answers are identical at every pairing, because
visibility is a function of the snapshot alone.

| # | History | RR | RR+S | S+S | File |
|---|---|---|---|---|---|
| a01 | `T1: w(R1)` ‖ `T2: r(R1)` | old value | old value | old value | `in/a01_dirty_read_update.t` |
| a02 | `T1: i(R3) d(R2)` ‖ `T2: s(P)` | unchanged | unchanged | unchanged | `in/a02_dirty_read_scan.t` |
| a03 | `T1: w(R1) d(R2) i(R3) a` ‖ `T2: r/w the same rows` | all OK | all OK | all OK | `in/a03_aborted_writes.t` |
| a04 | `T1: r(R1)` ‖ `T2: w(R1) c` ‖ `T1: r(R1)` | same value | same value | same value | `in/a04_nonrepeatable_read_update.t` |
| a05 | `T1: r(R1)` ‖ `T2: d(R1) c` ‖ `T1: r(R1), s(P)` | still there | still there | still there | `in/a05_nonrepeatable_read_delete.t` |
| a06 | `T1: s(P)` ‖ `T2: i(R2) c` ‖ `T1: s(P)` | no phantom | no phantom | no phantom | `in/a06_phantom_insert.t` |
| a07 | `T1: s(P)` ‖ `T2: d(R2) c` ‖ `T1: s(P)` | unchanged | unchanged | unchanged | `in/a07_phantom_delete.t` |
| a08 | `T1: i(R3) w(R1) d(R2)` then `T1: r/s` | own writes | own writes | own writes | `in/a08_own_writes.t` |
| a09 | `T1: open cursor, w(each row), i(R4)` | cursor stable | cursor stable | cursor stable | `in/a09_cursor_stability.t` |
| a10 | `T1: d(R1) i(R1) c` ‖ older `T2: r(R1)` | old value | old value | old value | `in/a10_resurrected_row.t` |
| a11 | `T1: r(R2) -> -` ‖ `T2: i(R2) c` ‖ `T1: r(R2)` | `-` | `-` | `-` | `in/a11_read_of_later_insert.t` |
| a12 | `T1: w(R1) i(R2)` ‖ `T2` before `c`, `T3` after | T2 no, T3 yes | same | same | `in/a12_commit_boundary.t` |
| a13 | `T1: s(all)` ‖ ten committed transactions ‖ `T1: s(all)` | unchanged | unchanged | unchanged | `in/a13_long_reader.t` |
| a14 | `T1: open C, next, seek(R5), next`, own writes in between | skips, and keeps the open view | same | same | `in/a14_cursor_seek_forward.t` |
| a15 | `T1 (RC): r(R1) s(P)` ‖ `W: w(R1) i(R2) c` ‖ `T1: r(R1) s(P)`, and T2 at RR alongside | RC sees both, RR neither | — | — | `in/a15_read_committed_statements.t` |
| a16 | `T1 (RC): stmt r(R1)` ‖ `W: w(R1) c` ‖ `T1: r(R1)` ‖ `T1: stmt r(R1)` | pinned until the next `stmt` | — | — | `in/a16_statement_boundary.t` |
| a17 | `T1: lookup(R1)` ‖ `T2: rmstore c` ‖ `T1: lookup(R1)`, then a fresh T3 | T1 reads on, T3 gets NOTFOUND | same | same | `in/a17_read_of_dropped_relation.t` |
| a18 | `T: stmt w(R1) d(R2)`, `lockread(R1, R2)`, `lock(R1)`, `stmt lockread(R1, R2)`, at RC, RR and S | SELFMODIFIED, both; the plain lock ok; after the next `stmt` both ok | — | — | `in/a18_lock_of_row_changed_since.t` |
| a19 | `T: stmt w(R1) r(R1) readlatest(R1)`, `lock(R2) readlatest(R2)`, at RR, S and RC | `r` the old value, `readlatest` its own; R2 INVALID above RC, read at RC | — | — | `in/a19_read_latest_of_own_version.t` |

Note what a06 does **not** say: T1 may not go on to *write*
on the strength of that scan and still be serializable. That
is family C.

## 5. Family B — write-write conflicts

Two transactions writing one row. Detection here is
level-independent between REPEATABLE READ and SERIALIZABLE:
the wait on a writer and first-committer-wins run at both, so
the RR, RR+S and S+S columns agree throughout. READ COMMITTED has its
own family, F. This is the part of the design that needs no
SSI.

| # | History | RR | RR+S | S+S | File |
|---|---|---|---|---|---|
| b01 | `T1: r(R1)` ‖ `T2: w(R1) c` ‖ `T1: w(R1)` | CONFLICT | CONFLICT | CONFLICT | `in/b01_lost_update.t` |
| b02 | `T1: (snapshot)` ‖ `T2: w(R1) c` ‖ `T1: w(R1)` | CONFLICT | CONFLICT | CONFLICT | `in/b02_blind_write_write.t` |
| b03 | `T2: d(R1) c` ‖ `T1: w(R1)` | CONFLICT | CONFLICT | CONFLICT | `in/b03_update_after_delete.t` |
| b04 | `T2: w(R1) c` ‖ `T1: d(R1)` | CONFLICT | CONFLICT | CONFLICT | `in/b04_delete_after_update.t` |
| b05 | `T2: d(R1) c` ‖ `T1: d(R1)` | CONFLICT | CONFLICT | CONFLICT | `in/b05_delete_after_delete.t` |
| b06 | `T2: i(R2) c` ‖ `T1: i(R2)` (absent at T1's snapshot) | CONFLICT | CONFLICT | CONFLICT | `in/b06_insert_after_insert.t` |
| b07 | `T2: d(R1) c` ‖ `T1: i(R1)` (present at T1's snapshot) | CONFLICT | CONFLICT | CONFLICT | `in/b07_insert_after_delete.t` |
| b08 | `T1: w(R1) d(R3) i(R4)` ‖ `T2: w(R2) d(R5)` | OK | OK | OK | `in/b08_writes_to_different_rows.t` |
| b09 | `T1: w(R1)` ‖ `T2: w(R1)` ‖ `T1: c` | BLOCK → CONFLICT | same | same | `in/b09_dirty_write_blocks_commit.t` |
| b10 | `T1: w(R1)` ‖ `T2: w(R1)` ‖ `T1: a` | BLOCK → OK | same | same | `in/b10_dirty_write_blocks_abort.t` |
| b11 | `T1: i(R2)` ‖ `T2: i(R2)` ‖ `T1: c` | BLOCK → CONFLICT | same | same | `in/b11_insert_insert_blocks.t` |
| b12 | `T1: i(R1)`, R1 committed long ago | DUPKEY | DUPKEY | DUPKEY | `in/b12_duplicate_key.t` |
| b13 | `T1: w(R2)`, `T1: d(R2)`, R2 never existed | NOTFOUND | NOTFOUND | NOTFOUND | `in/b13_missing_row.t` |
| b14 | `T1: w(R1) w(R2)` ‖ `T2: w(R3) c` ‖ `T1: w(R3)` | CONFLICT, R1/R2 discarded | same | same | `in/b14_conflict_discards_the_loser.t` |
| b15 | `T1: r(R1) c` ‖ `T2: w(R1) c` | OK | OK | OK | `in/b15_write_after_reader_commits.t` |
| b16 | `T1: w(R1) w(R2)` ‖ `T2: w(R2) w(R1)` | DEADLOCK for T2, T1 commits | same | same | `in/b16_deadlock.t` |
| b17 | `T1: i(R2)` ‖ `T2: i(R2)` ‖ `T1: a` | BLOCK → OK | same | same | `in/b17_insert_blocks_abort.t` |
| b18 | `T2: i(R2) i(R3) c` ‖ `T1: w(R2)`, `T3: d(R3)` (both absent at their snapshots) | CONFLICT | CONFLICT | CONFLICT | `in/b18_write_after_concurrent_insert.t` |
| b19 | `T1: w(R1)` ‖ `T2: w(R1)`, `T3: w(R1)` ‖ `T1: c` | BLOCK → CONFLICT, both waiters | same | same | `in/b19_multi_waiter_lock_queue.t` |
| b20 | `T2: w(R2)` ‖ `T2: w(R1)` blocked ‖ `T1: w(R2)` closes the cycle | DEADLOCK for the waiting T2, T1 proceeds | same | same | `in/b20_deadlock_reverse_victim.t` |
| b21 | `T1: w(R1) w(R2)` ‖ `T2: w(R2) w(R3)` ‖ `T3: w(R3) w(R1)` | DEADLOCK for T3, then the queue drains | same | same | `in/b21_deadlock_three_transactions.t` |
| b22 | `T1: d(R1)` ‖ `T2: d(R1)` ‖ `T1: c` | BLOCK → CONFLICT | same | same | `in/b22_delete_blocks_commit.t` |
| b23 | `T1: d(R1)` ‖ `T2: w(R1)` ‖ `T1: a` | BLOCK → OK | same | same | `in/b23_delete_blocks_abort.t` |
| b24 | `T1: i(R2)` ‖ `T2: w(R2)` ‖ `T1: a` | BLOCK → NOTFOUND | same | same | `in/b24_insert_update_blocks_abort.t` |
| b25 | `T1: w(R1) sp w(R2)` ‖ `T2: w(R2)` ‖ `T1: rollback` | BLOCK → OK on R2, R1 still locked | same | same | `in/b25_savepoint_releases_lock.t` |
| b26 | `T1: lock-s(R1)`, `T2: lock-s(R1)` ‖ `T3: w(R1)` | both share, T3 BLOCKs for both | same | same | `in/b26_shared_locks_coexist.t` |
| b27 | `T1: lock-s(R1)` ‖ `T2: w(R1)`; `T3: lock-x(R2)` ‖ `T1: lock-s(R2)` | BLOCK both ways → OK | same | same | `in/b27_lock_blocks_both_ways.t` |
| b28 | `T1: lock-s(R1)`, `T2: lock-s(R1)` ‖ both `w(R1)` | DEADLOCK for T2, T1 upgrades | same | same | `in/b28_lock_upgrade_deadlock.t` |
| b29 | `T1: r(R1)`, `T3: (snapshot)` ‖ `T2: w(R1) c` ‖ `T1: lock-s(R1)`, `T3: lock-x(R1)` | CONFLICT both modes | same | same | `in/b29_lock_of_committed_row.t` |
| b30 | `T1: lock-s(R1)`, `T2: lock-s(R1)` ‖ `T1: w(R1)` ‖ `T2: c` | BLOCK → OK, then exclusive | same | same | `in/b30_upgrade_after_holder_commits.t` |
| b31 | `T1: lock-s(R1) sp lock-s(R2) w(R1)` ‖ `T1: rollback` | R2 freed, R1 still exclusive | same | same | `in/b31_savepoint_and_explicit_locks.t` |
| b32 | `T1: rmstore` ‖ `T2: rmstore` ‖ `T1: c` | BLOCK → CONFLICT | same | same | `in/b32_concurrent_drop_of_one_relation.t` |
| b33 | `T1: w(R1)` ‖ `T2: lock-s(R1)` ‖ `T1: c` | BLOCK → CONFLICT: a lock waits for an uncommitted write | same | same | `in/b33_lock_waits_for_uncommitted_write.t` |
| b34 | `T1: i(R3)` ‖ `T2: lock-x(R3)` ‖ `T1: a` | BLOCK → OK, then T2 inserts R3 | same | same | `in/b34_lock_after_uncommitted_insert_aborts.t` |
| b35 | `T1: r(R1)`, `T2: r(R1)`, `T1: w(R1)` ‖ `T2: w(R1)` ‖ `T1: c` | BLOCK → CONFLICT | same | same | `in/b35_read_modify_write_first_commits.t` |
| b36 | as b35, `T1: a` | BLOCK → OK, R1 = 20 | same | same | `in/b36_read_modify_write_first_aborts.t` |

b35 and b36 run at all nine pairings of the three levels
(`pairings levels`, [`DRIVER.md`](DRIVER.md#21-directives) §2.1).
Where T2 is READ
COMMITTED, b35's T2 is not aborted: its write is refused with
UPDATED, it re-reads 10, re-applies v + 20 and commits 30, so
neither increment is lost. T1's level changes nothing.

**A writer blocked by another, at each level.** T1 writes R1;
T2 writes R1 and waits for T1. What T2 gets when the wait ends
is T2's level's to say, and REPEATABLE READ is not READ
COMMITTED's: it fails as SERIALIZABLE does. T2's snapshot does
not hold T1's version, and writing over a version it never saw
would lose T1's update. First-committer-wins settles it at RR,
with no SSI; SERIALIZABLE adds nothing to a write-write
conflict. PostgreSQL does the same: "could not serialize access
due to concurrent update", SQLSTATE 40001, at both.

| T2's level | T1 commits | T1 aborts | Files |
|---|---|---|---|
| READ COMMITTED | UPDATED: T2 re-reads R1, then writes | OK | `in/f01_lost_update_avoided.t`, `in/b35_read_modify_write_first_commits.t`, `in/b36_read_modify_write_first_aborts.t` |
| REPEATABLE READ | CONFLICT: T2 is aborted | OK | `in/b09_dirty_write_blocks_commit.t`, `in/b10_dirty_write_blocks_abort.t`, `in/f06_higher_levels_unchanged.t`, b35, b36 |
| SERIALIZABLE | CONFLICT, as at RR | OK | the same, and b35, b36 |

A T2 whose snapshot is taken after T1 commits meets no
conflict at any level: it sees T1's version, and writes over
it.

Three distinctions this family pins down, because getting
them wrong would be invisible in ordinary use:

- **CONFLICT, not NOTFOUND** (b03, b05, b18): the row
  exists in the loser's snapshot, or was created after it.
  Reporting "no such row" would tell the caller a falsehood
  and lose the retry.
- **CONFLICT, not DUPKEY** (b06 vs b12): the row is absent
  in the loser's snapshot, so the failure is about
  concurrency, and is retryable.
- **Blocked, then judged** (b09, b10, b11, b17, b19, b22,
  b23, b24): waiting is not the answer, only the wait. What
  decides is what the holder did — commit or abort — and
  every waiter in the queue is judged on its own. An aborted
  holder can even change which error the waiter gets: b23's
  waiter finds its row and succeeds, b24's finds the
  uncommitted insert undone and gets NOTFOUND.
- **The victim need not be the transaction that noticed**
  (b16, b20, b21, b28): b16 dooms the transaction whose own
  step closes the cycle, b20 dooms one that is already
  blocked and must be woken to hear it, b21's cycle of three
  is longer than a single waits-for hop, and b28's cycle sits
  on one row, which only a shared lock makes possible. In b21
  T2 aborts rather than commits after the victim dies: a
  commit would hand T1 a first-committer-wins CONFLICT, which
  is b19's point, not b21's.
- **A lock is a lock, whoever takes it** (b26 to b29):
  `sm1::lock_row` meets a write as another write does, so a
  shared holder stops a writer, a writer stops a shared request,
  and a lock taken over a row committed since the snapshot fails
  with CONFLICT rather than handing back something stale.
- **A wait that cannot end** (b16): two writers holding what
  the other wants would wait forever, so the engine picks
  the youngest and fails it. This is the one write-write
  outcome no amount of patience produces.

## 6. Family C — read-write conflicts

Two transactions where one writes something the other read.
This is the only family where the pairings disagree, and it
is the reason SERIALIZABLE exists.

The **RR** and **RR+S** columns are the same throughout, and
that is not an accident: an rw-edge is recorded only when the
*reader* is SERIALIZABLE, and the structure needs two
adjacent edges. In RR+S one of the two transactions is not
tracked, so at most one of the two edges exists, and one edge
is never a cycle. **A mixed pair is therefore exactly as
permissive as RR.** A caller who wants serializability must
run *every* transaction in the group at SERIALIZABLE;
nothing enforces that, and c02 in its mixed pairings is what
that costs.

| # | History | RR | RR+S | S+S | File |
|---|---|---|---|---|---|
| c01 | `T1: r(R1)` ‖ `T2: w(R1) c` ‖ `T1: w(R2) c` | OK | OK | OK | `in/c01_single_rw_edge.t` |
| c02 | `T1: r(R1) r(R2) w(R1)` ‖ `T2: r(R1) r(R2) w(R2)` | both commit | both commit | ≤ 1 commits | `in/c02_write_skew_point_reads.t` |
| c03 | `T1: s(P) i(R1)` ‖ `T2: s(P) i(R2)` | both commit | both commit | ≤ 1 commits | `in/c03_write_skew_predicate_insert.t` |
| c04 | `T1: s(P) d(R1)` ‖ `T2: s(P) d(R2)` | both commit | both commit | ≤ 1 commits | `in/c04_write_skew_predicate_delete.t` |
| c05 | `T1: r(R2) i(R1)` ‖ `T2: r(R1) i(R2)` | both commit | both commit | ≤ 1 commits | `in/c05_read_absent_then_insert.t` |
| c06 | `T1: r(R1)` ‖ `T2: r(R2) w(R1)` ‖ `T3: w(R2) c` ‖ `T2: c` | all commit | all commit | T2 (pivot) fails | `in/c06_rw_chain_of_three.t` |
| c07 | Fekete: `T2: r(R1) r(R2)` ‖ `T1: w(R1) c` ‖ `T3: r(R1) r(R2) c` ‖ `T2: w(R2) c` | all commit, anomaly visible | all commit | not all commit | `in/c07_read_only_anomaly.t` |
| c08 | `T1: s(R1..R2)` ‖ `T2: i(R4) r(R3)` ‖ `T1: w(R3)` | OK | OK | OK | `in/c08_insert_outside_predicate.t` |
| c09 | `T1: r(R1) w(R2)` ‖ `T2: r(R3) w(R4)` | OK | OK | OK | `in/c09_disjoint_read_and_write.t` |
| c10 | `T1: r(R1) w(R2) c` then `T2: r(R2) w(R1) c` | OK | OK | OK | `in/c10_reader_commits_first.t` |
| c11 | `T1: scan, stop at R1, close` ‖ `T2: i(R4) r(R2)` ‖ `T1: w(R2)` | OK | OK | OK | `in/c11_cursor_closed_early.t` |
| c12 | `T1: r(R1) r(R2)` ‖ `T2: w(R1) c` ‖ `T1: r(R1) c` | OK | OK | OK | `in/c12_read_only_after_writers.t` |
| c13 | c02, asking *where* the failure appears | OK | OK | at `c`, retry then OK | `in/c13_failure_arrives_at_commit.t` |
| c14 | `T1: w(R1)` ‖ `T2: w(R2)`, no reads at all | OK | OK | OK | `in/c14_blind_writes_only.t` |
| c15 | `T1: s(P) w(R1) i(R3)` — its own range | OK | OK | OK | `in/c15_scan_then_write_own_range.t` |
| c16 | `T2: r(R2) w(R1) c` ‖ `T1: r(R1) w(R2) c` | OK | OK | T1 fails | `in/c16_read_past_committed_writer.t` |
| c17 | `T3: r(R1)` ‖ `T2: r(R2) w(R1) c` ‖ `T1: w(R2) c` | OK | OK | OK | `in/c17_edge_onto_committed_pivot.t` |
| c18 | `T1: cursor open over P` ‖ `T2: r(R3) i(R2 in P) c` ‖ `T1: w(R3) c` | OK | OK | T1 fails | `in/c18_phantom_while_cursor_open.t` |
| c19 | `T1: r(R1)` ‖ `T2: w(R2) c` ‖ `T1: w(R1) c` | OK | OK | OK | `in/c19_safe_snapshot.t` |
| c20 | three concurrent readers, then one writes | OK | OK | OK | `in/c20_concurrent_readers.t` |
| c21 | `T1: s(P) w(R5)` ‖ `T2: r(R5) d(R1 in P)` | both commit | both commit | ≤ 1 commits | `in/c21_delete_inside_scanned_range.t` |
| c22 | `T1: s(P) w(R1)` ‖ `T2: s(P) w(R2)`, both rows in P | both commit | both commit | ≤ 1 commits | `in/c22_write_skew_predicate_update.t` |
| c23 | `T2: r(R2) w(R1) c` ‖ `T1: s(P over R1) w(R2) c` | OK | OK | T1 fails | `in/c23_scan_past_committed_writer.t` |
| c24 | `T1: scan, stop at R1, close` ‖ `T2: w(R1) r(R2)` ‖ `T1: w(R2)` | both commit | both commit | ≤ 1 commits | `in/c24_write_inside_examined_range.t` |
| c25 | `T1: cursor over P, closed unread` ‖ `T2: w(R1 in P) r(R2)` ‖ `T1: w(R2)` | OK | OK | OK | `in/c25_cursor_closed_unread.t` |
| c26 | c06 with `T3: a` in place of `T3: c` | all commit | all commit | all commit | `in/c26_pivot_successor_aborts.t` |
| c27 | c06 with `T1: a` in place of `T1: c` | all commit | all commit | all commit | `in/c27_pivot_predecessor_aborts.t` |
| c28 | `T1: r(R1,R2) w(R1)` ‖ `T2: r(R2,R3) w(R2)` ‖ `T3: r(R3,R1) w(R3)` | all commit | all commit | at least one fails | `in/c28_write_skew_three_transactions.t` |
| c29 | c02 with T1's read taken before a savepoint it rolls back to | all commit | all commit | at most one commits | `in/c29_rollback_keeps_read_set.t` |
| c30 | `T1: open C, next, seek past R5, next, close` ‖ `T2: w(R5) r(R2)` ‖ `T1: w(R2)` | all commit | all commit | at most one commits | `in/c30_seek_skips_inside_predicate.t` |
| c31 | `T1: r(R1) rmstore` ‖ `T2: lookup(R1) w(R1)` | all commit | all commit | at most one commits | `in/c31_write_skew_across_a_drop.t` |
| c32 | c07 with T3 declared read-only | all commit | all commit | not all commit | `in/c32_read_only_declared_anomaly.t` |
| c33 | `T2: r(R1)` ‖ `T1: w(R1) c` ‖ `T3 (declared read-only): r(R2)` ‖ `T2: w(R2) c` ‖ `T3: c` | all commit | all commit | all commit | `in/c33_read_only_spares_pivot.t` |
| c34 | `T1 (declared read-only): w(R1) r(R1) c` | write refused, T1 commits | write refused, T1 commits | write refused, T1 commits | `in/c34_read_only_refuses_writes.t` |
| c35 | c31 with T2's lookup of the store already in its session's store cache | all commit | all commit | at most one commits | `in/c35_write_skew_across_a_cached_drop.t` |
| c36 | `T1: r(R1)` ‖ `T2: w(R2)` ‖ `T1: r(R2)` ‖ `T2: r(R3)` ‖ `T1: w(R3)`, T1's read of R2 past a reused iterator | all commit | all commit | at most one commits | `in/c36_write_skew_past_a_reused_iterator.t` |
| c37 | c07 with T3's reads after T2's commit, and T4, on another row, ended before them | all commit | all commit | not all commit | `in/c37_pivot_outlives_its_t3.t` |
| c38 | `T1: begin` ‖ `T2: r(R2) w(R1) c` ‖ `T3: w(R1) c` ‖ `T1: r(R1) w(R2)`, T1's read past T2's stamped version | all commit | all commit | T1 and T2 not both | `in/c38_write_skew_past_a_stamped_version.t` |
| c39 | c38 with T3 rolled back, so the stamped version returns to the row's place | all commit | all commit | T1 and T2 not both | `in/c39_write_skew_past_a_restored_version.t` |
| c40 | c24 with T1 scanning three times from one key, for one row, two and one; T2 writes the second row | all commit | all commit | at most one commits | `in/c40_write_inside_repeated_scan.t` |
| c41 | c38 with T3 deleting the row | all commit | all commit | T1 and T2 not both | `in/c41_write_skew_past_a_deleted_version.t` |

Half of this family — c01, c08 through c12, c14, c15, c19,
c20, c25, c33 — exists to bound the other half. A level that failed
every transaction would satisfy c02 to c07 and be useless;
these scenarios are the ones that would catch it.

Four of the rest say more than their row can:

- **c26 and c27**: the pivot commits whichever neighbour
  aborts, because an abort takes its edges with it
  ([`../XCTMGR.md`](../../XCTMGR.md#74-the-abort-rule) §7.4).
  Under Cahill's two flags both
  failed T2; they pin that the refinement withdraws an edge.
- **c29**: a read taken before a savepoint still constrains
  the transaction after a rollback past it (§6.5). Were it
  otherwise, rollback could launder a serialization failure,
  and both sides of the write skew would commit at S+S.
- **c30 against c11**: a write into the gap a `seek` jumped
  over is inside the predicate and makes the edge; a write
  past the last key a cursor examined before closing is not,
  and is let through.
- **c31**: removing T2's `lookup` leaves one edge and both
  commit, so the detection is the catalog SIREAD a storeid
  resolution takes (§11) and nothing else. That control was
  run before the script was accepted.

## 7. Family E — invariants under load, and housekeeping

| # | What it asserts | Level | File |
|---|---|---|---|
| e01 | SSI state (nodes, SIREAD entries, ranges) is released once no transaction overlaps it | S | `e01_ssi_node_lifetime.cc` |
| e02 | Four contending SERIALIZABLE threads enforcing "at least one on call" never break the invariant; a checker thread never sees it broken | S+S | `e02_serializable_invariant_stress.cc` |
| e03 | Four contending RR threads see `CONFLICT` / `DEADLOCK` and **never** `SERIALIZATION`; no update is lost | RR | `e03_rr_contention_stress.cc` |
| e04 | `sm1::lsstore` and `sm1::mkstore` follow the same predicate rules as rows | all | `in/e04_catalog_predicate.t` |
| e05 | Four RR transactions that each read everything and write one row all commit | RR | `in/e05_rr_many_readers_writers.t` |
| e06 | Four READ COMMITTED threads incrementing three hot counters through the `updated` / `readlatest` exchange, with compaction running, lose no increment | RC | `e06_rc_contention_stress.cc` |
| e07 | Eight threads locking four oids in all five modes, converting, rolling back to savepoints, aborting and preparing, while sessions open and close and the locks are listed, are never granted two incompatible modes at once, and never deadlock: they wait in one order | RC | `e07_table_lock_stress.cc` |

e02 and e03 are the pair that states the trade in one line:
the same contention that SERIALIZABLE resolves by failing
and retrying transactions (e02), REPEATABLE READ resolves by
letting them all through (e03, e05) — and c02 to c07 are the
price of that.

## 7a. Family F — READ COMMITTED writes proceed

Every script here pins its sessions with `rc`, since `pairings
all` runs only RR and SERIALIZABLE. A write that meets a row
committed after the transaction began fails with `updated`,
which does not abort; the caller reads the newest version with
`readlatest` and goes on
([`../LOCKMGR.md`](../../LOCKMGR.md#19-read-committed-write-re-read-write)
§1.9).

| # | Schedule | Outcome | File |
|---|---|---|---|
| f01 | `T1: w(R1)` ‖ `T2: w(R1)` ‖ `T1: c` | BLOCK → UPDATED, readlatest 1, write, both commit | `in/f01_lost_update_avoided.t` |
| f02 | as f01, T2's `WHERE` clause fails on the newest version | UPDATED, readlatest 1, T2 writes nothing | `in/f02_predicate_no_longer_holds.t` |
| f03 | `T1: d(R1) c` while T2 waits to write | UPDATED, readlatest reports absent | `in/f03_row_deleted_meanwhile.t` |
| f04 | T2 writes again without readlatest; `T3: w(R1)` queued | UPDATED again, T2 still active and holding the lock | `in/f04_write_without_the_reread.t` |
| f05 | `T1: d(R1) c` while T2 waits to insert R1 | BLOCK → OK, no readlatest | `in/f05_insert_after_concurrent_delete.t` |
| f06 | the f01 timeline at RR and SERIALIZABLE | BLOCK → CONFLICT, T2 aborted | `in/f06_higher_levels_unchanged.t` |
| f07 | T1 writes R2, T2 commits R1, T1 writes past it | later reader sees the last commit | `in/f07_version_order.t` |
| f08 | `T1`, `T2`, `T3` in turn on R1 | each wakes with UPDATED, reads, writes; R1 ends at the last | `in/f08_chained_contention.t` |
| f09 | `T1: w(R1) c` ‖ `T2: d(R1)` | UPDATED, readlatest 1, delete skipped | `in/f09_delete_meets_concurrent_update.t` |
| f10 | savepoint, failed write, readlatest, rollback | a lock taken after the savepoint drops its mark; one taken before keeps it | `in/f10_savepoint_rollback_around_readlatest.t` |
| f11 | `T1: move(R1) c` while T2 waits to write | BLOCK → UPDATED, readlatest and the write again MOVED; a reader sees no row, a delete gets MOVED | `in/f11_row_moved_meanwhile.t` |

## 7b. Family P — PostgreSQL's own isolation tests

Ported from PostgreSQL's isolation test suite
([`POSTGRES.md`](POSTGRES.md)):
each script is one PostgreSQL spec, run as a permutation script
([`DRIVER.md`](DRIVER.md#6-permutation-scripts) §6), every
permutation PostgreSQL runs, with the
outcome PostgreSQL's expected output gives.

| # | PostgreSQL spec | Permutations | As PostgreSQL | Differs, as noted | File |
|---|---|---|---|---|---|
| p01 | `simple-write-skew` | 6 | 6 | 0 | `in/p01_simple_write_skew.t` |
| p02 | `receipt-report` | 210 | 210 | 0 | `in/p02_receipt_report.t` |
| p03 | `read-only-anomaly` | 1 | 1 | 0 | `in/p03_read_only_anomaly.t` |
| p04 | `read-write-unique` | 2 | 2 | 0 | `in/p04_read_write_unique.t` |
| p05 | `total-cash` | 20 | 20 | 0 | `in/p05_total_cash.t` |
| p06 | `two-ids` | 90 | 84 | 6 | `in/p06_two_ids.t` |
| p07 | `classroom-scheduling` | 20 | 20 | 0 | `in/p07_classroom_scheduling.t` |
| p08 | `temporal-range-integrity` | 20 | 20 | 0 | `in/p08_temporal_range_integrity.t` |
| p09 | `project-manager` | 20 | 20 | 0 | `in/p09_project_manager.t` |
| p10 | `multiple-row-versions` | 1 | 0 | 1 | `in/p10_multiple_row_versions.t` |

sm1 applies Ports and Grittner's commit-order and read-only
refinements, as PostgreSQL does
([`../XCTMGR.md`](../../XCTMGR.md#74-the-abort-rule) §7.4), and a
session declared `READ ONLY` in PostgreSQL's setup, as p02's
s3, is declared read-only here (`session s3 ser ro`), so 383
of the 390 permutations end as PostgreSQL's do. The rest:

- **p10, 1: sm1 fails s3 as well.** sm1's SIREAD entries are on
  keys, PostgreSQL's on tuple versions, so sm1 has an edge
  PostgreSQL does not.
- **p06, 6: sm1 commits more.** s3 only reads and commits
  before s2, and s1 commits after s3's read, so s3, s2, s1 is
  a serial order. sm1 applies the read-only test to any
  transaction that committed having written nothing;
  PostgreSQL only to one declared `READ ONLY`, which s3 is not.

## 7c. Family G — a key's versions

These scenarios cover updates that restore a value, writes
over aborted versions and the row reaper.

| # | Schedule | Pairings | Outcome | File |
|---|---|---|---|---|
| g01 | `T1: r(R1)` ‖ `T2: w(R1 = 1) c` ‖ `T3: r(R1)` ‖ `T2: w(R1 = 0) c` ‖ `T1, T3: r(R1)`, `T3: w(R1)` | RR | T1 reads 0, T3 reads 1 still; T3's write CONFLICT | `in/g01_value_set_back.t` |
| g02 | `T2: w(R1) w(R1) a` ‖ `T1, T3: r(R1)` ‖ `T3: w(R1) c` | all | readers pass both dead versions to 0; T3's insert of R2 DUPKEY, write of R9 NOTFOUND; T3 writes over the dead versions, T1 still reads 0 | `in/g02_dead_version_overwritten.t` |
| g03 | T1 reads R1. T2 updates R1 twice and commits. Run the reaper before and after T1 ends. | RR, chained | The first pass preserves T1's version. The second pass cuts the chain. | `in/g03_reap_spares_a_needed_chain.t` |
| g04 | Queue a row for reaping. Run the reaper during the store's drop and after it commits. | RR, chained | Both passes skip the store. Another store remains writable. | `in/g04_reap_passes_over_a_dropped_store.t` |

## 7d. Family H — table locks

A table's IS or IX is kept in a slot of its session, not in
the lock table
([`../LOCKMGR.md`](../../LOCKMGR.md#32-the-lock-table) §3.2); S,
SIX and X on the oid
move every session's slot for it into the table first. These
show a slot still meets what conflicts with it.

| # | Schedule | Outcome | File |
|---|---|---|---|
| h01 | `T1: IS(1)` in a slot ‖ `T2: X(1)` ‖ `T1: c` | BLOCK → OK | `in/h01_reader_holds_table_ddl_waits.t` |
| h02 | `T1: X(1)` ‖ `T2: IS(1)` ‖ `T1: c` ‖ `T3: IS(1)` | T2 BLOCK → OK, in the table; T3 at once, in a slot | `in/h02_ddl_holds_table_reader_waits.t` |
| h03 | `T1: IS(1) X(1)` ‖ `T2: IS(1)` ‖ `T1: c` | T1 converts its own slot; T2 BLOCK → OK | `in/h03_reader_converts_to_exclusive.t` |
| h04 | `T1: IS(2)`, savepoint, `IS(1)`, rollback ‖ `T2: X(1) X(2)` | X(1) at once; X(2) BLOCK → OK at T1's commit | `in/h04_savepoint_releases_fast_lock.t` |
| h05 | `T1: IS(1)` ‖ `T2: X(2)` ‖ `T1: X(2)` ‖ `T2: X(1)` | T2 DEADLOCK, the younger; T1's X(2) granted | `in/h05_deadlock_through_a_slot.t` |
| h06 | `T1: IX(1)` ‖ `T2: IX(1)` ‖ `T3: S(1)` | IX and IX at once; T3 BLOCK → OK once both commit | `in/h06_writers_share_a_table.t` |
| h07 | T1 acquires IS before a savepoint and IX after it. T3 asks for X. T1 rolls back to the savepoint. | The rollback releases IX. T1 keeps IS and T3 still waits for T1's commit. | `in/h07_slot_joins_a_hold_past_a_savepoint.t` |
| h08 | T1 acquires IX, sets a savepoint, upgrades to X and rolls back to the savepoint. T2 asks for IS. | T1 keeps X and T2 waits until T1 commits. | `in/h08_table_upgrade_outlives_a_savepoint.t` |

## 7e. Family S — moves of sm's own

The Column Store moves rows between the delta store and row
groups ([`../../COLSTORE.md`](../../COLSTORE.md)). A seal
leaves a sealed version behind. First-committer-wins checks
the committed version under it. A write that gets `sealed`
can follow the row. The family also covers moved-in versions
and the older moved-marker form.

| # | Schedule | Outcome | File |
|---|---|---|---|
| s01 | `T1(RR): r(R1)` ‖ `S: seal(R1) c` ‖ `T1: w(R1)`, `d(R1)`, `i(R1)` | SEALED, SEALED, then the insert OK; T1 commits | `in/s01_sealed_row_unchanged.t` |
| s02 | `T1(RR): r(R1)` ‖ `T2: w(R1) c` ‖ `S: seal(R1) c` ‖ `T1: w(R1)` | CONFLICT: T2's commit under the seal decides | `in/s02_sealed_after_change.t` |
| s03 | `S: seal(R1)` ‖ `T1(RC): w(R1)` ‖ `S: c` | BLOCK → SEALED; a delete SEALED | `in/s03_rc_waits_for_seal.t` |
| s04 | `S: seal(R1)` ‖ `T1(RC): w(R1)` ‖ `S: a` | BLOCK → OK | `in/s04_seal_aborts.t` |
| s05 | `T1(RR)` begins ‖ `S: seal(R1) c` ‖ `T2(RR)` begins, both read and scan | T1 sees R1, T2 does not | `in/s05_readers_around_seal.t` |
| s06 | `T1(RR): r(R1)` ‖ `S: sealput(R1) c` ‖ `T1: i(R1)`, `w(R1)`, `d(R1)` | SEALED each; a later reader sees the marker | `in/s06_moved_marker.t` |
| s07 | s01 with a plain delete in place of the seal | CONFLICT | `in/s07_plain_erase_conflicts.t` |
| s08 | `T1(RR): r(R1)` ‖ `S: seal(R1) c` ‖ `T1: X(R1)`; then `T2: w(R2) c` ‖ `S: seal(R2) c` ‖ `T1: X(R2)` | X(R1) OK; X(R2) CONFLICT | `in/s08_lock_over_seal.t` |
| s09 | A READ COMMITTED seal waits for an ordinary writer. | A commit gives the seal UPDATED. An abort lets the seal proceed. | `in/s09_seal_waits_for_writer.t` |
| s10 | Seal a row and move it back into the delta store. Move in a row with no prior version as well. | Reads see the moved-in versions at their snapshots. The older writer can update the unchanged row. | `in/s10_moved_in_version.t` |
| s11 | T2 changes a row after T1 and T3 start their snapshots. Then the row is sealed and moved back. | T1's write and T3's lock both get CONFLICT from T2's change. | `in/s11_moved_in_conflicts.t` |
| s12 | A READ COMMITTED writer meets a moved-in version in flight. | The writer waits and then checks the commit beneath the move. The write succeeds. | `in/s12_rc_waits_for_moved_in.t` |
| s13 | `T1(RR): stmt, r(R1)` ‖ `S: seal(R1) c` ‖ `T1: hide(R1)`, `r(R1)`, `d(R1)`, then `stmt, r(R1)` | The hide is OK. The statement still reads R1, and a second change is SELFMODIFIED. The next statement does not read R1. | `in/s13_delete_older_than_seal.t` |

## 7f. Family K — key-share and no-key-update locks

KS is key share. NKU is no key update. These scenarios cover
the row lock modes and the version checks for updates that
keep a row's key. See
[`LOCKMGR.md`](../../LOCKMGR.md#113-key-share-modes).

| # | What the script checks | File |
|---|---|---|
| k01 | KS can lock a row while a key-preserving update is in flight. | `in/k01_ks_passes_kept_update.t` |
| k02 | A key-preserving update proceeds under another session's KS lock. | `in/k02_kept_update_passes_ks.t` |
| k03 | A key-changing update waits for KS to release the row. | `in/k03_key_change_waits_for_ks.t` |
| k04 | KS waits for a key change in flight. It gets CONFLICT when that change commits after its snapshot. | `in/k04_ks_waits_for_key_change.t` |
| k05 | KS accepts a key-preserving commit newer than its snapshot. Share detects a conflict. | `in/k05_ks_currency_passes_kept_commit.t` |
| k06 | NKU lets KS acquire the lock. Share and another NKU wait. | `in/k06_row_mode_matrix.t` |
| k07 | A KS holder upgrades to share. A key-preserving writer waits for it. | `in/k07_ks_converts_to_share.t` |
| k08 | A writer that kept the key must wait for KS when it later changes the key. | `in/k08_kept_writer_then_changes_key.t` |
| k09 | A READ COMMITTED writer gets UPDATED. It can read the latest version under NKU and retry the write. | `in/k09_kept_rewrite_after_reread.t` |
| k10 | A second update that keeps the key preserves the effect of the transaction's first key change. | `in/k10_kept_update_hides_no_key_change.t` |
| k11 | KS checks older committed versions for a key change when the newest version kept the key. | `in/k11_committed_key_change_under_kept_update.t` |
| k12 | A key-preserving update over the writer's own insert still makes KS wait for the insert to commit. | `in/k12_kept_update_over_own_insert.t` |

## 8. What sm does not detect, by design

At REPEATABLE READ, sm **does not** detect, and must not
fail:

- **Write skew** — two transactions reading a common set and
  each writing a different part of it (c02, c04).
- **Predicate write skew / phantom skew** — "insert it if
  the range is empty", concurrently (c03, c05).
- **The read-only anomaly** — a transaction that only reads
  observing a state no serial order produces (c07).

At every level, sm **does not** detect:

- **Read-read** anything. Readers neither block nor conflict
  (c20).
- **Writes to different rows.** Conflict detection is per
  row, never per store or per range (b08, c09).
- **A transaction's own** reads and writes conflicting with
  each other (a08, a09, c15).

It also does not detect anything across **processes**: one
process attaches a home directory
([`../DBMGR.md`](../../DBMGR.md#4-the-home-directory) §4), so all
of the above is within-process concurrency.

## 9. What this coverage is, and what it is not

**The enumeration is complete over these axes.** For two
transactions on one row, the write-write matrix is every
ordered pair from {update, delete, insert} where the loser's
operation is legal in its own snapshot — b01 through b07
and b18, plus the blocked variants b09 to b11, b17 and b22
to b24, the queue of waiters b19, the cycles of waiters b16,
b20, b21 and b28, and the two non-conflict answers b12 and
b13. Explicit locking crosses the same matrix in b26 to b29,
and b25 covers the locks a savepoint gives back. For read-write, it is
every way one transaction can read (point read of a present
row, point read of an absent row, scan of a range, open
cursor, cursor closed early, cursor moved on by a seek, a
storeid resolved in the catalog) crossed with every way
another can write into that read (update, insert, delete,
and a store dropped) — c02 to c06, c16 to c18, c21 to
c24, c30, c31 — plus the shapes that must not fail.

**Each scenario tests one schedule.** The scripts cover the
interleavings written here. A step marked `blocks` overlaps
with another session's step. The stress scenarios e02, e03,
e06 and e07 exercise concurrency under load. The unit tests
cover error codes, argument handling, engine state and
protocols such as index builds that need more than one store.

**Read committed is mostly pinned, not paired.** a15, a16,
f01 to f05 and f07 to f11 declare `session <name> rc` and run
once, because the level is what those scenarios are about;
b35 and b36 alone run it as one axis, under `pairings
levels`. Every other script runs at repeatable read and
above, where the four pairings say something. What a15 and
a16 pin is the level's definition — a fresh snapshot per
call, and one snapshot per statement between `stmt`
boundaries — and family F its writes, not its interaction
with SSI, which §7.4 settles by making non-serializable
transactions untracked.

**It assumes two stores and a single process.** Rows
live in the first; the second exists to be dropped and
looked up, which is all a17 and c31 need of it. Crash
recovery, two-phase commit, garbage collection and the API
surface are covered by `test/`, not here. Where those
interact with visibility — a prepared transaction's writes,
the reclamation a dropped store waits for — the scenarios
live there.

**Every claim in the tables above is executed.** If a table
cell and the engine disagree, `make test` fails. A cell with
no scenario behind it does not exist in this document, and a
scenario with no row in the tables would be an omission worth
fixing.

**The scenarios were checked against a broken engine, not
only a working one.** A suite that asserts nothing passes
just as quietly as one that asserts everything, so three
deliberate breakages are run against it. Each is one edit to
`src/access.cc`, named here so the count can be reproduced:

| Breakage | The edit | Scenarios that catch it |
|---|---|---|
| **A** — a point read leaves no SIREAD | drop the `ssi_on_read` call in `access_read` | 21: 18 of family C, and p02, p09, p10 |
| **B** — no first-committer-wins | drop the `SM_ERR_CONFLICT` branch in `access_write` taken when `commit_ts > snapshot_ts` | 22: 16 of family B, and f06, g01, p04, s02, s07, s11 |
| **C** — no snapshot visibility | in `visible()`, drop both the `v.wts > view.snapshot_ts` short circuit and the closing `commit_ts <= view.snapshot_ts`, so any committed version shows | 23: 12 of family A, c12, c16, c23, c37, g01 to g03, p02, p05, s05, s13 |

Re-measure after a change to the engine's concurrency
control: if a breakage stops failing, a scenario has stopped
asserting. Measured on 2026-12-28, with `c37`, on versioned and
chained stores; `a16` catches C on chained stores alone. Each
count grew since `44bd134` (18, 18 and 17) by scenarios added
later. Under B, `b19` can hang: stop its driver, and count it.
`2ae8668` was the first measurement to name its edits. The
counts before that — 14, 11 and "5 of the 6 it
should" — were recorded without naming the edit, so only A's
is comparable, and it holds: the 14 family-C scenarios that
caught it then still do.
