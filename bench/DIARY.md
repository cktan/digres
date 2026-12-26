# Benchmark diary

One entry for each benchmark run, the newest first. An entry
says what ran, what came out, and what to do next. The full
figures are in the results file that the entry links.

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
