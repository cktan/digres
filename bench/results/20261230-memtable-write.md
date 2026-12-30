# `allow_concurrent_memtable_write=false`, 2026-12-30

The experiment that
[`20261230-rowwrite.md`](20261230-rowwrite.md) asked for, for
[`ISSUE.md`](../../ISSUE.md) §2.22.

- **Code:** the release build of `main` at `ad431b21`, and the
  same with the option set to false in `db_options()`. The
  change was not committed.
- **Load:** the `pk` and `idx3` inserts, 10 million rows, 4
  processors.
- **Method:** one base for each case. Old and new in turn, each
  on a fresh copy, 15 s of warm-up and 45 s measured, 3 rounds.
  Median.

## Result: not worth it

| Case | Clients | old tps | new tps | change | old / new server CPU µs |
| --- | --: | --: | --: | --: | --: |
| `pk` | 1 | 1907 | 1910 | +0.1% | 80 / 81 |
| `pk` | 16 | 10296 | 10035 | -2.5% | 89 / 84 |
| `pk` | 64 | 17486 | 17711 | +1.3% | 87 / 81 |
| `idx3` | 1 | 1772 | 1782 | +0.6% | 95 / 96 |
| `idx3` | 16 | 9063 | 8856 | -2.3% | 107 / 98 |
| `idx3` | 64 | 16697 | 17218 | +3.1% | 106 / 99 |

The rounds of each case agree within 4%.

## The write got faster

A trace of the row writes of `pk` at 64 clients, as before:

| | on | off |
| --- | --: | --: |
| a row's write, mean | 0.66 ms | 0.26 ms |
| waited to join a write group | 0.40 ms | 0.24 ms |
| waited for its group to finish | 0.23 ms | none |

So the reading of the wait was right: the threads of a group
wait for each other.

## The transaction did not

Entry and return probes on `pk` at 64 clients, 2 s, 2 rounds:

| Step, mean | old | new |
| --- | --: | --: |
| RocksDB write (`WriteImpl`) | 0.46, 0.44 ms | 0.19, 0.20 ms |
| commit (`finish_commit`) | 2.92, 3.00 ms | 2.96, 3.14 ms |
| sync (`SyncWalImpl`) | 1.20, 1.25 ms | 1.39, 1.48 ms |
| syncs a second | 661, 642 | 622, 587 |
| latency of a transaction | 3.63, 3.58 ms | 3.34, 3.46 ms |

- The commit and its sync took a little longer, and part of the
  saved time went there.
- With the probes, the new build was 3% to 9% faster. Without
  them it was 1% faster. The cause of the difference is not
  known. Trust the runs without probes.
- This corrects the reading in
  [`20261229-insert64-pk.md`](20261229-insert64-pk.md): the
  row's write is not by itself the gap to PostgreSQL.

## Not measured

- A transaction that writes many rows, or a bulk load. These can
  lose more, as one thread inserts for the whole group.
