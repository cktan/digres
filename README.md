# digres

**Postgres reimagined, with a different process model, a
key-value storage engine and a column store.**

> [!WARNING]
> **digres is not ready for production. Do not keep data in it
> that you cannot afford to lose.** It is a work in progress,
> for development, tests and benchmarks only.
>
> - **It has no backup tool.** `pg_dump` does not run on it, and
>   it has no base backup, no point-in-time recovery and no
>   replication.
> - **One crash ends every session.** All sessions are threads
>   of one process, and the server does not restart by itself.
> - **Much of PostgreSQL is missing**: PL/pgSQL, triggers and
>   partitioning among others.
>   [`dg/UNSUPPORTED.md`](dg/UNSUPPORTED.md) has the list.
> - **Bugs are still found often**, wrong results among them.
>   [`ISSUE.md`](ISSUE.md) has the known ones.

digres runs PostgreSQL 18's planner and executor on sm, its
own storage engine, which keeps its data in RocksDB for now. It
speaks PostgreSQL's wire protocol, so `psql`, `pgbench` and any
PostgreSQL driver connect to it unchanged.

A table is a row store or a column store. A row store table,
the default, is a RocksDB column family. A row's key is its
primary key in an order-preserving encoding, and its value is
the tuple. A column store table keeps its rows column by column,
in immutable files. PostgreSQL has no column store. Simple
aggregates of a column store table run on fx, a columnar
executor. Other queries on it run on PostgreSQL's executor.

[`sm/NEXT.md`](sm/NEXT.md) lists what comes next.

## Performance: digres against PostgreSQL 18

**Up to 3.2 times PostgreSQL's write throughput**, with each
commit synced to disk on both.

Transactions per second with 16 clients, on a table of 10
million rows. The last column is the range over 1, 16 and 64
clients.

| One transaction | digres | PostgreSQL | digres is | 1 to 64 clients |
| --- | --: | --: | --: | --: |
| Update a row, 3 secondary indexes | 14,604 | 4,535 | **3.2x** | 1.6x to 3.2x |
| Update an indexed column | 11,647 | 4,377 | **2.7x** | 1.7x to 2.7x |
| Insert a row, 3 secondary indexes | 14,817 | 6,944 | **2.1x** | 1.2x to 2.1x |
| `pgbench` simple update | 10,921 | 5,213 | **2.1x** | 1.1x to 2.3x |
| `pgbench` TPC-B-like | 7,593 | 4,596 | **1.7x** | 1.0x to 2.2x |
| Insert a row, primary key only | 14,361 | 8,961 | **1.6x** | 1.2x to 1.6x |
| Read a row by primary key | 126,133 | 116,835 | **1.1x** | 0.8x to 1.3x |
| Count 100 keys, index only | 57,864 | 61,731 | 0.9x | 0.7x to 1.0x |
| Read a row by secondary index | 88,138 | 116,106 | 0.8x | 0.6x to 0.9x |
| Read 100 rows by secondary index | 13,251 | 22,388 | 0.6x | 0.4x to 0.7x |

- **Writes: digres is ahead or even in every case.** Latency is
  lower too: with 3 secondary indexes and 16 clients, 99% of
  updates take 2.1 ms or less, against 5.3 ms.
- **Reads by primary key: digres is ahead with 16 and 64
  clients**, and behind with one.
- **Reads by secondary index: PostgreSQL is ahead** in most
  cases. The largest gap is a range of 100 rows.

These figures are of 2027-01-01, on a cloud VM with 4 ARM
processors. The data fits in memory. The [full
report](bench/results/20270101-rowstore.md) has every case, and
the [method](bench/rowstore/README.md) has the settings of both
servers. The column store has no comparison with PostgreSQL yet.

## What is new

digres keeps PostgreSQL's analyzer, planner and executor. Much
of what is above them, and everything under them, is new.

### Above the executor

- **One process, with one thread per session**: no fork per
  connection, and no background processes; background work
  runs in threads. A session's globals are `thread_local`.
- **C++, with exceptions**: the backend compiles as C++20, and
  `ereport(ERROR)` throws an exception, not a `siglongjmp`.
- **The SQL parser is a library of its own**, `sq/`:
  PostgreSQL 18's grammar and scanner, with no dependency on
  the backend.
- **Roles, authentication and authorization are redone** in
  `aa/`, a library on sm. `pg_hba.conf` is removed: a local
  login is by peer or password, a TCP login by SCRAM-SHA-256. A
  privilege check is a lookup in memory.

### Under the executor

- **Tables organized by their primary key**, through sm, a
  storage library of its own.
- **sm does its own MVCC**: visibility, locks and SERIALIZABLE
  isolation ([`sm/MVCC_OVERVIEW.md`](sm/MVCC_OVERVIEW.md)). It
  opens a plain `rocksdb::DB`, not a `TransactionDB`, and
  commits a transaction as one `WriteBatch`. RocksDB is an
  ordered, durable, atomic store.
- **MVCC with no VACUUM to schedule**: a RocksDB compaction
  filter and one worker thread per database remove the row
  versions that no snapshot can see
  ([`sm/GC.md`](sm/GC.md)).
- **A database is one directory**, `base/X`: one RocksDB
  instance holds its rows, its catalog and RocksDB's WAL.
  PostgreSQL's WAL and checkpointer are removed.
- **A column store, for analytics**: PostgreSQL has none.
  `CREATE TABLE ... WITH (storage = columnar)` keeps a table
  column by column ([`sm/COLSTORE.md`](sm/COLSTORE.md)).
  - New rows go to a row store first. A worker thread seals
    them in groups of 10k rows: one compressed, immutable file
    for each column.
  - A scan reads only the columns that the query uses. It skips
    each group of rows that the predicate cannot match, from
    the min, max and filter of each column, kept in RocksDB.
    It can also test bounds on batches of sealed rows and
    skip rows before making their tuples.
  - `UPDATE` and `DELETE` work on sealed rows. A delete marks
    the row dead in its group, and an update also writes the
    new version to the row store. When a fifth of a group is
    dead, the worker writes a new version of the group with
    the live rows alone. A group under half live goes back to
    the row store, to be sealed again with other rows.
  - A value longer than 2,048 bytes goes to the row group's
    annex, up to 1 GiB. The scan tuple has a 64 KiB limit and
    holds a pointer for each annexed value.
  - A column store table has no index and no key. digres
    ignores `PRIMARY KEY`, `UNIQUE`, `EXCLUDE`, foreign keys
    and `CREATE INDEX` on it, with a warning. It refuses
    `SERIALIZABLE` and `TABLESAMPLE` on it.
- **A columnar executor for the column store**, `fx/`: it works
  on batches of column values, not on one tuple at a time
  ([`fx/FX_DESIGN.md`](fx/FX_DESIGN.md)).
  - It runs aggregates of one column store table, and of an
    inner join of two on integer columns, with simple quals
    joined by `AND` and with `GROUP BY`.
    [`fx/FX_DESIGN.md`](fx/FX_DESIGN.md#9-how-dg-calls-fx) §9
    has the exact shapes and types.
  - There is no setting: a query of this shape runs on fx
    unless the planner finds another plan cheaper. `EXPLAIN`
    shows it as `FX colstore aggregate` or `FX colstore join
    aggregate`.
  - Groups past the memory limit spill to temporary files.
  - Any other query on a column store table stays on
    PostgreSQL's executor, which takes one tuple at a time.

## Get started

| To | Read |
| --- | --- |
| go from a fresh checkout to a query | [`QUICKSTART.md`](QUICKSTART.md) |
| install the prerequisites and build | [`BUILDING.md`](BUILDING.md) |
| make a database, start the server and connect | [`RUNNING.md`](RUNNING.md) |
| run the tests | [`TESTING.md`](TESTING.md) |
| run the benchmarks | [`bench/README.md`](bench/README.md) |
| see the benchmark results | [`bench/DIARY.md`](bench/DIARY.md) |
| see how digres differs from PostgreSQL 18 | [`DG-vs-PG.md`](DG-vs-PG.md), [`dg/UNSUPPORTED.md`](dg/UNSUPPORTED.md) |

## How it is built

```
 psql, pgbench, any PostgreSQL client
        │  PostgreSQL's wire protocol
        ▼
 dg/  digres: one process, one thread per session
        parse ──────────────► sq/  the SQL parser
        plan, execute            (PostgreSQL 18's planner and
                                  executor)
        column store
        aggregates ─────────► fx/  the columnar executor
        roles, privileges ──► aa/  on sm
        tables, indexes ────► sm/include/sm.h, from
        │                     dg/src/backend/access/sm/
        ▼
 sm/  the storage stack, each level on the one below
        sm3  schema and index maintenance: catalog, index
             builds, scans, statistics
        sm2  types and tuples: key encoding, tuple format, row
             and index relations
        sm1  MVCC: stores, transactions, isolation, locks, 2PC,
             recovery, garbage collection
        RocksDB  bytes: ordered, durable, crash-atomic
     sm0  errors, helpers and the system services (sm_sys.h)
          that sm and dg both build on; depends on nothing
```

- **digres keeps PostgreSQL's planner and executor** and
  replaces what is under them: a row store table is an sm store
  (one RocksDB column family), a row is an sm2 tuple, and a scan
  is an sm cursor. A planner hook gives fx the column store
  aggregates that it can run. sm owns the catalog; digres makes
  PostgreSQL's catalog tables from it on demand
  ([`dg/SYSCATALOG.md`](dg/SYSCATALOG.md)).
- **Each level owns its notions**: sm1 owns row versions,
  transactions and visibility; sm2 owns columns, types and
  index entries; sm3 owns tables and index definitions.
- **Two kinds of secondary index**: an LSM index, the default,
  keeps each entry as a RocksDB key. A B-tree index is a B-link
  tree whose pages are RocksDB values
  ([`sm/BTREEINDEX.md`](sm/BTREEINDEX.md)).
- **`sm/rel/`** is a Lisp-like scripting language, Janet, that
  drives `sm.h`. It tests the stack without SQL.

The repository holds digres and the libraries it links:

| Where | What it is |
| --- | --- |
| [`sm/`](sm/) | sm, the storage stack: a library of its own, for digres or another SQL database system. An MVCC storage manager on RocksDB, types and tuples over it, and schema and index maintenance over those, with one API, `sm/include/sm.h` |
| [`dg/`](dg/) | digres: a fork of PostgreSQL 18.6 that runs on the stack. It compiles as C++, is one process with one thread per session, and serves PostgreSQL's own `psql`; sm stores its tables |
| [`sq/`](sq/) | the SQL parser: PostgreSQL 18's SQL in, a tree of nodes out, as a library with one API, `sq/include/sq.h`. It is built from nothing outside `sq/` |
| [`aa/`](aa/) | roles, authentication and authorization, a library on sm that digres links |
| [`ty/`](ty/) | the operations of the SQL types, a library of its own that sm and digres call. It is built from nothing outside `ty/` |
| [`fx/`](fx/) | the columnar executor: a scan, a filter, an aggregation and a hash join on batches of `ty/`'s vectors. A library of its own that digres links; it uses sm's level 0 for its spill files |
| [`bench/`](bench/) | digres against PostgreSQL 18, query by query |

## Design documents

Start with [`sm/README.md`](sm/README.md). Before changing code,
read [`sm/CODE.md`](sm/CODE.md) for `sm/`, `aa/` and `ty/`, or
[`dg/CODE.md`](dg/CODE.md) for `dg/`.

Browse the visual guides on
[GitHub Pages](https://cktan.github.io/digres/), starting with
[Column Store](https://cktan.github.io/digres/COLSTORE.html).

| Document | What it holds |
| --- | --- |
| [`sm/README.md`](sm/README.md) | the stack's levels, and each one's design document |
| [`sm/sm1/SM1_DESIGN.md`](sm/sm1/SM1_DESIGN.md), [`sm/sm2/SM2_DESIGN.md`](sm/sm2/SM2_DESIGN.md), [`sm/sm3/SM3_DESIGN.md`](sm/sm3/SM3_DESIGN.md), [`sm/sm0/README.md`](sm/sm0/README.md) | the design of each level |
| [`sm/BTREEINDEX.md`](sm/BTREEINDEX.md), [`sm/COLSTORE.md`](sm/COLSTORE.md) and the other notes in `sm/` | designs of a feature each, built or proposed |
| [`sm/NEXT.md`](sm/NEXT.md) | what is to be built next, in order |
| [`dg/README.md`](dg/README.md), [`dg/DESIGN.md`](dg/DESIGN.md) | what digres runs, and its decisions of record |
| [`sm/PGFORK.md`](sm/PGFORK.md#10-digres-how-the-fork-is-to-be-made) | how the fork of PostgreSQL is made |
| [`aa/AA_DESIGN.md`](aa/AA_DESIGN.md), [`aa/USAGE.md`](aa/USAGE.md) | roles, authentication and authorization |
| [`ty/DESIGN.md`](ty/DESIGN.md) | the operations of the SQL types, and how they get memory |
| [`fx/FX_DESIGN.md`](fx/FX_DESIGN.md), [`fx/FX_PLAN.md`](fx/FX_PLAN.md) | the columnar executor: its design, and its direction |
| [`dg/WORKNOTE.md`](dg/WORKNOTE.md) | every step taken in digres, and why |

## License

The project's original code is under the MIT License: see
[`LICENSE`](LICENSE). Files containing only original code use
`SPDX-License-Identifier: MIT`.

Files derived from PostgreSQL retain its notices. A separate
"Portions Copyright" notice licenses this project's original
additions under MIT. That notice does not relicense upstream
code. Formatting alone does not warrant a new copyright notice.

The main upstream components and their exceptions are below.
Each file's notices identify the terms that apply to it.

| Code | License | Notice |
| --- | --- | --- |
| PostgreSQL-derived code in `dg/`, except the components below | PostgreSQL License for upstream portions; MIT for this project's original additions | [`dg/COPYRIGHT`](dg/COPYRIGHT), [`LICENSE`](LICENSE), and file headers |
| Original code in `dg/` | MIT | [`LICENSE`](LICENSE) and file headers |
| `dg/src/backend/regex/` | Henry Spencer's and Tcl's licenses | [`dg/src/backend/regex/COPYRIGHT`](dg/src/backend/regex/COPYRIGHT) |
| PostgreSQL-derived grammar, scanner, nodes and helpers in `sq/` | PostgreSQL License for upstream portions; MIT for this project's original additions | [`sq/COPYRIGHT`](sq/COPYRIGHT), [`LICENSE`](LICENSE), and file headers |
| Ryu files in `dg/src/common/`, `dg/src/include/common/shortest_dec.h`, `sm/sm2/src/ryu/` and `ty/src/ryu/` | PostgreSQL License for PostgreSQL portions; Boost Software License 1.0 for Ryu; MIT for this project's original additions where marked | [`dg/COPYRIGHT`](dg/COPYRIGHT), [`LICENSES/BSL-1.0.txt`](LICENSES/BSL-1.0.txt), and file headers |
| `dg/src/timezone/private.h` | Upstream code is public domain; this project's original additions are MIT where marked | File header and [`LICENSE`](LICENSE) |
| `dg/src/timezone/strftime.c` | BSD-3-Clause for upstream code; MIT for this project's original additions where marked | [File notice](dg/src/timezone/strftime.c) and [`LICENSE`](LICENSE) |
| PostgreSQL-derived code in `ty/`: `src/dtparse.cc`, `src/hash.cc` and `include/ty_hash.h` | PostgreSQL License for upstream portions; MIT for this project's original additions | [`ty/COPYRIGHT`](ty/COPYRIGHT), [`LICENSE`](LICENSE), and file headers |
| `ty/src/timezone.cc`, from PostgreSQL's copy of the IANA tz library | Public domain for the IANA code; PostgreSQL License for PostgreSQL's changes; MIT for this project's original additions | [`ty/COPYRIGHT`](ty/COPYRIGHT) and the file header |
| `ty/src/tzdata.cc`, the IANA time zone data that PostgreSQL's `zic` compiled | Public domain | The file header and [`ty/TZDATA.md`](ty/TZDATA.md) |
| `ext/doctest/doctest.h`, by Viktor Kirilov, with an option of this project's added | MIT | [`ext/doctest/LICENSE.txt`](ext/doctest/LICENSE.txt) and the header of the file |
| RocksDB, downloaded into `ext/` at build time and linked into the digres binary; not in the repository | Apache License 2.0, of RocksDB's choice of Apache 2.0 or GPLv2; BSD-3-Clause for its code from LevelDB | A binary release carries RocksDB's `LICENSE.Apache` and `LICENSE.leveldb` |
| `dg/test/slt/sqlite/`, SQLite's sqllogictest | public domain, or a license of the user's choice | [`dg/test/slt/sqlite/COPYRIGHT.md`](dg/test/slt/sqlite/COPYRIGHT.md) |

RocksDB, ICU, OpenSSL and Janet are linked, not copied into the
repository. Each keeps its own license. Include the applicable
license texts and notices when distributing code from this
repository, including copies of individual components.

DuckDB's SQL tests are fetched when `dg/test/duck/duck.sh` runs,
not copied into the repository.
