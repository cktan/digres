# Row store writes, 2026-12-30: with the zeroed logs

The write workloads of [`rowstore/`](../rowstore/README.md). The
method, the machine and the data are those of
[`20261230-rowstore.md`](20261230-rowstore.md). digres is the
release build of `5849b275`, and PostgreSQL is 18.6.

Each figure is the median of 3 rounds of 60 s. All 126 runs
ended with no failed transaction. The rounds of each case agree
within 5.5%.

| group | workload | clients | dg tps | pg tps | dg/pg | dg p50/p99 ms | pg p50/p99 ms | dg KB/txn | pg KB/txn |
| --- | --- | --: | --: | --: | --: | --: | --: | --: | --: |
| pk | insert | 1 | 1891 | 1662 | 1.14 | 0.44 / 1.72 | 0.53 / 1.72 | 5.2 | 9.4 |
| pk | insert | 16 | 14447 | 8976 | 1.61 | 0.98 / 2.33 | 1.94 / 3.06 | 1.3 | 2.4 |
| pk | insert | 64 | 23813 | 18895 | 1.26 | 2.26 / 4.24 | 3.28 / 4.83 | 2.1 | 1.4 |
| pk | update | 1 | 1811 | 672 | 2.69 | 0.46 / 1.76 | 1.54 / 2.49 | 5.4 | 37.0 |
| pk | update | 16 | 14885 | 4710 | 3.16 | 0.99 / 1.95 | 3.38 / 5.02 | 2.0 | 7.7 |
| pk | update | 64 | 18653 | 18789 | 0.99 | 2.60 / 5.65 | 3.37 / 5.43 | 3.8 | 1.8 |
| idx3 | insert | 1 | 1766 | 873 | 2.02 | 0.46 / 1.81 | 1.35 / 2.36 | 5.6 | 24.8 |
| idx3 | insert | 16 | 14773 | 6997 | 2.11 | 1.00 / 2.00 | 2.16 / 3.79 | 1.8 | 3.3 |
| idx3 | insert | 64 | 19957 | 17637 | 1.13 | 2.65 / 4.89 | 3.50 / 5.19 | 2.9 | 1.7 |
| idx3 | update | 1 | 1793 | 635 | 2.82 | 0.46 / 1.77 | 1.62 / 2.68 | 5.4 | 43.3 |
| idx3 | update | 16 | 14432 | 4514 | 3.20 | 1.00 / 2.13 | 3.49 / 5.39 | 2.0 | 8.4 |
| idx3 | update | 64 | 19881 | 12009 | 1.66 | 2.57 / 5.58 | 4.41 / 9.64 | 3.2 | 7.9 |
| idx3 | update-key | 1 | 1531 | 595 | 2.57 | 0.52 / 1.93 | 1.64 / 2.69 | 7.1 | 48.3 |
| idx3 | update-key | 16 | 9467 | 4422 | 2.14 | 1.63 / 3.10 | 3.55 / 5.43 | 2.3 | 8.7 |
| idx3 | update-key | 64 | 14864 | 9913 | 1.50 | 3.86 / 8.86 | 4.81 / 24.12 | 2.1 | 12.5 |
| pgbench | tpcb-like | 1 | 1400 | 618 | 2.27 | 0.68 / 1.23 | 1.66 / 2.77 | 5.4 | 35.7 |
| pgbench | tpcb-like | 16 | 6905 | 4393 | 1.57 | 2.21 / 4.78 | 3.41 / 7.71 | 1.9 | 7.5 |
| pgbench | tpcb-like | 64 | 8521 | 10227 | 0.83 | 6.69 / 19.30 | 5.48 / 16.80 | 1.4 | 3.1 |
| pgbench | simple-update | 1 | 1496 | 651 | 2.30 | 0.57 / 1.90 | 1.59 / 2.60 | 5.4 | 35.2 |
| pgbench | simple-update | 16 | 9767 | 5014 | 1.95 | 1.57 / 3.09 | 3.23 / 4.83 | 1.4 | 6.6 |
| pgbench | simple-update | 64 | 14406 | 14265 | 1.01 | 4.27 / 7.48 | 4.35 / 7.02 | 1.3 | 2.0 |

## Against the run on `60ec0aea`, the same day

- At 16 clients, digres does 32% to 62% more transactions.
- At 64 clients, it does 14% to 44% more.
- At 1 client, it does the same, but for `tpcb-like` (14% more).
- PostgreSQL moved by 3% or less in every case.
- The likely cause is that sm zeroes the next log while commits
  sync often (`b0445ab7`,
  [`20261230-log-zeros.md`](20261230-log-zeros.md)). Other
  commits are between the two builds, and none was tested alone.

## Where digres stands on writes

- Behind PostgreSQL in two cases at 64 clients: `tpcb-like`
  (0.83, was 0.70) and `update` on the primary key alone (0.99).
- Ahead or even in the other 19 cases.

## Limits of this run

- The limits of the run on `60ec0aea` hold.
- The read workloads did not run.
- The server log of digres has 36 errors, all `pgbench` asking
  for `pg_catalog.pg_partitioned_table`.
