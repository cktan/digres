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

## Not measured

- `simple-update`, `update` and inserts with indexes.
- A load by many sessions at once. With the option off, one
  thread writes the memtable for a whole write group, so a
  large parallel load can be slower.
