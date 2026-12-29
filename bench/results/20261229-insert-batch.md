# Index entries in the row's write, 2026-12-29

The measure of
[`sm/INSERT_BATCH_PLAN.md`](../../sm/INSERT_BATCH_PLAN.md), for
[`ISSUE.md`](../../ISSUE.md) §2.22.

- **Old:** the release build of `main` at `e9fa929e`. **New:**
  `wip-insert-batch`, which holds later commits of `main` too.
- **Load:** the `idx3` insert of
  [`suites/rowstore/`](../suites/rowstore/README.md), 10 million
  rows, on the machine of the earlier runs.
- **Method:** one base. Old and new in turn, each on a fresh
  copy, 15 s of warm-up and 45 s measured, 3 rounds. Median.

| Clients | old tps | new tps | change | old / new latency ms | old / new server CPU µs |
| --: | --: | --: | --: | --: | --: |
| 1 | 1588 | 1805 | +14% | 0.63 / 0.55 | 124 / 96 |
| 16 | 6426 | 9196 | +43% | 2.49 / 1.74 | 183 / 108 |
| 64 | 12283 | 16839 | +37% | 5.21 / 3.80 | 185 / 107 |

The rounds of each case agree within 3.5%.

A probe on the new build at 64 clients counted 1.02 RocksDB
writes and 0.98 iterator seeks a transaction. The old build
made 4.0 and 3.9.

PostgreSQL was not run here. Its earlier figures, from other
runs and so only a guide: 858, 6738 and about 17,500 tps at 1,
16 and 64 clients.
