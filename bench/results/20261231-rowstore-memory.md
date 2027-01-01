# 2026-12-31: the row store's memory over time

- **Question:** does a digres server leak memory, file
  descriptors or threads?
- **Code:** `main` at `17095d46`, `digres-release`.
- **Machine:** aarch64, 4 cores, 15 GB of memory.
- **Scripts:** [`rowstore/memory/`](../rowstore/memory/).
- **Setting:** `pgbench` tables of scale 10, all row store.
  `shared_buffers` is 256 MB, so that the caches fill early.

## Result

- **No leak found.** From the first round of `tpcb-like` to 3.1
  million transactions, the memory in use at rest rises by 2 MB
  in one run and 5 MB in another. It moves by up to 7 MB between
  rounds.
- In 1.78 million connections with `select 1`, the anonymous
  memory does not change by 1 KB after the first minute. The
  same holds for 1.36 million connections with a read.
- Descriptors and threads do not grow.
- **The process still grows under `tpcb-like`.** `malloc` keeps
  free pages: 165 MB of them after 3.1 million transactions. No
  ceiling was seen. With two arenas they are far fewer. With
  four they are not.

## Connect, query, disconnect: 10 minutes each

| Loop | Connections | PSS after 1 minute | PSS at the end |
|---|--:|--:|--:|
| `select 1` | 1,776,410 | 78.6 MB | 78.6 MB |
| read by primary key | 1,364,407 | 222.0 MB | 222.0 MB |

PSS is the resident memory, with each shared page divided among
the processes that map it.

![select 1, memory](20261231-rowstore-memory/select1-memory.svg)

![read, memory](20261231-rowstore-memory/read-pk-memory.svg)

![read, counts](20261231-rowstore-memory/read-pk-counts.svg)

The descriptors fall once, a minute after the start, and then
move between 39 and 44 as connections come and go.

## `tpcb-like`, 8 clients

![10 minutes, memory](20261231-rowstore-memory/tpcb-memory.svg)

![10 minutes, counts](20261231-rowstore-memory/tpcb-counts.svg)

The curve did not level off in 10 minutes, so a second run took
40 minutes.

![40 minutes, memory](20261231-rowstore-memory/tpcb40-memory.svg)

| Run | Transactions | Start | Middle | End |
|---|--:|--:|--:|--:|
| 10 minutes | 987,095 | 76.5 MB | 491.0 MB | 571.7 MB |
| 40 minutes | 4,268,701 | 74.8 MB | 559.7 MB | 626.4 MB |

These curves cannot tell a leak from other growth: memtables of
up to 64 MB fill and empty, each at its own rate.

## `tpcb-like`, the memory at rest

[`floors.sh`](../rowstore/memory/floors.sh) runs 12 rounds of
180 s. After each it flushes the memtables, makes `malloc` give
back what it can, and asks it how much is in use.

- **In use:** what callers hold, the caches included.
- **Rest:** the other anonymous memory. About 28 MB of it is
  not `malloc`'s arenas. The remainder is free pages it keeps.

| Transactions | In use | PSS | Rest |
|--:|--:|--:|--:|
| 0 | 96.9 MB | 74.5 MB | 37.1 MB |
| 205,038 | 285.7 MB | 265.9 MB | 37.5 MB |
| 940,079 | 289.4 MB | 279.0 MB | 48.1 MB |
| 1,203,174 | 285.3 MB | 340.6 MB | 112.6 MB |
| 1,980,221 | 288.1 MB | 380.7 MB | 149.8 MB |
| 2,501,115 | 290.0 MB | 383.6 MB | 150.8 MB |
| 3,123,369 | 287.4 MB | 422.9 MB | 192.7 MB |

With `MALLOC_ARENA_MAX=2`:

| Transactions | In use | PSS | Rest |
|--:|--:|--:|--:|
| 0 | 96.9 MB | 65.1 MB | 27.3 MB |
| 203,246 | 286.2 MB | 260.4 MB | 31.3 MB |
| 1,047,974 | 284.4 MB | 273.1 MB | 45.7 MB |
| 2,057,300 | 288.7 MB | 289.6 MB | 57.8 MB |
| 2,354,580 | 288.6 MB | 298.0 MB | 66.4 MB |
| 3,124,225 | 291.0 MB | 289.6 MB | 55.6 MB |

- An earlier run with the default arenas and 8 clients ended at
  3.34 million transactions with 288 MB in use, and a PSS of
  405 MB. One of its rounds had 329 MB in use, and the next
  288 MB again.
- After each round, the open descriptors are the `.sst` files on
  disk plus 16. The threads are 18. The same holds below.

## 64 clients: the default, two and four arenas

`CLIENTS=64 SCALE=100 ROUNDS=6 SECS=60`, one run of each setting.

| Arenas | Transactions | In use | PSS | Rest |
|---|--:|--:|--:|--:|
| default | 302,087 | 300 MB | 290 MB | 47 MB |
| default | 946,014 | 301 MB | 295 MB | 51 MB |
| default | 1,220,317 | 300 MB | 328 MB | 85 MB |
| default | 1,863,681 | 303 MB | 369 MB | 123 MB |
| 2 | 300,111 | 301 MB | 283 MB | 22 MB |
| 2 | 839,617 | 304 MB | 290 MB | 26 MB |
| 2 | 1,088,416 | 299 MB | 291 MB | 32 MB |
| 2 | 1,733,105 | 308 MB | 306 MB | 38 MB |
| 4 | 295,076 | 305 MB | 289 MB | 32 MB |
| 4 | 1,016,302 | 322 MB | 308 MB | 33 MB |
| 4 | 1,264,218 | 304 MB | 325 MB | 69 MB |
| 4 | 1,864,166 | 301 MB | 360 MB | 107 MB |

- The memory in use does not grow with 64 clients either.
- Four arenas grow almost as the default does. Two do not.
- The rest steps up after about a million transactions, in the
  round in which a compaction cuts the number of `.sst` files,
  from 60 to 34 with the default. The next section has the
  cause.

## The cause: glibc raises its own limits

`CLIENTS=64 SCALE=100`, 7 rounds of 90 s, one run of each
setting. A temporary probe also read `malloc_info()`. "Tops" is
the free memory at the top of the arenas, which `malloc_trim()`
does not give back.

| Trim from | Own mapping from | Transactions | PSS | Tops, first | Tops, last |
|---|---|--:|--:|--:|--:|
| default | default | 1,786,063 | 353 MB | 7 MB | 63 MB |
| 128 KB | 128 KB | 1,706,798 | 292 MB | 7 MB | 8 MB |
| 4 MB | 1 MB | 1,829,027 | 294 MB | 9 MB | 13 MB |
| 4 MB | 32 MB | 1,864,506 | 306 MB | 6 MB | 14 MB |

"First" is after the first round. The memory in use at the end is
302 to 306 MB in all four.

1. sm's sweep of `CF:txn` starts after each million transactions,
   and makes RocksDB compact the row store's column families.
2. The compaction frees large blocks that had their own mappings.
3. At such a free, glibc raises the two limits of the table, the
   trim limit to at most 64 MB.
4. The arenas then keep more free memory at their tops.

A limit that is set by hand turns the raise off.

## Limits

- A leak below about 2 bytes a transaction would not show.
- The runs cover three statements. They do not cover DDL, errors,
  cancels, prepared statements or the column store.
  [`leak/`](../leak/) counts what a statement allocates.
- Each setting ran once at each number of clients.
- The speed with fewer arenas is not measured. Threads that
  share an arena wait for its lock.

## Next

- Nothing. Issue 1.85 is closed as won't fix. It names the
  settings for a server that must stay small.
