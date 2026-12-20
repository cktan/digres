# CONTEXT: is RocksDB too slow, and the LSM index gap

Written 2026-12-19 on `main` at `93f8c785`, to continue a Claude
session on another machine. The session only read code and
documents, and searched the web. It changed no code, built
nothing and ran no benchmark.

## 1. What the user asked and said

1. "It appears RocksDB is too slow for our use. Is there another
   public domain KV store that is faster?"
2. q4, the full table scan, is not important: OLTP engines
   rarely do one.
3. The user is concerned about the LSM index on q1, q2 and q3.

## 2. Where it stands

- **Nothing is decided.** The user has not approved a change of
  default index, a benchmark run or a change of store.
- **The open question to the user** was: re-measure load, insert
  and hot-range update for both index kinds first, on new servers
  with data under `bench/build/`, and leave the default as it is
  until the user sees the numbers? The user has not answered.

## 3. Findings

### 3.1 The gap

Latency over PostgreSQL 18.6, one client, 10,000 cached rows,
x86-64
([results](bench/results-gcp/20261215-1305.md)):

| Query | LSM index | btree index |
| --- | --: | --: |
| q0: a row by primary key (no secondary index) | 1.00 | 1.00 |
| q1: about 10 entries, index-only | 1.44 | 1.11 |
| q2: 183 entries, index-only | 3.62 | 1.38 |
| q3: about 10 rows by a secondary index | 2.33 | 2.00 |
| q4: full scan (out of scope) | 3.31 | 3.31 |

These queries do not cover writes, many clients, or data larger
than the cache.

### 3.2 Why an LSM index is slow

Instructions, from [`sm/BTREEINDEX.md`](sm/BTREEINDEX.md) §1 and
[`sm/LSMINDEX.md`](sm/LSMINDEX.md) §8. These are earlier
measurements, not of this session. The btree column is an
estimate in those documents.

| | LSM | btree | PostgreSQL |
| --- | --: | --: | --: |
| an entry of a range | 2,820 | about 200 | 695 |
| a probe, non-unique key | about 30k | about 3k | not listed |

- RocksDB's `Next` alone is 1,110 an entry. So one RocksDB key an
  entry cannot reach PostgreSQL. The gap is structural, and
  another LSM store would have it too.
- A probe is about 10k to make and destroy an iterator, 12k to
  `Seek`, and 8k in sm2 and sm3.
- The LSM fixes left in [`sm/NEXT.md`](sm/NEXT.md) §1 are too
  small. Decoding an entry's value once saves about 540 an entry.
  Reusing one cursor across probes saves about 10k a probe, but
  q1 to q3 make one probe each, so it does not help them.

### 3.3 q3's row reads

- A btree index fixes q3's probe, not its row reads by key in
  RocksDB (`MultiGet`).
- With RocksDB at zero cost, q3 would still be about 1.24 times
  PostgreSQL's instructions ([`PERF.md`](PERF.md), "What parity
  requires").
- The known route to parity is a table's rows in sm's own pages,
  with RocksDB below for the WAL and page storage. The user
  dropped it on 2026-11-09, as a redesign of the row store.

### 3.4 Other stores

From a brief web search and general knowledge. No store was
benchmarked, and none is strictly public domain.

| Store | Licence | Problem |
| --- | --- | --- |
| LMDB | OpenLDAP | one write transaction at a time, but sm1 writes each version eagerly; keys of 511 bytes by default |
| libmdbx | sources conflict: OpenLDAP or Apache 2.0 | one writer, no WAL |
| WiredTiger | GPLv2/v3 or commercial | the best technical fit, but digres is MIT |
| LeanStore | MIT | a research system; no evidence found of production use |

A swap must also replace what sm1 takes from RocksDB: the GC
compaction filter, column families, `DeleteRange`, SST ingest,
snapshots and the WAL.

### 3.5 What btree as the default would cost

Earlier measurements, [`sm/BTREEINDEX.md`](sm/BTREEINDEX.md)
§10.2 and §10.4:

| | btree | LSM |
| --- | --: | --: |
| a write that moves a key, 16 clients, tps | 15,184 | 9,835 |
| updates on a 200-row hot range, 4 clients, tps | 904 | 1,389 |
| load of 1,000,000 rows, seconds | 66 | 12 |
| longest unique key | about 1.3 KB | 4,096 bytes |

- The load ratio differs by setup, from 1.13 to 5.6 times. The
  5.6 is not explained. It may predate the bottom-up tree build
  (§6.7 there); this was not checked.
- The old bench's Q11 (22,889 tps against 11,108) is 90% reads.
  Do not cite it as a write result.
- Primary keys stay RocksDB keys, so q0 does not change.

## 4. Recommendation given

1. **Re-measure** load, insert and hot-range update, for both
   kinds, on a current release build.
2. **Make btree the default** secondary index if those numbers
   hold up. Keep `USING lsm` for tables with heavy loads.
3. **Decide on q3's row reads separately** (§3.3).

Also suggested: a pgbench OLTP mix (TPC-B-like and
simple-update) at 1, 8 and 32 clients, and a trial of
`HyperClockCache` in place of `NewLRUCache`
(`sm/sm1/src/env.cc:357`). It is expected to help with many
clients, and is not tested.

## 5. Not yet told to the user

- [`PERF.md`](PERF.md) says a `Get` looks the index block up in
  the block cache. sm1 does not set
  `cache_index_and_filter_blocks`, whose default is false, so
  the table reader probably holds the index block instead.
  Confirm this before correcting the document.

## 6. Where to look in the code

- `dg/src/backend/access/sm/smstore.c`: `open_probe()` opens an
  index probe; `tree_kind()` reads the index kind from the access
  method's name.
- `dg/src/include/access/smstore.h:105`: the name `lsm`. Where
  the default is applied was not traced.
- `sm/sm1/src/access.cc`: `access_scan()` and `scan_next()`, the
  LSM index's cursor.
- `sm/sm2/src/rel/index.cc`: `idx_scannxt()` and `entry_row()`.
- `sm/sm1/src/db.cc`: `store_cf_options()`, RocksDB's settings
  for a store.

## 7. Notes for the new machine

- `psql`, `pgbench` and PostgreSQL 18.6 come from `ext/`, as
  [`BUILDING.md`](BUILDING.md) says. The release build is
  `make -C dg release -j4`.
- The first machine's shell exports `DEBUG=1`, which makes a
  plain `make` build `-O1`. If the new one does too, use
  `env -u DEBUG` for a benchmark build.
- [`bench/run.sh`](bench/run.sh) times q0 to q4. It needs both
  servers running, with `DG_PORT` and `PG_PORT` set. It drops and
  loads the database `bench` again.
- On the first machine (aarch64, WSL2, 12 CPUs) `perf stat` had
  no package for the kernel. `valgrind` was installed.
- Uncommitted there when this was written, and not part of this
  work: `REPORT.md`, `fx/FX_PLAN.md`, `fx/DUCKDB_PLAN.md` and
  `t`. Leave them alone.
