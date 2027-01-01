# bench/rowstore: the row store benchmark

This suite measures single-row OLTP statements on digres's row
store and on PostgreSQL 18. Both systems sync each commit to
disk.

## 1. How to run it

```
make -C dg release -j4
bench/rowstore/run.sh
```

A run of the `pk` and `idx3` groups takes about 4 to 5 hours and
10 GB of disk. The `pgbench` group adds about 1.5 hours. The
header of `run.sh` lists the settings. A short test run:

```
ROWS=200000 CLIENTS="1 16" ROUNDS=1 SECS=3 WARM=1 \
  SHARED_BUFFERS=512MB bench/rowstore/run.sh
```

## 2. The table

```
t (id int8 primary key, k1 int8, k2 int8, k3 int8,
   n int8, filler text)
```

- The base has 10 million rows. `filler` is 100 bytes of hex.
- `k1` is a permutation of the row numbers, so one value finds
  one row. `k2` is one too. `k3` has 1000 values.

These workloads are in [`one-table/`](one-table/), one `.sql` file
each, and `one-table/run.sh` runs them alone.

The suite runs two index groups. digres builds LSM indexes,
and PostgreSQL builds B-tree indexes.

| Group | Indexes |
|---|---|
| `pk` | the primary key |
| `idx3` | the primary key, and `k1`, `k2`, `k3` |

A third group, `pgbench`, holds the tables of `pgbench -i`.
`SCALE` is `ROWS` / 100,000, so the default is 100.

## 3. The workloads

| Workload | One transaction | Groups |
|---|---|---|
| `insert` | insert one row | both |
| `update` | add 1 to `n` of one random row | both |
| `update-key` | set `k1` of one random row | `idx3` |
| `read-pk` | one row by primary key | `idx3` |
| `read-sk` | one row by `k1` | `idx3` |
| `read-range` | 100 rows by a range of `k1`, fetched | `idx3` |
| `read-ionly` | a count of 100 keys of `k1`, index only | `idx3` |

The `pgbench` group runs `pgbench`'s built-in scripts, with its
startup `VACUUM`. Each one has a directory with a `run.sh` that
runs it alone.

| Workload | One transaction |
|---|---|
| [`tpcb-like`](tpcb-like/run.sh) | three updates, one select, one insert; clients wait on the branch rows |
| [`simple-update`](simple-update/run.sh) | one update, one select, one insert |
| [`select-only`](select-only/run.sh) | one select by primary key |

The run saves the plan of each statement in `build/run/plans/`.
Check the plans after a change to the planner.

## 4. The method

- Each workload runs with 1, 16 and 64 clients, for 3 rounds
  of 60 s, after 15 s of warm-up. The two systems alternate.
- After the load, the script restarts the server and waits
  until the disk is quiet. Without this step, the digres base
  holds gigabytes of live WAL.
- A write workload starts each run from a copy of the base.
- `shared_buffers` is 4 GB and `max_connections` is 100 on
  both.
- PostgreSQL runs with `fsync`, `synchronous_commit` and
  `full_page_writes` on, and `max_wal_size` at 4 GB. It runs
  with `wal_init_zero` and `wal_recycle` off: it does not reuse
  or zero-fill WAL files. The last three settings are not its
  defaults.
- The table gives the median of the rounds: tps, p50 and p99
  latency, and KB written to the disk a transaction. The read
  workloads log a tenth of their transactions.

## 5. Limits

- The data fits in memory. The suite does not measure read I/O.
- `pgbench` shares the processors with the server.
- KB a transaction counts all writes to the device. PostgreSQL
  writes most changed pages at a checkpoint, so a run of 60 s
  can miss them.
- Compare runs of one machine only.

## 6. Memory over time

[`memory/`](memory/) looks for leaks of memory, file descriptors
and threads. It does not compare with PostgreSQL.

```
make -C dg release -j4
bench/rowstore/memory/run.sh tpcb
bench/rowstore/memory/run.sh select1
bench/rowstore/memory/run.sh read-pk
bench/rowstore/memory/floors.sh
```

- `run.sh` samples the server each second for 10 minutes, and
  draws two graphs. `tpcb` keeps 8 clients connected. The other
  two connect, run one query and disconnect, in a loop.
- `run.sh` adds a line to
  [`memory/history.tsv`](memory/history.tsv). Compare the lines
  of one machine only.
- A curve of `tpcb` that rises is not proof of a leak: memtables
  fill, and `malloc` keeps free pages.
- `floors.sh` gives the proof. It prints the memory in use after
  each of 12 rounds, with the memtables flushed. It takes 40
  minutes.
- `arenas.sh` measures speed: what a limit on `malloc`'s arenas
  costs. Run it on the benchmark machine only.

The last results are in
[`20261231-rowstore-memory.md`](../results/20261231-rowstore-memory.md).
