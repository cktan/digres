# Benchmark diary

One entry for each benchmark run, the newest first. An entry
says what ran, what came out, and what to do next. The full
figures are in the results file that the entry links.

## 2026-12-26: why the commit sync is slow

- **Code:** `bad85488`, with experiment patches that are not in
  the tree. Same machine, scale 100.
- **Full figures:**
  [`results-gcp/20261226-sync.md`](results-gcp/20261226-sync.md).

### What we learned

- A sync of a growing log file also commits the ext4 journal:
  1.3 ms against 0.38 ms for an overwrite.
- `fallocate` doubles 1-client tps. It gives 0% to 18% at 16
  clients, and nothing at 64.
- Reuse of full logs gives more, but it was lost at restart,
  and a log pool in sm kept it only in some runs.
- A write statement costs about twice PostgreSQL's CPU. Each
  row is one RocksDB `Write`, with its own zstd compression.

### Next

- `fallocate` for the log, then a decision on log reuse.

## 2026-12-26: tpcb-like with PostgreSQL's zero-fill off

- **Code:** `e8fadae1`, same machine and script as the baseline.
- **Run:** `wal_init_zero=off`, then that and `wal_recycle=off`.
- **Full figures:**
  [`results-gcp/20261226-1711.md`](results-gcp/20261226-1711.md).

### What we learned

- `wal_init_zero=off` alone changes little at 1 to 16 clients,
  by the median. At 64 clients it slows PostgreSQL by 20% to
  30%.
- With recycling off too, digres is at 41% to 67%. At scale 100
  with 1 client, it is 554 tps against 854, not against 1,416.
- So PostgreSQL's zero-filled WAL explains a part of the gap,
  and not all of it.

## 2026-12-26: where digres loses on tpcb-like

- **Code:** `b1b66704`, scale 100, same machine as below.
- **Method:** `pgbench -r`, timed `fdatasync` calls, `perf` at
  64 clients, and throwaway RocksDB option changes.

### What we learned

- A commit sync takes about 1.35 ms on digres and 0.55 ms on
  PostgreSQL. With 1 client, it is 1.35 of 1.67 ms.
- On a plain file, a sync of a growing file takes 1.31 ms, and
  a sync over zero-filled bytes takes 0.39 ms.
- sm1 zero-fills its log on WSL only, and it stays so: this
  machine must not zero-fill.
- At 64 clients, digres keeps the CPUs 71% busy and PostgreSQL
  96%. digres syncs for about 65% of the time.
- `rocksdb::DBImpl::Write`, under the row writes, takes 25% of
  the server's CPU samples. Most of it is writer threads that
  wait for and wake each other.

### Tried, no gain

- `recycle_log_file_num = 4`, with `max_total_wal_size` 256 MB:
  14 logs reused, sync still 1.23 to 1.35 ms.
- `allow_concurrent_memtable_write = false`: within noise.

### Next

- Find why no sync runs for 35% of the time at 64 clients.
- Count the RocksDB writes of a transaction, and join them.

## 2026-12-26: first pgbench tpcb-like baseline

- **Code:** `815b41e3`, digres row store, release build.
- **Against:** PostgreSQL 18.6, 4 Neoverse-V2 cores on GCP.
- **Run:** `bench/pgbench-tpcb.sh`, scales 10 and 100, median
  of 3 runs of 120 s, durable commits on both.
- **Full figures:**
  [`results-gcp/20261226-1051.md`](results-gcp/20261226-1051.md).

| Scale | Clients | digres tps | PG 18 tps | digres/PG |
| --: | --: | --: | --: | --: |
| 10 | 1 | 556 | 1,458 | 0.38 |
| 10 | 4 | 1,226 | 3,099 | 0.40 |
| 10 | 16 | 2,233 | 6,072 | 0.37 |
| 10 | 64 | 2,415 | 7,007 | 0.34 |
| 100 | 1 | 567 | 1,416 | 0.40 |
| 100 | 4 | 1,430 | 3,592 | 0.40 |
| 100 | 16 | 3,275 | 9,678 | 0.34 |
| 100 | 64 | 4,797 | 13,711 | 0.35 |

### What we learned

- digres is at 34% to 40% of PostgreSQL in all eight cells.
- Both sync once for each commit, so durability does not
  explain the gap.
- All 48 runs had 0 failed transactions, and the balance sums
  agreed.

### Problems found, not fixed

- digres refuses the `COPY FREEZE` of `pgbench -i` after a
  `TRUNCATE` in the same transaction. Both systems loaded with
  `-I dtGvp`.
- digres has no `pg_catalog.pg_partitioned_table`, which
  `pgbench` asks for. The run goes on.

### Next

- Time the syncs of both systems. With 1 client, a transaction
  takes 1.8 ms on digres and 0.7 ms on PostgreSQL.
- A guess, not tested: a sync of RocksDB's growing log costs
  more than a sync of PostgreSQL's preallocated WAL.
- Then profile the CPU.
