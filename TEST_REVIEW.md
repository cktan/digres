# Review of the tests

A review of 2026-12-28, at commit `2976420f`. It answers three
questions: whether to split the tests in two tiers, whether each
part is safe in threads, and what the tests do not reach. It
proposes changes, and makes none.

Each number says where it comes from:

- **Measured**: run for this review on one ARM machine with 4
  cores and 15 GB of memory. Other work ran beside it, so times
  can be high.
- **Read**: found by reading the code.
- **Estimated**: a guess from the measured numbers.

## 1. The answer on check-in and nightly tests

The **check-in tests** run before each check-in. The **nightly
tests** run each night.

**Add nightly tests. Do not cut the check-in tests.**

- The check-in tests are all of `make -j4 test`, as it is today.
  The whole run took 3 min 28 s after the build (measured, from
  `build/test-logs`). That is short enough to run before each
  check-in.
- The 80/20 guess is right for lines of code. Suites that take
  19% of the summed time reach 83% of the lines (§2.2).
- The split still gains little. The suites run side by side, so
  the longest one sets the time. Without the slow 80% the run
  is about 2 minutes shorter (estimated).
- The nightly tests are not the slow part of today's tests. They
  are the work that no command runs today: sanitizers on whole
  suites, fuzzing with new seeds, crash loops, and long stress.
- The bugs just found (§4) show why. For three of them we looked
  up the faulty lines: the tests ran those lines, and passed.
  More of the same tests does not find such bugs. Another kind of
  test does.

## 2. Coverage against time

### 2.1 Lines and branches reached

Measured with gcov, on all of `make test` but the `sq_parse` and
`colcursor` stages. For dg, only the files digres added are
counted, not PostgreSQL's.

| Part | Lines | Lines reached | Branches reached |
| --- | --- | --- | --- |
| ty | 12,218 | 96.3% | 85.2% |
| sm0 | 1,373 | 93.7% | 76.8% |
| sm1 | 7,467 | 92.7% | 79.3% |
| sm2 | 4,132 | 95.6% | 83.8% |
| sm3 | 8,303 | 94.6% | 78.2% |
| sm.cc | 1,863 | 85.5% | 42.2% |
| aa | 1,013 | 94.1% | 77.4% |
| fx | 1,841 | 93.9% | 83.7% |
| dg, added files | 9,339 | 91.0% | 71.4% |

- These are high numbers. Coverage by line is not the problem.
- sq is not in the table. Most of its lines are PostgreSQL's
  grammar and generated code.
- Not measured: the lines digres changed inside PostgreSQL's
  own files.

### 2.2 What each suite adds

Measured. The times of the unit suites are for one suite alone.
The times of dg's stages are from the last full run, side by
side. The times of `mvcc` and `rel` are estimated. "Reached
alone" is the share of all 48,808 lines, without the grammar and
generated code. "Only here" is the lines no other suite reaches.

| Suite or dg stage | Time | Reached alone | Only here |
| --- | --- | --- | --- |
| sq | 1 s | 1.1% | 165 |
| ty | 7 s | 23.5% | 1,593 |
| sm0 | 8 s | 2.6% | 236 |
| aa | 13 s | 12.5% | 36 |
| sm1 stress (`mvcc_tests`) | 14 s | 6.0% | 304 |
| sm2 | 22 s | 15.9% | 1,027 |
| fx | 36 s | 5.7% | 228 |
| rel | 45 s | 32.3% | 248 |
| sm1 | 61 s | 13.7% | 431 |
| sm3 | 72 s | 34.5% | 613 |
| mvcc scenarios | 90 s | 8.3% | 746 |
| dg initdb | 15 s | 14.3% | 66 |
| dg run | 86 s | 60.4% | 242 |
| dg server | 88 s | 54.5% | 377 |
| dg fx_decimal | 91 s | 30.3% | 135 |
| dg slt | 97 s | 41.3% | 227 |
| dg estimate_drift | 108 s | 24.5% | 0 |
| dg fx_scan | 185 s | 33.1% | 314 |
| dg pgregress | 201 s | 57.8% | 434 |

- In the best order, the first nine suites sum to 234 s and
  reach 82.6% of the lines. All of them sum to 1,240 s and
  reach 93.2%.
- `estimate_drift` reaches no line of its own. It checks the
  planner's estimates, which coverage does not see. Keep it.
- Few cases are slow. Over 1 s: 8 of sm3's 445 cases, and 4 of
  sm1's 434. The slowest case is fx's `join: random plans
  against the loop`, at 17.5 s.

## 3. Thread safety

### 3.1 State that threads share

Read in the code. The list of globals was measured with `nm` on
the built objects: every writable symbol that is not
thread-local.

| Part | Shared state | How it is protected | Tested from several threads |
| --- | --- | --- | --- |
| ty | the zone cache and pack; the regex engine's pointer | `g_mu` ([`timezone.cc`](ty/src/timezone.cc#L1927)); atomics | the clock, the errors and the allocator; the zone cache: no test found |
| sq | none | | yes, `threads parse at once` |
| sm0 | the log hook; the fd ceiling; the timer thread | a mutex; atomics; a mutex | yes, 12 interrupt and timer cases |
| sm1 | locks, commits, snapshots, SSI, GC, buffer pool | a mutex each; the order of the lock table's is written in [`db.h`](sm/sm1/src/db.h#L502) | yes: locks, commits, pool, 2PC, the `e0x` stress |
| sm2 | B+tree pages | page latches of sm1's pool | yes, 6 tree cases |
| sm3 | the catalog; the sealer; the builder; the btree reaper | `shared_mutex`; `g_mu` then the sealer's `mu`; a mutex each | DDL, trees and reapers: yes. The sealer against locks: no |
| sm.cc | catalogs and sessions of an environment | `mu` | through dg only |
| aa | the snapshots of roles and objects | one mutex, two commit mutexes | yes, 4 cases |
| fx | none | | not needed |
| dg | `pcb`, written before threads start; `shmem` | atomics, or a mutex a field | through `server.sh` and `run.sh` |

- **No unprotected global was found in the product's paths.**
  dg's build enforces this: `cxx_thread_local.py --check` fails
  the link on a writable global that is not listed in
  [`process_wide.txt`](dg/src/tools/process_wide.txt). ty, sm,
  aa, fx and sq have no such check.
- **Test hooks are the exception.** `fail_posts`
  ([`tree.cc`](sm/sm2/src/tree/tree.cc#L549)) is a plain `int`.
  The four `col_*_hook` functions
  ([`table.cc`](sm/sm3/src/table/table.cc#L1806)) are plain
  `std::function`. Background threads read them. A test must set
  them before such a thread starts.
- **glibc calls that are not reentrant:** none found that a
  session reaches. `setlocale()` and `setenv()` run only at
  start. A session's locale check uses `newlocale()`.
  `strerror()` is a macro over the reentrant form. sm's two
  `readdir()` calls use a stream of their own, which the rules
  allow. This was a search by name, so a call inside a library is
  not seen.
- **Lock order** is in comments, a module at a time. The one full
  statement is in `db.h`, for the lock table. No document gives
  the order across sm3's and sm1's mutexes. One case to write
  down: the sealer holds its `mu` while it takes sm1's snapshot
  ([`sealer.cc`](sm/sm3/src/colstore/sealer.cc#L190)).

### 3.2 What the thread sanitizer covers today

| Part | Its `make tsan` runs | Not covered |
| --- | --- | --- |
| ty, sq, sm0, aa | the whole suite | |
| fx | the whole suite | fx inside digres is not instrumented |
| sm1 | 1 of 434 cases | the other cases, scenarios and `e0x` stress |
| sm2 | the tree cases | the other cases |
| sm3 | the reapers' cases | the sealer, the builder, DDL |
| sm.cc, rel | nothing | only what dg's run reaches |
| dg | `run.sh`, then `server.sh` | ty, sq and fx are plain; `fx_scan`, `slt`, `pgregress` do not run |

Nothing runs any of these on a schedule. `make test` runs none.

**Two faults stop these targets on this machine (measured):**

- **The BTI fault is fixed for dg only.** On an ARM CPU that
  enforces BTI, a program under the sanitizer can die of
  `SIGILL`. dg preloads [`nobti.cc`](dg/test/nobti.cc). The other
  parts do not. sm1's one `make tsan` case, in a build of the
  same sources and libraries, died with status 132, and so did
  sm3's suite. With the preload both ran. ty's test program runs
  without it. The targets of sm0, sm2, aa, fx and sq were not
  tried.
- **RocksDB's known race fails dg's run.** `run.sh` under the
  sanitizer gave one report, RocksDB issue 1 of `ISSUE.md`
  (`pmull_runtime_flag`). The script then fails, and `make tsan`
  stops before `server.sh`. The suppression that `ISSUE.md`
  recommends is not in the tree.

### 3.3 Whole suites under the sanitizer

Measured for this review, with the preload, on the debug
sources and an instrumented RocksDB:

| Run | Time | Result |
| --- | --- | --- |
| sm1, all 434 cases | 208 s | passed, no report |
| sm3, 444 of 445 cases | about 9 min | passed, no report |
| dg `run.sh` | 283 s | one server with the RocksDB race, no other report |
| dg `server.sh`, serial | 899 s | two servers with the RocksDB race, no other report |

- The suites are cheap enough for each night. There is no reason
  to keep the short lists of cases.
- One sm3 case was stopped after 9 minutes: `tree: scans agree
  with the rows under writers moving them`. Its writers grow the
  table until its 600 scans end, and each scan is then slower. It
  needs a limit on the writers.

## 4. The bugs just found, as a check on the method

| Issue | Lines run by a test | The kind of test that finds it |
| --- | --- | --- |
| 1.32, SSI edge lost when a node is freed | yes: `free_node()` 43 times, 11 with an edge to drop | random serializable histories, checked for a serial order; one new scenario |
| 1.33, `ON CONFLICT DO NOTHING` beside an insert | yes: the take-back ran once | two sessions, compared with PostgreSQL (`pair.py`) |
| 1.34, one lock stops the sealer | not looked up; dg's stages reach 85% of the file | each background thread, run while a session holds a lock |
| dg 108, `TRUNCATE` under a savepoint | yes: `smstore_truncate()` 170 times | statements in savepoints, compared with PostgreSQL |
| dg 109, `date_part` of an infinite date | not checked | expression fuzzer (`expr.py`) |
| dg 110, tiny float to numeric | not checked | expression fuzzer |
| dg 111, `SET` of a restricted parameter | not checked | roles, compared with PostgreSQL (`acl.py`) |

- A line that runs is not a line that is checked. These bugs are
  in the order of events between sessions, or in rare values.
- The thread sanitizer finds none of them. They are errors of
  logic, under the right mutex.

**The scripts in `bench/build/review` should join the tests.**
That directory is ignored by git, so a clean loses them. They
need PostgreSQL 18.6, which `pgregress` already needs. They print
each difference, so each needs a list of the differences that are
by design before it can pass or fail.

| Script | Time | Tier |
| --- | --- | --- |
| `pair.py`, 576 cases of two sessions | 28 s | check-in |
| `ssi.py`, `misc.py`, `acl.py` | seconds each | check-in |
| `fuzz.py`, `query.py`, `expr.py` | 50 s a batch | nightly, new seeds |
| `idx.py`, `conc.py` | as long as asked | nightly |
| `crash.sh`, 3 rounds of `kill -9` | about half a minute (estimated) | nightly, many rounds |

## 5. The largest gaps

1. **Statements that `pgregress` skips.** The ported suite has
   5,976 statements marked `--dg-skip` and 1,395 marked
   `--dg-differs` (measured). Most are features left out by
   design, but no mark says which. One example:
	- Every window frame `RANGE BETWEEN n PRECEDING` with an offset
	  fails with `relation 2603 cannot be opened: digres has no
	  catalog tables`.
	- `window.sql` meets it 56 times, all marked as skipped, with
	  the error as the reason.
	- It is a known gap: [`dg/UNSUPPORTED.md`](dg/UNSUPPORTED.md)
	  §4 says it is refused. But the user sees an internal error,
	  and the skip does not name the entry.
	- gcov pointed at it: `in_range_numeric_numeric()` never ran.
2. **Crashes of the column store.** sm1 kills a process at random
   points. sm3's unit tests never do. `server.sh` kills the
   server at a few chosen points. Nothing repeats a crash during
   a seal, a compaction or a fold.
3. **Disk errors.** No test was found that fills the disk, or
   fails a read, under sm2, sm3, fx or dg. sm1 tests a failed
   sync.
4. **Background threads against sessions.** Issue 1.34 is one.
   The builder and the reapers have the same question: what if a
   session holds the lock?
5. **SERIALIZABLE at random.** `e02` checks one invariant. No
   test makes random histories and looks for a cycle.
6. **Error branches of the wrapper.** sm.cc reaches 42% of its
   branches. `rel` drives it with valid calls.
7. **Smaller code that no test reaches:**
	- fx's rescan, `rescan_fx()`
	  ([`fx_scan.c`](dg/src/backend/access/sm/fx_scan.c#L896));
	- the combine and serialize functions of numeric aggregates,
	  about 100 lines
	  ([`decimal.c`](dg/src/backend/utils/adt/decimal.c#L1674)),
	  which can be dead code;
	- a session thread that cannot start
	  ([`session_thread.c`](dg/src/backend/utils/init/session_thread.c#L237)).

## 6. The proposal

### 6.1 Check-in tests

- **Contents:** all of `make -j4 test`, with `pair.py`, `ssi.py`,
  `misc.py` and `acl.py` as one more dg stage.
- **Budget:** 5 minutes after the build, on 4 cores. The new
  stage is about 1 minute, and runs beside the others
  (estimated).
- **On a `wip-` branch:** `./test.sh --changed`, which exists,
  and picks the parts from the changed paths.
- **Rule:** the check-in tests have no random seed. The same
  commit gives the same result.

### 6.2 Nightly tests

Times are measured where §3.3 or the text gives them, and
estimated for the rest.

| Job | What it finds | Time |
| --- | --- | --- |
| Whole suites under the thread sanitizer: ty, sq, sm0 to sm3, aa, fx, dg | races, lock order | about 40 min |
| The unit suites with UBSan; with ASan, one build each | bad memory use, undefined behavior | about 30 min |
| `fuzz.py`, `query.py`, `expr.py` with new seeds | wrong results | 60 min |
| `idx.py`, `conc.py`, random serializable histories | order of events | 30 min |
| `crash.sh`, 50 rounds, with seals and folds running | lost or torn rows | 15 min |
| The check-in tests on the release build | errors that `-O3` or `NDEBUG` shows | 10 min |
| `make -C dg isolation` | locks, against PostgreSQL's specs | 6 min (measured: 379 s, passed) |
| `slt` with `select5.test`, `slt-corpus`, `leaks` | wrong results, leaks | about 20 min |

- **Budget:** 4 hours. The sum is about 3.5 hours if the jobs run
  one after another.
- ASan and UBSan need a build each: together they do not link on
  this ARM machine, as the program is too large.

### 6.3 How a test gets its tier

A test is a check-in test unless one of these is true:

- it needs a special build;
- it takes a random seed, or is better the longer it runs;
- one case takes more than 20 s alone, and cannot be made
  shorter. The rule is for a case, not for a suite or a dg stage.

Mark a nightly case of doctest with `TEST_SUITE("nightly")`.
`make test` then excludes it with `-tse=nightly`. No case needs
the mark today. dg's nightly jobs are scripts that `stages.sh`
does not list.

### 6.4 How it runs, and what a failure leaves

One new script, `nightly.sh`, beside `test.sh`:

1. Fetch `origin/main`, and check it out in a directory of its
   own under `bench/build/nightly/`.
2. Build, and run each job with a time limit. A job that fails
   does not stop the others.
3. Write one log a job, and one summary: the commit, each job's
   result and time, and each seed.
4. For a failure, write the one command that runs it again, with
   its seed and commit. Keep its data directory for a week.
5. End with a status that is not 0 if a job failed, so that
   `cron` can report it.

Reproduce a failure on that commit first, then on `main`. A fixed
bug adds a small check-in test, not only a nightly seed.

### 6.5 Rules of `CLAUDE.md` that change

- **Verification:** the check-in tests stay the gate for a merge,
  unchanged. Add: read the last nightly summary before a merge,
  and do not merge a change to threads or locks over a red one.
- **A change to threads, latches or shared state:** run the
  thread sanitizer on the parts it touches before the merge. Do
  not wait for the night.
- **Accepting `pgregress` output:** a new `--dg-skip` or
  `--dg-differs` needs a reason: left out by design, or an
  issue's number.
- **`TESTING.md`:** its 13 minutes for a run is not what this
  machine shows. Measure it again.

### 6.6 The order of work

1. **Repair the sanitizer targets**: add the RocksDB suppression,
   and the BTI preload for sm and aa. All the nightly thread
   jobs need it.
2. **Move the review scripts into `dg/test`**, and add the
   check-in stage.
3. **Widen the sanitizer lists** of sm1, sm2 and sm3 to the whole
   suites.
4. **Write `nightly.sh`** with the jobs that exist.
5. **Read the `pgregress` skips by reason**, and file those that
   are not by design.
6. **Write the new tests**: random serializable histories,
   crashes during seals, background threads against held locks,
   disk errors.

## 7. Decisions for the user

- Which machine runs the nightly tests, and at what hour? The
  development machine is too small to share with other work for 4
  hours.
- May the nightly run write an entry in `ISSUE.md` itself, or
  only a summary?
- May the check-in tests need PostgreSQL 18.6 for the new stage?
  `pgregress` says SKIPPED without it, and the new stage can do
  the same.
- `RANGE` with an offset is refused today. Build it, or give it a
  clear error?

## 8. What was not measured

- Lines digres changed inside PostgreSQL's files.
- ty, sq and fx instrumented inside digres, and rel and the mvcc
  scenarios, under the thread sanitizer.
- ASan on sm1, sm2, sm3 and dg. They have no target for it.
- The check-in tests on the release build, `slt-corpus` and
  `leaks`.
- Any nightly job for a whole night.
