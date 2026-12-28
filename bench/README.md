# bench: the benchmarks of digres

This directory holds the benchmarks of digres. Most compare
digres with PostgreSQL 18 on the same machine. Each script
starts with a comment that tells how to run it and what its
environment variables are.

| Where | What it holds |
|---|---|
| `run.sh`, `perf.sh` | the two main entry points; `lib.sh` and `judge.py` serve `perf.sh` |
| `queries/` | the queries and the data of `run.sh` |
| `micro/` | scripts that measure the cost of one code path |
| `leak/` | long runs and the search for memory leaks |
| `suites/` | the cases of the gate, and the larger suites |
| `results/` | the reports of past runs |
| `test/` | the test of `judge.py` |
| `DIARY.md` | one entry for each benchmark run |
| `history.tsv` | a line for each case of each gate run |

## 1. Rules for every run

- Use the optimized build, `dg/build/digres-release`
  (`make -C dg release -j4`): a debug build's number measures
  the build. `run.sh` refuses a debug build of either side: a
  server whose `debug_assertions` is on, or a digres whose
  `--build` is not a release's.
- Use PostgreSQL 18.6 in `../ext/pg18.6/install`, optimized,
  and its `pgbench` and `psql`: `make` builds them
  ([`../ext/Makefile`](../ext/Makefile)).
- Data directories, instances and logs go under `bench/build/`,
  not `/tmp`. The scripts do this.
- Compare digres with PostgreSQL, not with an older digres.
- **Let `perf` count.** A system with
  `kernel.perf_event_paranoid` above 1 refuses:
  `sudo sysctl kernel.perf_event_paranoid=1` allows it until the
  next reboot. To keep it:

  ```
  echo 'kernel.perf_event_paranoid = 1' |
      sudo tee /etc/sysctl.d/90-perf.conf
  ```
- **See which hardware counters a virtual machine has.** It may
  have none, or only some:

  ```
  perf stat -e instructions,cycles -- true
  ```

  If `instructions` says `<not supported>`, as on a GCP
  `n4a-standard-4`, which has `cycles` alone, the instruction
  counts cannot run there: the scripts of "Cost of one code
  path" that count instructions.
- **On a machine whose clock varies** (a VM, a laptop),
  latency swings run to run with the same work. Compare
  instructions per statement instead: pin the server
  (`taskset -c 0-3`) and pgbench (`taskset -c 4`), and count
  the server's with `perf stat -e instructions -p PID` over a
  fixed `pgbench -t N`.

## 2. The performance gate: perf.sh

The gate answers one question: is this code slower than the code
of a base commit?

It is run by hand, on one machine, and no commit or merge waits
for it. Development is on many machines, with different
processors and disks, so a run on another machine does not
compare with the history. A run after a merge must name its base,
such as the last commit in `history.tsv`: the default base is
then the same code.

```
bench/perf.sh gate          # against the merge base
bench/perf.sh gate 249a48d  # against a commit
bench/perf.sh full          # against PostgreSQL, for the record
bench/perf.sh report        # the history, case by case
```

It does these steps:

1. Build the release server of the working tree.
2. Build the release server of the base commit, in a worktree
   under `build/perf/`. The binary is kept for the next run.
3. Load one instance for each server: `pgbench` at scale 100.
4. Run every case on each server, for 3 rounds of 30 s. The
   server that goes first alternates.
5. Take the ratio of the two servers in each round, then the
   median of the ratios. `judge.py` does this.
6. Fail if a case drops more than its limit.
7. Append the medians of the working tree to `history.tsv`.

A run takes about 20 minutes, and the builds. The exit status is
0 if nothing is slower, 1 if a case is, and 2 if the run failed.

| File | What it holds |
|---|---|
| `suites/gate.cases` | the cases: name, clients, `pgbench` arguments |
| `suites/gate.limits` | the largest drop allowed for a case |
| `history.tsv` | a line for each case of each gate run |
| `test/judge.sh` | the test of `judge.py` |

Rules for the gate:

- Commit the new lines of `history.tsv` after a run.
- A case runs with `pgbench`'s startup `VACUUM`. A run with
  `-n` measures a different plan (`ISSUE.md` §2.17).
- Compare only runs of the same length. Short runs and long
  runs differ.
- A run with other settings (`SECS`, `REPS`, `SCALE`) is not
  recorded.
- If the gate fails, fix the change, or record the cost and ask.
  Do not raise a limit to make a run pass.

A run of `main` against itself on 2026-12-28 moved no case by
more than 2.8%. A single round moved by up to 5%. The limit of
each case is 7% (`DEFAULT_LIMIT` in `judge.py`).

`full` runs the same cases on PostgreSQL 18, with durable
commits, and on the working tree. It fails nothing. It records
both in `history.tsv`, as suites `full` and `full-pg`.

The gate has limits of its own:

- It sees only its cases. A `SELECT` of one key in a small hot
  table has no case.
- A slow drift under the limit passes each time. `report` shows
  it.
- Both servers share the machine with `pgbench`.

## 3. Query throughput: run.sh

`run.sh` is the main benchmark. It times five queries with
`pgbench`: prepared statements, one client, `Q_SECONDS` (10)
for each. It prints a table of digres against PostgreSQL.

```
DG_PORT=5432 PG_PORT=5433 bench/run.sh
DG_PORT=5432 PG_PORT=5433 make -j4 bench   # from the top
```

`make bench` builds `dg/build/digres-release`, then runs
`run.sh`. Both servers must run before you start it. The run
does these steps on each server:

1. Load the data again: `queries/load.sql`.
2. Run q0 and q4, which use no secondary index.
3. Make the regular indexes: `mkregidx.sql`.
4. Run q1 to q3.
5. Make the B-tree indexes: `mkbtidx.sql`.
6. Run q1 to q3 again.

A regular index is an LSM index: it keeps each entry as a
RocksDB key. A B-tree index is a B-link tree whose pages are
RocksDB values ([`../sm/BTREEINDEX.md`](../sm/BTREEINDEX.md)).
[`../PERF.md`](../PERF.md) has the results, against PostgreSQL
18, MyRocks and InnoDB.

| File | What it measures |
|---|---|
| `q0-pkget.sql` | one row by the primary key |
| `q1-sk10.sql` | a count by `lastname`: about 10 rows |
| `q2-sk180.sql` | a count by `state = 'CA'`: about 200 rows |
| `q3-skfetchrow.sql` | `phone` by `lastname`: an index, then each row |
| `q4-seqscan.sql` | a sum over the whole table: a sequential scan |

These files are in `queries/`. The data is `usertable.csv.gz`,
10,000 users. `gen.py` writes it, the same each time. The results of past runs on GCP are in
`results/`.

## 4. Cost of one code path

These scripts are in `micro/`, except `privcheck.sh`, which is
in `leak/`. They start their own servers. Most count
instructions, so the result does not change with the load on
the machine.

| Script | What it measures |
|---|---|
| `sqbench.sh` | the parse of a large `SELECT ... AND false`: parser and planner only |
| `sortload.sh` | a `COPY` of 5,000,000 rows into a table with three indexes; the sort spills (`KIND=lsm` or `btree`) |
| `idxopen.sh` | what 0, 1, 4 or 16 secondary indexes cost a statement that uses none of them |
| `pgbench-tpcb.sh` | `tpcb-like` on digres and PostgreSQL 18, by scale and clients |
| `rocksdb-insert.cc` | what an insert and commit cost in RocksDB alone |
| `colcursor.sh` | scans of a column store table, with a qual the row cursor pushes into its filter and the same qual it cannot push |

`colcursor.sh` compares a scan of digres with itself, as it
asks what the filter saves, not how digres stands against
PostgreSQL. It loads 2,000,000 rows, and runs each pair of
quals with `pgbench`: prepared, one client, 5 seconds. A qual
that the cursor cannot push, `x + 0 < K`, reads every row; the
executor tests it. The run of 2026-12-18 on the release build
(average latency in ms, one run each):

| Qual | Rows | Pushed | Not pushed | Ratio |
| --- | --: | --: | --: | --: |
| `count(*)`, `x < 1000` | 2,000 | 34.4 | 291.1 | 8.5 |
| `count(*)`, `x < 10000` | 20,000 | 37.4 | 291.2 | 7.8 |
| `count(*)`, `x < 100000` | 200,000 | 65.7 | 297.2 | 4.5 |
| `count(*)`, `x < 500000` | 1,000,000 | 186.3 | 324.2 | 1.7 |
| `count(*)`, `x < 1000001` | 2,000,000 | 332.8 | 336.9 | 1.0 |
| `count(*)`, `id <= 20000`, zonemaps | 20,000 | 3.3 | 272.7 | 82.6 |
| `count(*)`, `id <= 200000`, zonemaps | 200,000 | 31.3 | 276.7 | 8.8 |
| `count(*)`, `id <= 1000000`, zonemaps | 1,000,000 | 155.3 | 294.0 | 1.9 |
| `count(*)`, `x < 1000`, delta rows only (9,000) | 9 | 1.14 | 1.37 | 1.2 |
| `count(*)`, `s = 's7'`, a dictionary | 40,000 | 27.1 | 378.1 | 13.9 |
| `count(*)`, `t < '01'`, no dictionary | 7,713 | 471.3 | 515.6 | 1.1 |

The largest gain is from the zonemaps: a row group that cannot
meet the qual is not read at all. `x` is uniform, so no zonemap
prunes it, and its rows show what the cursor gains by dropping
rows alone. `id` ascends with the load. The gain follows how few
rows meet the qual. A column with no
dictionary gains little: the cursor does not make the key of
each row. When every row meets the qual, the filter costs
nothing that shows. The "not pushed" time includes the cost of
the extra expression, so the ratios are a little high.

## 5. Long runs and memory leaks

These files are in `leak/`.

| File | What it does |
|---|---|
| `soak.sh dg\|pg` | the school workload for 4 hours; samples memory and checks the data ([`SOAK.md`](leak/SOAK.md), scripts in `soak/`) |
| `leakupd.sh` | asks if `UPDATE` grows the memory of digres, on a table of 1000 rows |
| `leakrel.rel` | the same question through `sm.h` alone, with `rel` |
| `leakrel2.rel` | the soak's updates through `sm.h` alone, with two tree indexes |

[`LEAK.md`](leak/LEAK.md) tells how to find a leak: reduce the
workload to `rel`, then run it under valgrind.

## 6. Suites in directories of their own

- [`suites/rowstore/`](suites/rowstore/README.md): the row
  store benchmark, single-row inserts, updates and index reads,
  on digres and PostgreSQL 18.
- [`suites/oltp/`](suites/oltp/README.md): `pgbench`'s
  `tpcb-like`, `simple-update` and `select-only`, on digres
  and PostgreSQL 18.
- [`suites/write/`](suites/write/README.md): inserts and
  updates with 0 to 16 secondary indexes, and the bytes written
  for each transaction.

## 7. Benchmarks in other directories

- `sm/sm1/bench/locktab_bench.cc`: the lock table of sm1 alone,
  with threads, and no session or wait. `make -C sm/sm1 -j4`
  builds it as `sm/sm1/build/bench/locktab_bench`.

An earlier set of benchmarks, `old/`, was removed on 2026-12-28.
Some design documents still name its files. To read one:

```
git show 64493dd9:bench/old/DESIGN.md
```
