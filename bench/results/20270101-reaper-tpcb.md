# The row reaper under tpcb-like, 2027-01-01

- **Question:** does the row reaper help `tpcb-like`?
- **Code:** release build of `8929618f`. A temporary switch,
  not committed, stopped readers from queuing row hints.
- **Machine:** a GCP VM, 4 Neoverse-V2 processors.
- **Method:** `pgbench` scale 100, prepared, 4 threads, 4 GB of
  `shared_buffers`. Each run starts from a copy of one base,
  warms 15 s, and runs 60 s. The two builds take turns, the
  current one first. Three rounds, then one run of 300 s.

## Medians

| clients | s | reaper | tps | p50 ms | p99 ms | KB/txn | CPU us/txn |
|--:|--:|---|--:|--:|--:|--:|--:|
| 16 | 60 | on | 7,736 | 1.98 | 4.24 | 1.91 | 292 |
| 16 | 60 | off | 7,849 | 1.96 | 4.02 | 1.96 | 284 |
| 64 | 60 | on | 10,387 | 5.48 | 16.36 | 1.29 | 279 |
| 64 | 60 | off | 10,642 | 5.33 | 16.12 | 1.29 | 272 |
| 64 | 300 | on | 9,625 | 5.72 | 18.36 | 2.24 | 293 |
| 64 | 300 | off | 9,954 | 5.54 | 17.69 | 2.16 | 282 |

- One run with the reaper on, 16 clients, round 3, did 6,607
  tps and 3.46 KB a transaction. The other two did 7,740 and
  1.91.
- The reaper rewrote 0.07 rows a transaction at 64 clients,
  0.13 at 16 and 0.15 in the 300 s run.
- The database after 300 s: 913 MB with the reaper, 930 MB
  without it.
- KB/txn counts all writes to the device.

## All runs

`flushKB` and `compKB` are the sizes of the files that flushes
and compactions wrote, from RocksDB's logs.

```
cur-c16-r1: tps 7743 p50 1.97 p99 4.24 ms | KB/txn 1.91 flushKB/txn 0.073 compKB/txn 0.500 | cpu us/txn 293 | hints/txn 0.167 reaped/txn 0.127 | dir MB 512
noreap-c16-r1: tps 7849 p50 1.96 p99 4.02 ms | KB/txn 1.96 flushKB/txn 0.125 compKB/txn 0.496 | cpu us/txn 284 | hints/txn 0.000 reaped/txn 0.000 | dir MB 531
cur-c64-r1: tps 10427 p50 5.44 p99 16.36 ms | KB/txn 1.29 flushKB/txn 0.098 compKB/txn 0.360 | cpu us/txn 278 | hints/txn 0.127 reaped/txn 0.067 | dir MB 544
noreap-c64-r1: tps 10585 p50 5.37 p99 16.25 ms | KB/txn 1.30 flushKB/txn 0.115 compKB/txn 0.357 | cpu us/txn 274 | hints/txn 0.000 reaped/txn 0.000 | dir MB 551
cur-c16-r2: tps 7736 p50 1.98 p99 4.21 ms | KB/txn 1.91 flushKB/txn 0.074 compKB/txn 0.501 | cpu us/txn 292 | hints/txn 0.167 reaped/txn 0.128 | dir MB 512
noreap-c16-r2: tps 7938 p50 1.94 p99 3.98 ms | KB/txn 1.95 flushKB/txn 0.124 compKB/txn 0.489 | cpu us/txn 282 | hints/txn 0.000 reaped/txn 0.000 | dir MB 533
cur-c64-r2: tps 10387 p50 5.48 p99 16.17 ms | KB/txn 1.29 flushKB/txn 0.098 compKB/txn 0.361 | cpu us/txn 279 | hints/txn 0.128 reaped/txn 0.067 | dir MB 538
noreap-c64-r2: tps 10642 p50 5.32 p99 16.12 ms | KB/txn 1.29 flushKB/txn 0.115 compKB/txn 0.355 | cpu us/txn 270 | hints/txn 0.000 reaped/txn 0.000 | dir MB 553
cur-c16-r3: tps 6607 p50 2.06 p99 5.67 ms | KB/txn 3.46 flushKB/txn 0.083 compKB/txn 0.572 | cpu us/txn 289 | hints/txn 0.177 reaped/txn 0.138 | dir MB 491
noreap-c16-r3: tps 7775 p50 1.97 p99 4.11 ms | KB/txn 2.03 flushKB/txn 0.126 compKB/txn 0.506 | cpu us/txn 287 | hints/txn 0.000 reaped/txn 0.000 | dir MB 529
cur-c64-r3: tps 10267 p50 5.51 p99 16.59 ms | KB/txn 1.30 flushKB/txn 0.093 compKB/txn 0.365 | cpu us/txn 280 | hints/txn 0.128 reaped/txn 0.067 | dir MB 536
noreap-c64-r3: tps 10647 p50 5.33 p99 15.95 ms | KB/txn 1.29 flushKB/txn 0.115 compKB/txn 0.354 | cpu us/txn 272 | hints/txn 0.000 reaped/txn 0.000 | dir MB 552
cur-c64-long: tps 9625 p50 5.72 p99 18.36 ms | KB/txn 2.24 flushKB/txn 0.161 compKB/txn 0.602 | cpu us/txn 293 | hints/txn 0.210 reaped/txn 0.148 | dir MB 913
noreap-c64-long: tps 9954 p50 5.54 p99 17.69 ms | KB/txn 2.16 flushKB/txn 0.189 compKB/txn 0.584 | cpu us/txn 282 | hints/txn 0.000 reaped/txn 0.000 | dir MB 930
```
