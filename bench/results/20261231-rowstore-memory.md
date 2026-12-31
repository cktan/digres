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
  ceiling was seen. With two arenas they are far fewer.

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

| Run | tps | Start | Middle | End |
|---|--:|--:|--:|--:|
| 10 minutes | 1,645 | 76.5 MB | 491.0 MB | 571.7 MB |
| 40 minutes | 1,779 | 74.8 MB | 559.7 MB | 626.4 MB |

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

With `MALLOC_ARENA_MAX=2`, at the same speed:

| Transactions | In use | PSS | Rest |
|--:|--:|--:|--:|
| 0 | 96.9 MB | 65.1 MB | 27.3 MB |
| 203,246 | 286.2 MB | 260.4 MB | 31.3 MB |
| 1,047,974 | 284.4 MB | 273.1 MB | 45.7 MB |
| 2,057,300 | 288.7 MB | 289.6 MB | 57.8 MB |
| 2,354,580 | 288.6 MB | 298.0 MB | 66.4 MB |
| 3,124,225 | 291.0 MB | 289.6 MB | 55.6 MB |

- An earlier run with the default arenas ended at 3.34 million
  transactions with 288 MB in use, and a PSS of 405 MB. One of
  its rounds had 329 MB in use, and the next 288 MB again.
- The open descriptors are always the `.sst` files on disk plus
  16. The threads are always 18.

## Limits

- A leak below about 2 bytes a transaction would not show.
- The runs cover three statements. They do not cover DDL, errors,
  cancels, prepared statements or the column store.
  [`leak/`](../leak/) counts what a statement allocates.
- Two arenas ran with 8 clients on 4 cores only. More threads
  wait more for an arena's lock.

## Next

- Issue 1.85: choose a limit for the arenas, after a run with 64
  clients.
