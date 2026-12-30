# `allow_concurrent_memtable_write=false` with tpcb-like

[`20261230-tpcb64.md`](20261230-tpcb64.md) found that a
`tpcb-like` transaction spends 2.7 of 7.7 ms in RocksDB `Write`.
This run tests the option that made such a call shorter before
([`20261230-memtable-write.md`](20261230-memtable-write.md)).

- **Code:** release builds of `a2492c15`, old, and of the same
  with `allow_concurrent_memtable_write = false` in
  `db_options()` of `sm/sm1/src/db.cc`. The change was not
  committed.
- **Method:** `pgbench` scale 100, `tpcb-like`, prepared. Each
  run starts from a copy of one base, warms 15 s and runs 45 s.
  3 rounds; old and new take turns. Medians below.

| clients | old tps | new tps | change | old ms | new ms | old CPU us/txn | new CPU us/txn |
|--:|--:|--:|--:|--:|--:|--:|--:|
| 1 | 1,386 | 1,391 | +0% | 0.72 | 0.72 | 270 | 270 |
| 16 | 7,219 | 7,810 | +8% | 2.22 | 2.05 | 309 | 285 |
| 64 | 8,578 | 10,624 | +24% | 7.46 | 6.02 | 309 | 270 |

- At 16 and 64 clients the rounds of a build agree within 1.3%.
- PostgreSQL did 10,227 tps at 64 clients in the run of the
  write workloads, on the same day. It did not run in turn here.

## Time of each statement at 64 clients, ms

| statement | old | new |
|---|--:|--:|
| `BEGIN` | 0.13 | 0.20 |
| update account | 0.93 | 0.63 |
| select account | 0.14 | 0.19 |
| update teller | 1.01 | 0.66 |
| update branch | 1.94 | 1.43 |
| insert history | 0.70 | 0.44 |
| `END` | 2.59 | 2.45 |

## Why the insert test did not show this

That test is one insert and a commit. Its throughput moved by
-2% to +3%. `tpcb-like` makes about 4 writes before its commit,
and holds the branch row's lock over two of them. A likely
reason is that the shorter writes shorten that lock. It was not
measured.

## The other write workloads and a parallel load

Release builds of `5333c1c6`, old and new in turn, the same
change. Medians.

| workload | clients | old tps | new tps | change | CPU a transaction |
|---|--:|--:|--:|--:|--:|
| `simple-update` | 16 | 9,808 | 10,632 | +8% | -4% |
| `simple-update` | 64 | 15,133 | 17,369 | +15% | -9% |
| `update`, 3 indexes | 16 | 14,991 | 14,929 | +0% | -5% |
| `update`, 3 indexes | 64 | 20,706 | 21,437 | +4% | -3% |
| `insert`, 3 indexes | 16 | 14,893 | 15,094 | +1% | -7% |
| `insert`, 3 indexes | 64 | 21,657 | 22,089 | +2% | -4% |

The load fills an empty table with 3 indexes with 4 million
rows, one statement a session. Rows a second, 3 rounds:

| sessions | old | new | change | server CPU |
|--:|--:|--:|--:|--:|
| 16 | 82,135 | 89,089 | +8% | -17% |
| 64 | 84,757 | 96,562 | +14% | -20% |

- The workloads ran `update` and `insert` on `t` of
  `rowstore/`, 10 million rows, for 45 s after 15 s of warm-up.
- A mistake in a rerun script emptied the results file. The
  values were copied from the printed output. `update` and
  `insert` have 2 or 3 rounds of each build for that reason, and
  `simple-update` at 16 clients has 3 and 2.
- No case was slower by more than 0.4%.

## Not measured

- A machine with more processors. More writers could then gain
  from writing the memtable at the same time.
