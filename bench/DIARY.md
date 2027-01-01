# Benchmark diary

One entry for each benchmark run, the newest first. An entry
says what ran, what came out, and what to do next. The full
figures are in the results file that the entry links.

## 2027-01-01: SERIALIZABLE reads of one range, again and again

- **Code:** `main` at `e4166dc8`, with and without the fix of
  issue 2.41. A program on sm1's API, and a nested loop in SQL.
- **Machine:** GCP, Neoverse-V2, 4 CPUs.
- **Figures:** [`ISSUE.md`](../ISSUE.md) 2.41.

### What we learned

- 50,000 reads of one range made each concurrent write take 0.2
  ms. With the fix it takes 0.1 µs.
- An insert of 2,000 rows beside such a reader went from 1,040 ms
  to 21 ms.
- A reader of 50,000 distinct ranges is 5% slower.
- An ordered tree of the ranges doubled the time of a distinct
  read. A flat hash table, capped to fit the cache, added 30 ns.

### Next

- A write beside 50,000 distinct ranges still takes 0.2 ms. An
  ordered list of each store's ranges would make it fast.

## 2027-01-01: a covering index for a secondary range

- **Code:** `main` at `196a9418`.
- **Figures:**
  [`results/20270101-covering-index.md`](results/20270101-covering-index.md).

### What we learned

- `INCLUDE (n, filler)` on `k1` made `read-range` 3.2 to 3.4
  times as fast, with no row fetch.
- A mix with 40% range reads rose 46% to 97%.
- `update` of `n`, an included column, lost 20% to 31%.
- The index grew from 312 MB to 1,282 MB.

### Next

- Decide on a space and update budget for coverage. It needs no
  engine change.

## 2027-01-01: the row reaper under tpcb-like

- **Code:** `main` at `8929618f`, with and without row hints.
- **Figures:**
  [`results/20270101-reaper-tpcb.md`](results/20270101-reaper-tpcb.md).

### What we learned

- The reaper does not help `tpcb-like`. Without its hints, tps
  rose 2.5% at 64 clients and CPU a transaction fell 2.5%.
- Device bytes a transaction did not change.
- Over 5 minutes the database did not grow faster without it.

### Next

- Decide whether the reads inside an `UPDATE` should queue a
  row hint. Measure a read workload first.

## 2026-12-31: row store, the full suite

- **Code:** `main` at `aa62cf48`.
- **Run:** `bench/rowstore/run.sh`, all 216 runs, no failed
  transaction.
- **Figures:**
  [`results/20261231-rowstore.md`](results/20261231-rowstore.md).

### What we learned

- digres is ahead or even on all 21 write cases. `tpcb-like` at
  64 clients went from 0.83 of PostgreSQL to 0.99.
- Reads did not move. `read-range` (0.45 to 0.66) and `read-sk`
  at 1 client (0.60) are the largest gaps.
- The p99 of `update` at 64 clients rose from about 5.6 to
  8 ms.

### Next

- Find why the p99 of `update` at 64 clients rose.

## 2026-12-31: the row store's memory over time

- **Code:** `main` at `17095d46`.
- **Figures:**
  [`results/20261231-rowstore-memory.md`](results/20261231-rowstore-memory.md).

### What we learned

- No leak was found: not in 1.8 million connections, and not in
  3.1 million `tpcb-like` transactions. Descriptors and threads
  do not grow.
- Under `tpcb-like` the process still grows, because `malloc`
  keeps free pages in its arenas. After 3.1 million transactions
  the PSS at rest is 423 MB, of which 287 MB is in use.
- With `MALLOC_ARENA_MAX=2` it is 290 MB.
- With 64 clients the picture is the same. Four arenas hardly
  help: 360 MB, where the default has 369 MB.
- The cause is glibc. When a compaction frees large blocks, glibc
  raises the free memory that each arena may keep.

### Next

- Nothing. Issue 1.85 is closed as won't fix: the memory is used
  again, and two settings of the environment keep it down.

## 2026-12-30: CREATE TABLE as tables accumulate

- **Code:** `main` at `827568de`, `sm/rel` alone.
- **Figures:**
  [`results/20261230-create-table.md`](results/20261230-create-table.md).

### What we learned

- A batch of 10 creates takes 66 ms in an empty database and
  995 ms at 500 tables. The growth is linear in the number of
  tables. All 500 take 26.6 s.
- The commit stays near 1.6 ms. The cost is in the creates.
- `sm` alone costs as much as `digres` did (28 s for 500 in
  autocommit), so this is issue 1.81's cost in `sm`.

### Next

- Time the creates with RocksDB's `OPTIONS` file not verified,
  and not written.

## 2026-12-30: RocksDB's MultiGet on scattered rows

- **Code:** `main` at `75ddd768`, one setting changed at a time.
- **Figures:**
  [`results/20261230-multiget.md`](results/20261230-multiget.md).

### What we learned

- No setting of RocksDB closes the gap of a range by a secondary
  index. The best of them all give 11% at 1 client.
- A restart point every 4 entries of an index block gives 3 to
  6%, and is in.
- `MultiGet` is 65% of the query. sm and digres's scan are 7%.

### Next

- Nothing. Issue 2.23 is closed as won't fix: a patch of RocksDB,
  for about 10%, is not worth its upkeep.

## 2026-12-30: tpcb-like without concurrent memtable writes

- **Code:** `main` at `a2492c15`, old and new in turn.
- **Figures:**
  [`results/20261230-tpcb-memtable.md`](results/20261230-tpcb-memtable.md).

### What we learned

- `allow_concurrent_memtable_write=false` raised `tpcb-like` 8%
  at 16 clients and 24% at 64. At 1 client it did nothing.
- CPU a transaction fell 8% and 13%.
- The rejection in `sm/DBMGR.md` §16 rests on one-row inserts
  alone.

### Next

- Run it on the other write workloads and a parallel load, then
  decide. Done the same day: none was slower. `simple-update`
  rose 8% to 15%, and a parallel load 8% to 14%. See the same
  results file.

## 2026-12-30: profile of tpcb-like at 64 clients

- **Code:** `main` at `4f2b5142`.
- **Figures:** [`results/20261230-tpcb64.md`](results/20261230-tpcb64.md).

### What we learned

- Each statement that writes takes digres 0.4 to 0.7 ms more
  than PostgreSQL. The commit is faster on digres.
- A RocksDB `Write` takes 0.68 ms, and a transaction makes
  about 4 of them.
- The hot branch row is not the cause.

### Next

- Try `allow_concurrent_memtable_write=false` with `tpcb-like`.

## 2026-12-30: row store writes with the zeroed logs

- **Code:** `main` at `5849b275`.
- **Run:** `bench/rowstore/run.sh`, the write workloads, 126
  runs, no failed transaction.
- **Figures:**
  [`results/20261230-rowstore-writes.md`](results/20261230-rowstore-writes.md).

### What we learned

- digres rose 32% to 62% at 16 clients and 14% to 44% at 64
  since the run on `60ec0aea`. PostgreSQL did not move.
- It trails in two cases at 64 clients: `tpcb-like` (0.83) and
  `update` on the primary key alone (0.99).

### Next

- Profile `tpcb-like` at 64 clients.

## 2026-12-30: logs zeroed ahead for commits

- **Code:** `main` at `97e9fdd2`, old, and with the change.
- **Figures:** [`results/20261230-log-zeros.md`](results/20261230-log-zeros.md).

### What we learned

- The unwritten blocks of a reserved log were the cost of a large
  commit batch. One-row inserts at 64 clients went from 14,166 to
  24,177 tps, and tpcb-like from 4,202 to 6,681.
- A load is unchanged: it syncs seldom, and gets no zeros.
- 64 MB of zeros in one sync held up commits for 237 ms. In steps
  of 1 MB it does not.

### Next

- Run `rowstore/` on 10 million rows.
- The first log after an open is still a slow one.

## 2026-12-30: row store baseline

- **Code:** `main` at `60ec0aea`.
- **Run:** `bench/rowstore/run.sh`, all 216 runs, no failed
  transaction.
- **Figures:**
  [`results/20261230-rowstore.md`](results/20261230-rowstore.md).

### What we learned

- digres leads on writes at 1 client, and on reads by primary
  key at 64 clients.
- It trails most on `read-range` (0.43 to 0.66 of PostgreSQL),
  `read-sk` at 1 client (0.59) and `tpcb-like` at 64 (0.70).
- Inserts with 3 indexes rose 17% to 46% since 2026-12-28.

### Next

- Run it again on the code with the zeroed logs (`b0445ab7`),
  which this run does not have. Then look at `tpcb-like` at 64.

## 2026-12-30: profile of the 100-row range read

- **Code:** `main` at `3859e984`.
- **Figures:** [`results/20261230-range.md`](results/20261230-range.md).

### What we learned

- The bitmap scan is not the cause: PostgreSQL without it is
  faster still.
- A row costs digres 2.4 µs and PostgreSQL 0.9 µs.
- 54% of a query's CPU is RocksDB `MultiGet`, all in the cache.

### Next

- Time `MultiGet` alone, with other table settings.

## 2026-12-30: `allow_concurrent_memtable_write=false`

- **Code:** `main` at `ad431b21`, old and new in turn.
- **Figures:** [`results/20261230-memtable-write.md`](results/20261230-memtable-write.md).

### What we learned

- The row write fell from 0.66 to 0.26 ms. Throughput did not
  follow: -2% at 16 clients, +1% to +3% at 64.
- Server CPU fell about 7% at 16 and 64 clients.
- Not adopted.

## 2026-12-30: waits and work in the row's RocksDB write

- **Code:** `main` at `433d83bb`, the `pk` insert, 64 clients.
- **Figures:** [`results/20261230-rowwrite.md`](results/20261230-rowwrite.md).

### What we learned

- 0.62 of 0.66 ms is waiting for other threads of RocksDB's
  write group. The work is 0.03 ms.

### Next

- Try `allow_concurrent_memtable_write=false`.

## 2026-12-29: profile of the primary-key-only insert

- **Code:** `main` at `433d83bb`, the `pk` insert, 64 clients.
- **Figures:** [`results/20261229-insert64-pk.md`](results/20261229-insert64-pk.md).

### What we learned

- digres 17,604 tps, PostgreSQL 18,847: 0.93, not 0.87.
- The commit is not slower. The row's RocksDB write before it
  takes 0.46 ms, and is the gap.
- Server CPU for a transaction is near: 84 and 80 µs.

### Next

- Split the 0.46 ms into waits and work.

## 2026-12-29: index entries in the row's write

- **Code:** `wip-insert-batch` against `e9fa929e`, the `idx3`
  insert, old and new in turn, 3 rounds.
- **Figures:** [`results/20261229-insert-batch.md`](results/20261229-insert-batch.md).

### What we learned

- +14% at 1 client, +43% at 16, +37% at 64.
- An insert makes 1 RocksDB write before its commit, not 4.

### Next

- The same for an update of an indexed column, if it matters.

## 2026-12-29: profile of the insert at 64 clients

- **Code:** `e9fa929e`, release build, the `idx3` insert of the
  row store suite.
- **Figures:** [`results/20261229-insert64.md`](results/20261229-insert64.md).

### What we learned

- digres 12,037 tps, PostgreSQL 17,721. digres uses twice the
  CPU a transaction.
- The commit is faster than PostgreSQL's: 2.7 ms against 3.1.
- A row takes 4 RocksDB writes of 0.56 ms each, before the
  commit.

### Next

- Try one RocksDB write for a row and its index entries.

## 2026-12-28: the first run of the row store suite

- **Code:** `2976420f`, release builds, against PostgreSQL 18.6.
  10 million rows, 1, 16 and 64 clients, median of 3 runs of
  60 s.
- **Figures:** [`results/20261228-rowstore.md`](results/20261228-rowstore.md).

### What we learned

- digres leads all writes at 1 client: 1.15 to 2.82 times.
- digres trails on insert at 64 clients: 0.87 with the primary
  key, and 0.70 with 3 more indexes.
- With 3 indexes, PostgreSQL loses 47% of its insert rate at 1
  client, and 5% at 64. digres loses 18% and 24%.
- digres trails on all reads at 1 client: 0.44 to 0.83 times.
  The 100-row range is the worst.
- After a load and `CHECKPOINT`, digres keeps gigabytes of
  RocksDB log until a restart. The `pk` base went from 2.9 GB
  to 1.4 GB ([`ISSUE.md`](../ISSUE.md) §2.21).

### Next

- Profile the insert at 64 clients, and the 100-row range.

## 2026-12-28: no scan for a write by a unique key

- **Code:** `wip-sm-seqscan-cost` against `main`, release
  builds, same machine, scale 100, `pgbench` with its
  `VACUUM`. Median tps of 3 runs of 30 s.
- Three rules for when not to scan:

| rule | 1 | 16 | 64 | dg suite |
|--|--|--|--|--|
| any lookup by key | +20% | +24% | +46% | `join` fails |
| parameters only | +12% | +15% | +32% | passes |
| `UPDATE` and `DELETE` | +23% | +24% | +45% | passes |

### What we learned

- With parameters only, PostgreSQL made a new plan at every
  run, as the kept one looked dear.
- The last rule is the one kept:
  [`ISSUE.md`](../ISSUE.md) §2.17.

## 2026-12-28: a sequential scan after VACUUM

- **Code:** `f9c81d32`, same machine, scale 100, tpcb-like,
  `-M prepared`.
- **Method:** one 120 s run sampled every 5 s, then 20 s runs
  on the same instance.
- In the 120 s run, tps fell from 5056 to 4485. CPU was 80%
  busy, the disk wrote about 9 MB/s, and RocksDB's background
  threads used almost no CPU.
- After `VACUUM pgbench_branches`, the plan of its `UPDATE`
  changes from the primary key to a sequential scan.
  `pgbench` does that vacuum at the start of a run without
  `-n`.

Median tps of 3 runs of 20 s, each with `pgbench`'s vacuum:

| clients | default | `enable_seqscan=off` |
|--|--|--|
| 1 | 989 | 1212 |
| 16 | 4001 | 4941 |
| 64 | 4949 | 7067 |

### What we learned

- The sequential scan makes tpcb-like about 20% to 30% slower.
- The likely cause of the cost, not measured, is that the
  scan reads old row versions.
- Compare runs only with the same `-n` setting.

### Next

- Find why the estimate of the table falls after `VACUUM`.

## 2026-12-27: full tpcb-like baseline after `fallocate`

- **Code:** `6179d2df`, same machine and script as the baseline
  of 2026-12-26.
- **Full figures:**
  [`results/20261227-2157.md`](results/20261227-2157.md).

| Scale | Clients | dg 12-26 | dg now | change | dg/pg 12-26 | dg/pg now |
| --: | --: | --: | --: | --: | --: | --: |
| 10 | 1 | 556 | 967 | +74% | 0.38 | 0.69 |
| 10 | 4 | 1,226 | 1,895 | +55% | 0.40 | 0.63 |
| 10 | 16 | 2,233 | 2,957 | +32% | 0.37 | 0.50 |
| 10 | 64 | 2,415 | 2,697 | +12% | 0.34 | 0.40 |
| 100 | 1 | 567 | 979 | +73% | 0.40 | 0.70 |
| 100 | 4 | 1,430 | 2,171 | +52% | 0.40 | 0.62 |
| 100 | 16 | 3,275 | 3,865 | +18% | 0.34 | 0.41 |
| 100 | 64 | 4,797 | 4,559 | -5% | 0.35 | 0.35 |

### What we learned

- digres is at 35% to 70% of PostgreSQL.
- `fallocate` helps the small client counts. At scale 100 with
  64 clients, digres is 5% slower than on 2026-12-26.
- Earlier 20 s runs gave more: 7195 tps at 64 clients,
  against 4559 here. The entry of 2026-12-28 says why.

## 2026-12-27: the log reserved with fallocate

- **Code:** `wip-wal-fallocate`, against `main`, release builds.
  Same machine, scale 100, 3 rounds of 20 s.

| load | clients | before | after | change |
|--|--|--|--|--|
| tpcb-like | 1 | 626 | 1195 | +91% |
| tpcb-like | 16 | 4237 | 5000 | +18% |
| tpcb-like | 64 | 7123 | 7195 | +1% |
| one-row insert | 1 | 740 | 2071 | +180% |
| one-row insert | 16 | 5745 | 13363 | +133% |
| one-row insert | 64 | 19790 | 26619 | +35% |

### What we learned

- A one-row insert at 1 client is now above PostgreSQL's 1758
  tps of the earlier run.
- The gain falls as a commit batch grows. Log reuse is the next
  step for that.

## 2026-12-27: the insert in RocksDB alone, with no sm

- **Code:** [`rocksdb-insert.cc`](micro/rocksdb-insert.cc), same
  machine. It puts a row, puts a commit record, and syncs. Its
  log writes match digres's within a few bytes.
- **1 client, syncs on:**

| what runs | tps | us per transaction |
|--|--|--|
| RocksDB alone | 781 | 1280 |
| digres | 715 | 1400 |
| PostgreSQL | 1758 | 569 |

- **Syncs off, CPU us per transaction:**

| writes | zstd | us |
|--|--|--|
| 2 puts | on | 5.5 |
| 2 puts | off | 3.3 |
| 1 batch | on | 3.6 |
| 1 batch | off | 2.3 |

- **Syncs on, `WriteOptions.sync`:** 5,303 tps at 16 threads
  and 15,771 at 64.

### What we learned

- The slow sync is in RocksDB and the kernel, not in sm.
- The puts are cheap: 5.5 us, against 34 us for the whole
  insert in digres. In the server, `Write` takes about 13 us.
  We do not know why it costs more there.
- `FlushWAL(true)` from many threads does not group commits:
  about 780 tps at any thread count. sm's group commit is
  needed.

### The log file, in the same program

Median tps of 3 runs, syncs on, `WriteOptions.sync`.

| log file | 1 thread | 16 | 64 |
|--|--|--|--|
| growing | 798 | 5349 | 16477 |
| `fallocate` | 2467 | 13369 | 32295 |
| reused | 2757 | 14863 | 39686 |

- With reuse, the journal commits drop to 0 a second.

### Next

- The issue is in [`ISSUE.md`](../ISSUE.md) §2.16.

## 2026-12-27: profile of a one-row insert, syncs off

- **Code:** `15219425`, same machine, 1 client. Log options
  set by a temporary patch.
- **Server CPU for each insert, median of 3:**

| build | us | tps |
|--|--|--|
| digres | 33.9 | 25117 |
| digres, log compression off | 28.2 | 31459 |
| digres, `manual_wal_flush` | 34.1 | 25869 |
| digres, both | 29.7 | 31025 |
| PostgreSQL | 16.0 | 46823 |

### What we learned

- The gap is 18 us. The row's write is about 8.5 us of it, and
  the commit about 5.6 us.
- digres makes two RocksDB `Write` calls for each transaction:
  one for the row, one for the commit record.
- zstd on the log is about 4.5 us. `manual_wal_flush` gave no
  gain here.

### Next

- Turn log compression off.
- Put the row and the commit record in one `Write`, for a
  statement that commits itself.

## 2026-12-27: one-row insert

- **Code:** `15219425`, same machine. No index on the table.
- **Run:** pgbench inserts one row into `pgbench_history`, 3
  rounds of 15 s, with syncs on and off.

| syncs | clients | digres tps | PostgreSQL tps | digres |
|--|--|--|--|--|
| on | 1 | 715 | 1758 | 41% |
| on | 16 | 5641 | 14225 | 40% |
| on | 64 | 20628 | 48515 | 43% |
| off | 1 | 25369 | 47508 | 53% |
| off | 16 | 51668 | 102605 | 50% |
| off | 64 | 56391 | 97998 | 58% |

### What we learned

- At 1 client with syncs on, digres takes 830 us more for each
  insert. With syncs off the difference is 18 us. So the sync
  is nearly all of it.
- With syncs off, digres is still at about half.

## 2026-12-26: why the commit sync is slow

- **Code:** `bad85488`, with experiment patches that are not in
  the tree. Same machine, scale 100.
- **Full figures:**
  [`results/20261226-sync.md`](results/20261226-sync.md).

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
  [`results/20261226-1711.md`](results/20261226-1711.md).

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
- **Run:** `bench/micro/pgbench-tpcb.sh`, scales 10 and 100, median
  of 3 runs of 120 s, durable commits on both.
- **Full figures:**
  [`results/20261226-1051.md`](results/20261226-1051.md).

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

## 2027-01-01: the performance gate after issues 1.96 and 1.112

- Command: `bench/gate/perf.sh gate 48505965`, on `b9a0767f`.
- Machine: aarch64, 4 CPUs. Scale 100, 3 rounds of 30 s.
- Passed. The change of each case, against the base, was +0.6%,
  +0.6% and +1.5% for `tpcb` at 1, 16 and 64 clients, -1.9% and
  -0.3% for `insert` at 1 and 16, and +1.6% for `select`. The
  limit is 7%.

## 2027-01-01: the full row store benchmark

- Command: `bench/rowstore/run.sh`, release build of `b9a0767f`.
- Machine: GCP, Neoverse-V2, 4 CPUs. 216 runs, no failed
  transaction.
- No degradation against the run of 2026-12-31: digres moved by
  less than 5% in all cases but `pk` `update` at 64 clients,
  which rose 8%.
- Figures: [`results/20270101-rowstore.md`](results/20270101-rowstore.md).
