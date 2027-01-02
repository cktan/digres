# Testing digres

```
make -j4 test
```

It runs every part's tests on the debug build, whatever
`DEBUG` is (`test.sh`). It builds each part once, then runs the
tests of ty, sm's levels and rel, sq, aa, fx and digres side by
side,
each to a log of its own, `build/test-logs/PART.log` (a `/` of
the part's name a `-`). A line says when each part ends, and how
long the run had taken; a run on this repository's 12-core
machine, its build already made, took 13 minutes. One run goes
at a time: a second refuses while the first holds its lock.

```
built in 4 s; testing: ty sm/sm0 sm/sm1 sm/sm2 sm/sm3 sm/rel sq aa fx dg
sq: PASSED (6 s)
ty: PASSED (6 s)
sm/sm0: PASSED (11 s)
aa: PASSED (81 s)
fx: PASSED (90 s)
sm/rel: PASSED (118 s)
sm/sm2: PASSED (171 s)
sm/sm3: PASSED (497 s)
sm/sm1: PASSED (629 s)
dg: PASSED (761 s)
test: PASSED (ty sm/sm0 sm/sm1 sm/sm2 sm/sm3 sm/rel sq aa fx dg)
```

`./test.sh sm dg` runs those parts alone, sm as its levels and
rel; `./test.sh sm/sm1` one level. A commit on a `wip-`
branch runs the parts it changes and the parts that build on
them; a merge into `main` runs them all
([`CLAUDE.md`](CLAUDE.md)). digres's tests run in stages side by
side (`dg/test/stages.sh`): the `.sql` files, `initdb`,
`server.sh`, `fx_scan.sh`, `fx_decimal.sh`, `fx_log_cancel.sh`,
`colcursor.sh`, the drift check, the sqllogictest
files, pgregress and sq's parser check. Each stage has a log of
its own, `dg/build/test/stages/STAGE.log`. A stage that fails has
its log printed. `server.sh` runs its checks in four groups at
once, each on a server of its own (`#@ groups` lines in the
script say which group has which check); `SERVER_SERIAL=1` runs
them on one server. With `DG_TEST_PORT` set, each stage has a
block of 10 ports of its own, from that port on. Set it where
the kernel's own ports start at 20000 or below, as the tests then
find no free port themselves. The log of the dg part ends with these lines:

```
sq_parse: PASSED (4 s)
colcursor: PASSED (6 s)
initdb: PASSED (8 s)
slt: PASSED (71 s)
estimate_drift: PASSED (76 s)
run: PASSED (130 s)
fx_scan: PASSED (167 s)
fx_decimal: PASSED (170 s)
pgregress: PASSED (178 s)
server: PASSED (192 s)
```

The Column Store and the row store are tested apart, so that a
change to one runs the tests of that one:

```
./test.sh --store col     # the Column Store's tests only
./test.sh --store row     # all but the Column Store's tests
./test.sh --changed       # pick from the paths that changed
```

- The Column Store's tests are sm2's `test_annex.cc` and
  `test_cg.cc`, sm3's `test_colstore.cc`, rel's `test_col*.rel`,
  all of fx, dg's `columnar*.sql`, `fx_scan.sh`,
  `fx_decimal.sh`, `fx_log_cancel.sh` and `colcursor.sh`.
  `server.sh` and the drift check test both
  stores and run in each.
- A part's `make test` takes `STORE=col` or `STORE=row` for the
  same: `make -C sm/sm3 test STORE=col`. ty, sm0, sm1, sq and aa
  have no Column Store test; they run in `row`, and not in `col`.
- `--changed` reads the paths that differ from `origin/main`,
  and the files not committed. It picks each part and its store,
  and prints them. The table gives what it picks. A `.md` file
  needs no test.

| A change in | Runs |
| --- | --- |
| fx | fx, and dg's Column Store tests |
| the Column Store's code or tests in sm2, sm3 or rel | the Column Store's tests of sm2, sm3, rel and dg |
| dg's `columnar*` tests, `colcursor.sh`, `fx_scan.sh`, `fx_log_cancel.sh` or `fx_scan.c` | dg's Column Store tests |
| the index code of sm2 (`tree/`, `rel/index.cc`), or a row test of sm2 | the row tests of sm2, sm3, rel and dg, and aa |
| the index code of sm3 (`builder/`, `btree_reaper/`), or a row test of sm3 | the row tests of sm3, rel and dg, and aa |
| a row test of rel | the row tests of rel and dg |
| the rest of sm2 | sm2, sm3, rel, aa and dg, both stores |
| the rest of sm3 | sm3, rel, aa and dg, both stores |
| the rest of rel | rel and dg, both stores |
| ty | every part except sq |
| sm0 | sm's levels, rel, aa, fx and dg |
| sm1 | sm1, sm2, sm3, rel, aa and dg |
| sq | sq and dg |
| aa | aa and dg |
| dg's other `.sql` tests, pgregress and slt | dg's row tests |
| the rest of dg | dg |
| a path it does not know | every part |

- The split trusts that the Column Store does not depend on row
  code that its tests do not reach. Before a merge into `main`,
  run every test, with no option.

The test binaries of `sm1`, `sm2`, `sm3` and `aa` do not sync
files (`ext/doctest/doctest_nosync.h`): their `fsync()` and
`fdatasync()` return at once. A power loss is not a thing a
test can make, and the syncs of a RocksDB create and open were
more than half of the time of these tests. To sync for real, set
`TEST_REAL_SYNC=1` in the environment.

One part's alone is `make -j4 test-ty`, `test-sm`, `test-sq`,
`test-aa`, `test-fx` or `test-dg`, on the debug build too. The output is
long: save it to a file and read that.

**Which test is running**: `make test` runs each doctest binary
with `-E` (`--echo`), which prints each test case's number and
name as it starts, and its time if it took 5 seconds or more. A
file beside the binary, `BINARY.active`
(`sm/sm2/build/test_sm2.active`, for one), holds the test case
it is in, its name, then its file and line. It goes when the run
ends; a run that crashed or hangs leaves it naming its test
(`ext/doctest/doctest_active.h`). Both live in `ext/doctest/`,
with the one copy of doctest.h.

```
cat ty/build/*.active sm/*/build/*.active aa/build/*.active \
    sq/build/*.active fx/build/*.active 2>/dev/null
```

What each is:

- **ty**: unit tests of the SQL type operations, chunk files
  and vector evaluator (`ty/test`).
- **sm**: each level's unit tests (`sm/smN/test`), the
  isolation scenarios of sm1's concurrency control
  (`sm/sm1/mvcc`, its specification: change one only with
  the maintainer's approval), and `rel` (`sm/rel/test`), which
  drives `sm.h` from scripts. `test_api.cc` there tests in C++
  what a script cannot express.
- **sq**: the parser's tests, unit tests and the SQL files of
  `sq/test`; `make -C sq corpus-test` checks it over
  PostgreSQL's regression SQL.
- **aa**: its unit tests.
- **fx**: unit tests of the columnar executor, hash groups,
  hash joins and spill files (`fx/test`).
- **dg**: the `.sql` files of `dg/test`, alone and in eight
  sessions; `initdb`; `server.sh`, a server driven by `psql`; the
  sqllogictest files of `dg/test/slt`, whose results are
  PostgreSQL 18's
  ([`dg/test/slt/README.md`](dg/test/slt/README.md)); and
  pgregress, PostgreSQL 18's regression files with what digres
  does not run commented out, against PostgreSQL's output
  ([`dg/test/pgregress/README.md`](dg/test/pgregress/README.md)).

**Keep test data off `/tmp`.** Set `TMPDIR` to a directory on a
real disk, on every machine, as `/tmp` may be in memory:

```bash
mkdir -p bench/build/tmp
export TMPDIR=$PWD/bench/build/tmp
```

Run on their own, outside `make test`:

| Command | What it runs |
| --- | --- |
| `make -C dg -j4 slt` | every sqllogictest file, `select5.test` too |
| `make -C dg -j4 slt-corpus` | the extended SQLite sqllogictest corpus |
| `dg/test/sqldiff.py` | random queries on PostgreSQL 18, a row store table and a column store table, which must agree; `--seed S --only K` runs query `K` of a seed again. `dg/test/sqldiff_test.py` checks the script itself, with no server, in `make test` |
| `dg/test/slt.sh FILE...` | some of them; `--pg18` runs them on PostgreSQL 18 instead |
| `make -C dg -j4 pgregress` | the ported regression files alone |
| `make -C dg -j4 isolation` | PostgreSQL 18's isolation specs, against `dg/test/isolation_specs.txt`; for any change to locks or waits; ten minutes |
| `make -C dg -j4 regress` | PostgreSQL 18's whole regression suite, unported: only measures what is missing |
| `make -C dg -j4 leaks` | the server under valgrind on `dg/test/leaks.sh` |
| `DEBUG=1 make -C sm -j4 asan` | the unit tests and scenarios of sm under the address and UB sanitizers; for any change to how sm owns or reads memory; three minutes, and five more to build it first |
| `DEBUG=1 make -C aa -j4 asan` | aa's unit tests under the address and UB sanitizers |
| `DEBUG=1 make -C fx -j4 asan` | fx's unit tests under the address and UB sanitizers |
| `make -j4 tsan` | the TSan build and its tests; for any change to threads, latches, locks or shared state |

A test opens with a one-line synopsis and numbered steps.
Before it is committed, it is shown to fail by breaking what
it checks.

## The nightly tests

`nightly.sh` runs what `make test` is too short for. The jobs
are whole suites under the sanitizers, the tests on the release
build, and the long scripts of the table above:

```
./nightly.sh                    # every job, on the newest origin/main
./nightly.sh tsan-sm3 leaks     # some of them; --list names them all
./nightly.sh --commit REF JOB   # on another commit
```

- **It uses every core for about 2 hours.** Run it on a machine
  with no other work. A run took 106 minutes on an ARM machine
  with 4 cores and 15 GB of memory (2026-12-31).
- **It needs 10 GB of disk**, beside `ext/`.
- **It does not touch your checkout.** It builds and tests in a
  git worktree of its own, `bench/build/nightly/src`. It tests a
  commit, never a change that is not committed.
- **Read `bench/build/nightly/latest/summary` first.** It has the
  commit, the result and time of each job, and for a job that
  failed its log and the command that runs it again.
- A job that failed keeps its test directories in `JOB.data`,
  beside its log. A run is deleted after 7 days.
- `SKIPPED` counts as a failure: a tool that the job needs is not
  installed.
- The job `sqldiff` has the date as its seed, which the summary
  shows. Set `SQLDIFF_SEED` to run it with another.
- The exit status is 0 if every job passed, 1 if one did not, and
  2 if the run could not start or was stopped.
- `NIGHTLY_DIR` names another place than `bench/build/nightly`.

To run it each night at 2, add a line to `crontab -e`:

```
0 2 * * * cd $HOME/p/digres && ./nightly.sh > bench/build/nightly.out 2>&1
```

The fetch needs an ssh key with no passphrase. The jobs are those
of the commit tested, so your checkout may be old.

To add a job, add a `job` line in `nightly.sh`: its name, its
limit in minutes, and its command.
