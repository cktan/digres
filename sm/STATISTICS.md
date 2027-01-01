# STATISTICS — what the planner needs, and how sm gives it

The fork keeps PostgreSQL's planner
([`PGFORK.md`](PGFORK.md#4-the-fork-and-what-it-costs) §4), and the
planner costs every plan from statistics that PostgreSQL's
storage has always supplied. This file is the strategy for
supplying the same, or near enough, from a stack that has no
heap files and no vacuum, and pages only in a B-tree Index. The
code is in `sm3/src/analyze/` (the sampler, the estimators and
`tbl_analyze`), `sm3/src/catalog/ddl.cc` (the `STATS` entries),
`sm1/src/stats.cc` (sizes and probes), `include/sm_stats.h` (the
format) and `../dg/src/backend/access/sm/smstore.c` (digres).

It is a strategy, and §9 is the design, which makes the choices
left open here.

**§6 has now been measured and §7 checked**, against RocksDB
9.11.2 through sm1 (the stack builds on 11.13.2 now) and against
PostgreSQL 17.11's source and a server built from it. §6
carries the numbers, §7 the verdicts. Two things the strategy
said of PostgreSQL were wrong, and both are corrected where
they were said: how its sampler works (§3.3) and where the
planner's size conversion lives (§3.7).

**Since then a table is clustered on its primary key**
([`CLUSTER.md`](CLUSTER.md)), `rowno` is `_id` in sm, and a table
with a primary key is sampled by ranges of its key, not by runs
of `_id`s ([`ROWSTORE.md`](ROWSTORE.md#26-reading-many-rows)
§2.6, [`STATISTICS.md`](STATISTICS.md#94-the-sample) §9.4). §6
measured the heap keyed by `rowno`; what it found holds for a
table without a primary key, which is sampled as then.

---

## 0. The proposal in brief

**Who does what**

- The stack analyzes. `sm_tbl_analyze(tbl, target)` draws a
  sample, computes the statistics, and writes them to sm3's
  catalog.
- What it writes describes an LSM keyed by a table's primary
  key, or by `_id` in a table without one: bytes, rows, `_id`s
  handed out, levels. It has no pages, no tree height and no
  all-visible fraction in it.
- The host reads them and derives what PostgreSQL's planner
  wants: pages, `reltuples`, `pg_statistic`'s slots. That
  conversion is the fork's code.
- The fork stores no `pg_class` and no `pg_statistic`: its
  `pg_class` rows are made from sm3's catalog
  ([`../dg/SYSCATALOG.md`](../dg/SYSCATALOG.md)). Its `ANALYZE`
  is a call to `sm_tbl_analyze`.

**What `sm_tbl_analyze` records**

- **A table:** bytes on disk, live rows, the `_id` limit, 0
  for a table with a primary key, whose rows have no `_id`
  ([`ROWSTORE.md`](ROWSTORE.md#22-the-row-and-its-index-entries)
  §2.2), and the average bytes of a row.
- **An index:** bytes on disk and entries.
- **A column, and an expression of an index:** null fraction,
  average bytes, distinct count, most common values, histogram
  bounds, and correlation with the rows' order, the key's.

**What the stack answers live, at plan time**

- The bytes of a table or an index now, the `_id` limit now,
  and the sorted runs a lookup may visit now (`sm_tbl_probes`).
  None is stored, and none needs an `ANALYZE`.

**Why the stack can compute them**

- A distribution needs only an order and an equality on a
  type. sm2 has both for every type it stores, since index
  keys need them, and they already have to agree with
  PostgreSQL's.
- The one thing it cannot do is evaluate an expression, and
  for that it calls the host's index evaluator, as index
  maintenance does.

**What stays the host's**

- Turning the stack's numbers into the planner's (§3.7).
- The cost of an index lookup, from the sorted runs; not yet
  done, as digres leaves the tree height unknown (§3.7).
- Deciding when to analyze again.
- Extended statistics over groups of columns, if ever wanted.

**What has to be built in the stack**

- sm1: the bytes of a key range, a sequence's last value
  without drawing one, and the sorted runs of a store.
- sm2 and sm3: the same for a table and for an index, the
  `_id` limit of a table, and the keys at fractions of a
  table's bytes.
- sm3: the sampler, the estimators, statistics in the catalog,
  and `analyze` over them.
- `include/sm.h`: `sm_tbl_analyze` and the calls that read.
- `rel`: an `analyze` verb, so that all of it is tested here.

**What is now known, and what is not**

- RocksDB's size estimates are good enough **at rest**: exact
  over a whole store, and within 8% over one rel's relid
  beside a much larger one (§6).
- They are **not** good in motion. Unflushed rows are
  estimated at their uncompressed size, which overstated a
  table by 7x until it was flushed (§6, experiment 2). That is
  the one measured result the design has to answer.
- Sampling by runs of rownos gives an exact row count on a
  dense table and one within 0.26% on a sparse one, at every
  run length tried, and costs a fraction of a scan. The run
  length decides the distinct count, over a 30x range (§6).
  A table without a primary key is sampled so, by runs of
  `_id`s.
- A table with a primary key is sampled by slots of its bytes
  in key order (§3.3). Its row count is only as good as the
  store's size estimates: a few percent in sorted files, an
  order of magnitude in memtables. Approximate is enough
  (principle 4).
- What is said here of PostgreSQL is now checked against
  17.11 (§7).
- Still unknown: the weights in the index lookup cost, to be
  calibrated against real queries.

---

## 1. What PostgreSQL expects

Four kinds of thing, from three different places. The middle
column is stock PostgreSQL, to say what the planner is used
to being given.

**None of those catalogs is stored in the fork.** `pg_class`,
`pg_statistic` and the rest are heap tables in PostgreSQL, and
the fork has no heap: its catalog is sm3's
([`PGFORK.md`](PGFORK.md#4-the-fork-and-what-it-costs) §4). The
fork makes `pg_class`'s rows from sm3's catalog when they are
read ([`../dg/SYSCATALOG.md`](../dg/SYSCATALOG.md)), and a
`pg_statistic` row when the planner asks (§3.7). There is no
`pg_class` row to update and no `pg_statistic` row to insert. The
numbers below keep PostgreSQL's names in this file, `relpages`
and `reltuples`, only because those are the names the planner's
code knows them by. Where they are kept is §3.6, and how the
fork's planner gets them is §3.7.

| What | Where stock PostgreSQL keeps it | Who produces it there |
| --- | --- | --- |
| a relation's size in pages, its row count, and how much of it is all-visible | `pg_class`: `relpages`, `reltuples`, `relallvisible` | `VACUUM`, `ANALYZE`, `CREATE INDEX`; and the storage, asked again at plan time |
| each column's distribution | `pg_statistic`: null fraction, average width, distinct count, most common values, histogram, correlation | `ANALYZE`, from a sample |
| a sample of the table's rows | nowhere; it is taken when wanted | the storage, a block and then a row at a time |
| counts of rows inserted, updated and deleted | the cumulative statistics system | the storage's write path, as it goes |

Three properties of how they are used shape everything below.

- **The planner does not trust `relpages`.** At plan time it
  asks the storage how big the relation is now, and scales
  `reltuples` by the density it stored: rows a page, times
  pages today. So the stored numbers are a density, and the
  live number that matters is the size.
- **`ANALYZE` computes the distributions itself.** In stock
  PostgreSQL, histograms, most common values, distinct counts
  and correlation are PostgreSQL's code working on sampled
  rows, and the storage does not know what a histogram is.
  The fork moves that work into the stack (§2).
- **Everything is costed in pages.** `seq_page_cost` and
  `random_page_cost` multiply a page count. A storage with no
  pages still has to say how many it has.

---

## 2. Principles

1. **The stack analyzes; the host translates.** A statistic
   needs an order and an equality on a type, and sm2 has
   them. Evaluating an expression is still the host's, by the
   evaluator callback
   ([`DESIGN.md`](DESIGN.md#5-cross-level-decisions) §5).
2. **The stack speaks LSM.** What `sm_tbl_analyze` records is
   what is true of this storage: bytes, rows, `_id`s, levels. It
   does not pretend to have pages or a B-tree. Fitting those
   numbers to a planner written for a paged heap is the
   host's, so that a planner written for an LSM later loses
   nothing.
3. **Testable here.** sm3 is built and tested without a
   PostgreSQL tree. Every estimate is checked in this
   repository against a full scan of generated data.
4. **Approximate is the contract.** PostgreSQL's own numbers
   are estimates, a sample of 30,000 rows scaled up. The aim is
   an error the planner already tolerates, not exactness.
5. **No new hot key.** Nothing here may make every writer
   update one shared row. The table-oid lock is already the
   contended key of a table
   ([`INDEXBUILD.md`](INDEXBUILD.md#2-the-protocol) §2).
6. **Forward only.** A sample is taken with forward seeks, as
   every scan in the stack is
   ([`sm1/SM1_OBJECTIVE.md`](sm1/SM1_OBJECTIVE.md)).

---

## 3. The strategy, item by item

### 3.1 Size

**Give:** for a table's heap, and for each of its indexes, an
approximate size in bytes, cheap enough to ask for at every
plan.

**How:** a table is one sm1 store, a RocksDB column family, and
its heap and each index sit under a 2-byte relid of their own
([`CATALOG.md`](CATALOG.md#2-object-mapping) §2). RocksDB
estimates the bytes in a key range without reading it. Asked of a
relid's range, with the memtables counted, that is the object's
size.

**What it measures:** bytes on disk, after compression, with
every version sm1 has not yet collected and every tombstone
not yet compacted away. That is the right thing to charge a
scan for, since a scan reads them.

**Except for what is still in a memtable.** A memtable holds
rows uncompressed, and the estimate adds them at that size, so
a table whose rows have not been flushed is charged what they
would occupy with no compression at all — 7x its flushed size,
in the measurement of §6. Asking for the estimate without the
memtables is worse: it answers zero for a table that is
entirely unflushed. So the number is right at rest, overstated
in proportion to the compression ratio while a load or a burst
of updates is in flight, and the design has to say which it
reports (§6).

**A relid's memtable bytes are counted, not sampled.** RocksDB
answers for a store's memtables whole, but for a key range within
them it samples its skip list, whose shape is random per process:
a heap or an index among others read anything from 0 to the whole
memtable, the same rows differently from one server run to the
next, so a table's index read 0 bytes in about one run in six.
sm1 counts each write's bytes by the first two bytes of its key,
which is sm2's relid, for the active memtable and for each sealed
one until RocksDB flushes it, and answers a relid's range from
that ([`sm1/API.md`](sm1/API.md), `sm1::approxsize`). A chained
row's writes count under its own key's relid, the OLD entries
they put too, which carry no relid
([`ROWSTORE.md`](ROWSTORE.md)). The bytes in files are still
RocksDB's estimate.

**A range's file bytes are estimated once a version of the
tree.** RocksDB's estimate seeks the index of every file the
range touches, and the planner asked for a table's and each
index's at every plan: 11% of a point query's time, measured. The
files change only when the store's LSM tree does, so sm1 keeps
each range's estimate under the tree's version and answers from
it until a flush, a compaction or an ingest moves the version
([`sm1/API.md`](sm1/API.md), `sm1::approxsize`). The answer is
the one RocksDB would give. `sm1::chain_approxsize`, which gives
the file bytes of a chained store's rows, keeps no such cache and
asks RocksDB each time. digres also keeps its estimate of a table
and of each index per session, for 10 seconds while the catalog's
epoch stands, so it asks sm far less often than at every plan
(`size_cache_age`,
[`../dg/STATISTICS.md`](../dg/STATISTICS.md#22-a-tables-size-live-bytes-scaled-rows)
§2.2).

`sm_tbl_analyze` records the size it saw, beside the row count
it estimated at the same moment. The size is also answered
live, so a caller can tell how far a table has moved since.

### 3.2 Row count

**Give:** an estimate of a table's live rows.

**How:** by sampling. A table without a primary key, from two
facts the stack has exactly.

- A row's key is its `_id`, drawn from a per-table sequence and
  never reused ([`ROWSTORE.md`](ROWSTORE.md#8-the-tuple-relation)
  §8). So the sequence's last value, `N`, is how many `_id`s were
  ever handed out, and the live rows are some fraction of them.
- A sample of `_id`s, each looked for, says what fraction.

The row count is that fraction times `N`. With the sample of
§3.3, the error is a fraction of a percent for a table that
is not nearly empty.

**A table with a primary key** is keyed by it, and nothing reads
its rows in `_id` order
([`CLUSTER.md`](CLUSTER.md#10-decided-at-review) §10, question
6). Its row count is the rows the sample read per byte its slots
span, times the table's bytes (§3.3), both bytes sm1's estimates
(§3.1, `sm2::rel_range_size`): good to a few percent in sorted
files, to an order of magnitude in memtables, which RocksDB only
samples.

**Between two runs** nothing is updated, and two live numbers
say how the table has moved.

- `N` now, less `N` as recorded, is the `_id`s handed out
  since: an upper bound on the rows inserted, exact but for
  the `_id`s of transactions that rolled back. A table with a
  primary key draws none, and has only its bytes to say.
- Bytes now over bytes as recorded is growth of every kind,
  old versions not yet collected among it.

**Why not a counter.** An exact live count kept in the catalog
would be a row every insert and delete updates: the hot key
principle 5 forbids. PostgreSQL does not keep one either.

### 3.3 The sample

**Give:** a random sample of the table's live rows, of one
moment, of about 300 rows for each unit of a statistics
target that the caller passes. PostgreSQL's default target of
100 makes that 30,000 rows.

**How, without a primary key:** the sampling unit is a run of
consecutive `_id`s, of a fixed length `B`.

- Runs are chosen at random over `1` to `N`, and visited in
  ascending order: one forward cursor over the rows, moved
  with `scan_seek` to each run's first `_id`, reads the live
  rows of the run and moves on.
- The cursor's snapshot is fixed when it is opened, so the
  whole sample is of one moment.
- The live rows found, over the `_id`s covered, is the live
  fraction of §3.2.
- If the runs yield more rows than wanted, a reservoir keeps
  a uniform subset.

**How, with a primary key:** the sampling unit is a slot of
8 KB of the table's bytes, disk and memtables together, a
page's worth, as PostgreSQL's block is.

- A slot's rows are those between the keys at its two ends,
  found by bisecting the key range with sm1's size estimates,
  to a data block or so, with no row read and no flush
  (`sm2::rel_keys_at`).
- A pilot of 30 slots gives the rows a slot; slots are then
  drawn, one from each of equal parts of the table, within the
  same budget as runs, until they give five times the rows
  wanted, and read in key order
  through one forward cursor that seeks each slot's start. A
  table the budget covers is read whole.
- The rows read over the bytes the slots span gives the row
  count of §3.2. A reservoir keeps a uniform subset, as above.
- TABLESAMPLE picks its blocks the same way: SYSTEM's are
  slots, BERNOULLI's 256 rows of a scan in key order
  ([`../dg/WORKNOTE.md`](../dg/WORKNOTE.md) step 290).

The design is [`STATISTICS.md`](STATISTICS.md#94-the-sample)
§9.4.

**The length of a run is a trade.** A short run is nearly a
uniform sample of rows and costs a seek for each row or two.
A long run costs few seeks, and its rows are neighbours, which
were inserted together and are alike, so distinct counts come
out low. §6's experiment 4 measures both ends: a run of 1
costs twenty times a run of 1,000 and sees thirty times the
distinct values.

**PostgreSQL's sampler is not at the short end**, which an
earlier draft of this file had wrong. `acquire_sample_rows`
picks up to `targrows` *blocks* at random and reads **every**
tuple of each, then thins them to `targrows` rows with Vitter's
algorithm. Its own comment grants the consequence: "for large
relations the number of different blocks represented by the
sample tends to be too small". A block is 8 KB, so at a
hundred-byte row PostgreSQL's unit is some eighty neighbouring
rows — sm's run of about that length, not a run of one. And
for a table of fewer than `targrows` blocks, 240 MB at the
default target, it reads every block there is.

**But sm's runs are now short, 512 bytes of rows.** Matching
PostgreSQL's 8 KB was not enough. For a table of fewer than
`targrows` blocks, PostgreSQL reads every block and thins the
rows, so its sample is spread over the whole table. A table of
3,000,000 rows gave sm about 60 runs of 8 KB, and a histogram
of a clustered column had large gaps (`../ISSUE.md`, dg issue
96). Runs of 512 bytes give about 1,000.

**A sparse table needs more runs than rows wanted.** The
reservoir handles a sample that comes out too big; too small
is the case a purged table gives, and §3.3 as first written
had no answer. With nine rownos in ten dead, runs of one
rowno returned 2,950 rows where 30,000 were asked for (§6).
The count of runs has to be scaled by the live fraction, which
is not known until something has been sampled: either a first
pass to find it, or runs drawn until the sample fills.

No part of this is PostgreSQL's sampler, and no sampled row
crosses the API.

### 3.4 Each column's statistics

**Give:** for each column, from the sample:

| Statistic | Needs of the type |
| --- | --- |
| null fraction | nothing |
| average bytes of a value, as stored | nothing |
| distinct count, and whether it grows with the table | equality |
| most common values and their frequencies | equality |
| histogram bounds over the rest | order |
| correlation of the column's order with the rows' order | order |

Equality and order are the column's key encoding, under the
column's collation: the same bytes index keys are ordered by
(§9.5).

**The estimators are PostgreSQL's, ported.** How many distinct
values a sample implies, which values are common enough to
list, and where histogram bounds fall are judgements the
planner's selectivity code was written against. They are
copied and adapted into sm3, not reinvented, so that the
numbers mean what the planner assumes.

The routine to port is `std_typanalyze` and the
`compute_scalar_stats` it chooses, and §7 confirms it asks the
type for nothing but its equality and its ordering operator.
It chooses among three by what the type has: both operators
gives the full six statistics, equality alone drops the
histogram and the correlation, and neither leaves the null
fraction and the width. A measured shape to match: at the
default target the histogram comes back as **target + 1**
bounds, and a column whose every value is common gets a most-
common-values list and no histogram at all, while a unique one
gets a histogram and no list.

**There is more than one analyze routine.** PostgreSQL also
has `array_typanalyze`, `range_typanalyze`,
`multirange_typanalyze` and `ts_typanalyze`, which fill slots
`std_typanalyze` never does — most common elements, a
distinct-element-count histogram, and range bounds and length
histograms. A fork that ports only the standard routine costs
the planner its selectivity for the containment and overlap
operators those types are queried by, which is what a GIN or
a GiST index is usually for. Porting them is not in this
strategy, and the cost of leaving them out should be stated
rather than discovered.

**Correlation is a fact about this storage**, not a borrowed one.
A table's rows are stored in its key's order, the primary key's
or `_id`'s ([`CLUSTER.md`](CLUSTER.md)), so a column whose order
follows the key is clustered on disk, and a range scan of an
index on it fetches neighbouring rows. The sample is sorted into
that order before correlation is measured.

**Expressions and predicates.** For an expression index,
`sm_tbl_analyze` calls the host's evaluator on each sampled row
([`INDEXBUILD.md`](INDEXBUILD.md#2-the-protocol) §2). The
evaluator returns the expression's value and whether the row
belongs to the index, so the same statistics are computed for
each expression, and the fraction of rows a partial index takes
comes with them.

**Not covered.**

- Extended statistics over groups of columns. PostgreSQL has
  none either unless a user creates them. When wanted, the
  host computes them over a scan and sm3 keeps them as bytes
  it does not read.
- A type sm2 does not store. Each new type brings an order and
  an equality with it, and that is all this needs.
- An inheritance or partition tree. The host combines the
  statistics of its tables.

### 3.5 Indexes

**Size:** as §3.1, over the index's relid. A B-tree Index's size
is the bytes of its pages (`sm2::idx_tree_size`).

**Entries:** the table's row count, times the fraction of
sampled rows that belong to the index, which is 1 unless it
is partial.

**Probes:** how many sorted runs a lookup in the store may visit
now, answered live (`sm1::probes`, `sm_tbl_probes`): the active
memtable if it holds anything, each immutable memtable, each file
of level 0, and each lower level with a file. An LSM has no tree
height. A lookup costs a probe of the memtables and of some
number of sorted files, cut down by bloom filters, and this count
is what the stack knows of that.

### 3.6 What is recorded, and where

`sm_tbl_analyze(tbl, target)` runs in the caller's transaction,
reads at its snapshot, and writes these to sm3's catalog.

| Of | Recorded |
| --- | --- |
| the table | `_id` limit `N`; live rows; table bytes; average bytes of a row; rows sampled |
| each index | bytes; entries |
| each column | the six statistics of §3.4 |
| each expression of an index | the same six |

Values among them, the common ones and the histogram bounds,
are kept in sm2's own encoding of the column's type.

Unlike an index's evaluator blob, sm3 reads and writes this
format. It is declared in `include/sm_stats.h`, and
`sm3/include/sm3.h` names its types.

Heap bytes on disk beside rows times average row bytes says
how much of the table is compression, old versions and
tombstones. That ratio is an LSM's bloat, and it falls out of
what is recorded.

**Everything below follows from one asymmetry.** A stale
definition is corruption: read last week's column list after a
`DROP COLUMN` committed and a row is decoded wrong. A stale
histogram is a worse plan and nothing else. The catalog pays for
correctness with the table-oid lock and a session overlay;
statistics take the overlay only to show a transaction its own,
and a lock only on their own entry, to queue two analyzes
([`STATISTICS.md`](STATISTICS.md#97-writing-reading-and-ddl)
§9.7); most of what follows is the saving.

**On disk: store 0, under a key kind of their own.** The
catalog is a key-value map in store 0 under the prefix `"U"`,
reached through sm2's `catkv_*`
([`CATALOG.md`](CATALOG.md#31-where-it-lives) §3.1),
and statistics go there like everything else — written in the
caller's transaction, so they commit, roll back and survive a
crash with it, and sm3 writes no undo of its own.

- **A kind of their own**, not the `TABLE` blob. A table is one
  catalog entry and every DDL rewrites it, so writing statistics
  into it would make `sm_tbl_analyze` contend with DDL for the
  same key under first-committer-wins, and mutate the definition
  its readers hold. [`CATALOG.md`](CATALOG.md#33-keys) §3.3's
  kinds run to 13 and are frozen because they are on disk;
  statistics are kind 10, `STATS`.
- **One entry a table** was the first plan, as `sm_tbl_analyze`
  writes every column at once and a plan reads them at once. It
  became one a statistic, with one for the table: an sm1 value
  holds 64 MB, and a wide table's statistics, or a few columns'
  at a high target, do not fit in one
  ([`STATISTICS.md`](STATISTICS.md#96-what-is-recorded) §9.6).
  They are still read together, by one scan of the table's
  entries.
- **Gone with what they describe.** Dropping a table drops its
  statistics; dropping a column, or an index, drops that one's.

**In memory: beside the catalog, not in it.** A map from table
oid to an immutable `stats_t`, held by `std::shared_ptr<const
stats_t>`, loaded **lazily** on the first plan that wants a table
and never edited after it is built. A new `sm_tbl_analyze`
publishes by swapping the pointer.

This is PostgreSQL's own shape, and for its reasons. Relation-
level numbers ride in the relcache with the `pg_class` row;
column distributions sit in a *different* cache, the syscache
`STATRELATTINH`, populated per column on first use and not
loaded with the relation. The fork's `get_statistic_tuple()` is
such a path too, separate from its definition lookup.

Lazily, because the sizes differ by two orders of magnitude. At
the default target a column's statistics run about 1.2 KB — 101
histogram bounds, up to 100 common values, their frequencies — so
a twenty-column table is some 24 KB and a thousand tables some 24
MB, against definitions that are bytes.
[`CATALOG.md`](CATALOG.md#11-not-built) §11 lists startup cost
for thousands of tables as unmeasured and open; loading
statistics eagerly would be most of it, and none of it is wanted
until something plans against that table. The definition must be
there eagerly, because the table-oid lock is taken before it is
read. Statistics are under no such rule.

**In the session overlay until commit.** `sm_tbl_analyze`
records the statistics it wrote in the session's overlay
(`overlay_stats`, `sm3/src/catalog/session.cc`), as DDL records
a definition, so the transaction plans with its own, a savepoint
rolled back discards them, and the commit publishes them to the
shared map. A truncate needs no second version of them: see
below, where the one case that looked as though it did turns
out not to.

**Written in the transaction, published after it commits.**
The in-memory publish and the sm1 commit are two steps and
cannot be one. For a definition the table-oid lock covers the
gap, holding readers out until the publish is done. For
statistics there is nothing to cover: publish after the commit
returns, and the window where the store is new and the cache
is old is a stale read, which is allowed. If the process dies
in that window the store is right and the cache reloads.

**Never read at the planner's snapshot.** It is tempting —
sm1 would then give the two versions, the abort and the
savepoint for nothing, which is exactly how PostgreSQL's MVCC
catalog behaves. Two reasons not to.

- **Cost.** An sm1 read and a blob decode for every table of
  every plan. Avoiding that is why the catalog is in memory
  at all.
- **It would enrol statistics in SSI**, which is the serious one.
  A SERIALIZABLE transaction's read leaves a SIREAD on the row
  (§1), and `catkv_get` is `sm1::read`. Every planner reading a
  table's statistics would take one, and `sm_tbl_analyze` writing
  them would make an rw-edge to every planner concurrent with it:
  metadata reads manufacturing dangerous structures, and
  `ANALYZE` a serialization failure waiting to happen.
  `catkv_get_latest` is worse, being `sm1::read_latest`, which
  holds a lock — one lock on one key per plan, which is principle
  5's hot key. The catalog already avoids this class of thing on
  purpose: the table-oid lock is an `sm1::LOCKTYPE_OID` lock,
  which writes nothing, so that taking it "never fails on a newer
  commit, at any level" ([`CATALOG.md`](CATALOG.md#1-design) §1).
  Reading statistics per plan through sm1 would put the snapshot
  sensitivity back.

**What a `TRUNCATE` does, and why it needs no versioning.**
`truncate_table` makes a new empty store, writes the new
storeid into the table's record, publishes the rebuilt
definition to the session's overlay, and drops the old store
at commit (`sm3/src/ddl/ddl.cc`,
[`CATALOG.md`](CATALOG.md#2-object-mapping) §2). A
table's oid is stable but the store holding its rows is a
field of its definition, and the definition is already
overlay-versioned. So after an uncommitted truncate the
truncating transaction resolves the table to the new, empty
store and every other to the old one, and both ask sm1 the
same question of different stores:

| asks for the heap's bytes | resolves through | gets |
| --- | --- | --- |
| the truncating transaction | its overlay | the new store, 0 |
| any other | the shared catalog | the old store, its bytes |

Nothing in the statistics path learns that a truncate
happened, and no row count is held twice, because §3.1 and
§3.2 do not store one: it is derived from whichever store the
asker's definition points at. An abort is free the same way —
`mkstore` and `rmstore` are transactional, so the old store
stays and the overlay is discarded.

The recorded distributions are keyed by oid, which a truncate
does not change, so they survive it and describe rows that are
gone. PostgreSQL does the same — measured, `pg_stats` came
through a `TRUNCATE` intact (§7) — and it is harmless there
because a live row count of nearly nothing multiplies every
selectivity into nearly nothing. The one number that does not
get that protection is **average row width**, which §3.7 hands
to the planner unscaled; after a truncate it is the old
table's. Small, and the only place the free ride stops.

**A truncated table is not an empty one.** PostgreSQL sets
`reltuples` to -1 on truncate, which is its never-analyzed
marker, and the truncating transaction then plans 2,260 rows
rather than 0 (§7). That is deliberate: a truncated table is
usually about to be refilled, and planning it empty invites a
nested loop that turns bad the moment it is. A size estimate
returning 0 tuples from a live size of 0 would be more
aggressive than PostgreSQL, so §3.7's floor on `pages` wants a
companion on `tuples`. digres chose it: a heap of 0 bytes is
planned as one never analyzed
([`../dg/STATISTICS.md`](../dg/STATISTICS.md#22-a-tables-size-live-bytes-scaled-rows)
§2.2).

**The cost of keeping them separate.** Statistics inside the
catalog entry would go when it went. A side structure has to
be swept on `DROP`, which is code. sm3's oids come from a
sequence and are not reused
([`CATALOG.md`](CATALOG.md#31-where-it-lives) §3.1), so
an entry left behind is never mistaken for another table's —
it is wasted memory until the sweep, not a wrong answer.

### 3.7 What the host derives

The fork's planner is PostgreSQL's, written for a paged heap
and a B-tree. The fork converts, in its own code, where it
used to read `pg_class` and `pg_statistic`.

**Where the conversion goes, corrected.** This file said the host
converts "where it used to read `pg_class` and `pg_statistic`".
For a relation's size that is the wrong place, and §7 found it:
in PostgreSQL `estimate_rel_size` hands a table straight to the
table access method's `relation_estimate_size` callback, and only
an *index* is sized by the planner itself. digres sizes an sm
table in `estimate_rel_size`'s own sm branch, which calls
`smstore_estimate_size` (`../dg/src/backend/access/sm/smstore.c`;
[`../dg/STATISTICS.md`](../dg/STATISTICS.md#22-a-tables-size-live-bytes-scaled-rows)
§2.2), not a table AM callback, and an index through
`smstore_estimate_index_size` from `get_relation_info`. They
answer `pages`, `tuples` and `allvisfrac` from sm3's numbers
directly. There is no `pg_class` row to fake and no density to
store: the "scaled by bytes now over bytes recorded" of the row
below happens inside them, from an estimate a session keeps for
up to 10 seconds.

For column statistics the shape is firmer than "the same
shape". `examine_variable` reaches them through
`get_statistic_tuple()` (`lsyscache.c`); the fork sets no
`get_relation_stats_hook`. What it must hand back is a
**`pg_statistic`-shaped `HeapTuple`**: the planner does
`GETSTRUCT` on it and reads the slots with `get_attstatsslot`.
So `smstore_statistic_tuple()` builds that tuple in memory from
sm3's statistics; it does not hand over loose numbers.

| The planner wants | The host makes it from |
| --- | --- |
| `pages` | bytes now, over 8 KB, and never less than 1 for an object with a row, so that the page cost constants keep their meaning. Returned from `smstore_estimate_size`, not stored |
| `tuples` | recorded live rows, scaled by bytes now over bytes recorded, both before compression (§9.2), or, for a table without a primary key that had nothing on disk, moved by the `_id`s handed out since. Also from `smstore_estimate_size` |
| `allvisfrac` | 1. An LSM Index's entry carries versions of its own ([`INDEXBUILD.md`](INDEXBUILD.md#2-the-protocol) §2), so an index-only scan never visits the heap, and §7 measured that this is exactly what removes the heap-fetch charge. A B-tree Index's entry carries none, and its index-only scan reads the row ([`BTREEINDEX.md`](BTREEINDEX.md#4-page-layout) §4), yet digres gives 1 for it too |
| null fraction, most common values, histogram | the same, values decoded to PostgreSQL's datums |
| average width | average bytes as stored |
| distinct count | the count, negated as a multiplier of **total** rows, nulls included, when it grows with the table. That is PostgreSQL's convention, and §7 found the reason it exists: the row count is refreshed more often than the statistics, so a multiplier stays right as the count drifts — which is exactly what §3.2 does between runs |
| correlation | correlation with the rows' stored order, the key's, which a sequential scan reads in. The fork has no `ctid` ([`ROWSTORE.md`](ROWSTORE.md#10-digres) §10). PostgreSQL computes its own from the sample in physical order, and relies on the sample being returned that way; sm3 sorts its sample so |
| a B-tree's height | nothing yet. digres's index access method costs a lookup with PostgreSQL's `btcostestimate` and leaves `tree_height` at -1 ([`../dg/STATISTICS.md`](../dg/STATISTICS.md#22-a-tables-size-live-bytes-scaled-rows) §2.2), so the descent charge, `(height + 1)` times 50 `cpu_operator_cost`, a CPU charge and not page I/O, is 0. Costing a lookup from the sorted runs, the index's bytes and its entries needs weights calibrated (§6), and is left for later |
| dead rows | none. Vacuum is gone ([`PGFORK.md`](PGFORK.md#4-the-fork-and-what-it-costs) §4) |

Each row of that table is a choice the host can change
without the stack changing.

### 3.8 When to analyze again

`sm_tbl_analyze` is a call, and when to make it is the host's
decision. In PostgreSQL the decision is autovacuum's, from
counts of rows changed, and autovacuum goes with vacuum
([`PGFORK.md`](PGFORK.md#4-the-fork-and-what-it-costs) §4).

The fork's glue calls the table writes one row at a time, and
can count them where PostgreSQL's heap code did. The stack
also offers, without a counter, the two live numbers of §3.2.

Whether the stack should one day launch `sm_tbl_analyze` itself,
on the worker threads that build indexes, is left open. It
would need the stack to decide when, and nothing here does.

---

## 4. What has to be built

| Level | What | For |
| --- | --- | --- |
| sm1 | the approximate bytes of a key range in a store | §3.1 |
| sm1 | a sequence's last value, read without drawing one | §3.2, §3.3 |
| sm1 | the sorted runs a lookup in a store may visit now (`sm1::probes`) | §3.5 |
| sm2 | the same sizes for a heap or an index, by its relid | §3.1 |
| sm2 | the keys at fractions of a rel's bytes, and the bytes of a key range (`rel_keys_at`, `rel_range_size`) | §3.2, §3.3 |
| sm3 | on an open table: the table's size, an index's size, and the `_id` limit `N` | §3.1, §3.2 |
| sm3 | the sampler, over runs of `_id`s or slots of a key range | §3.3 |
| sm3 | the estimators, ported from PostgreSQL | §3.4 |
| sm3 | catalog kind 10 for statistics, one entry for the table and one per statistic, outside the `TABLE` blob and the table-oid lock | §3.6 |
| sm3 | the in-memory statistics map, beside the catalog: immutable, lazily loaded, published after commit | §3.6 |
| sm3 | `analyze`, over those four | §3.6 |
| top | `sm_tbl_analyze`, and the calls that read, in `include/sm.h` | all |
| `rel` | an `analyze` verb and one that prints statistics | testing |
| fork | `ANALYZE` as a call to `sm_tbl_analyze`; the planner's numbers derived from sm3's; an index cost estimate; something to launch `ANALYZE` | §3.7, §3.8 |

---

## 5. What is approximate, and how far off

| Number | Source of error | Measured |
| --- | --- | --- |
| bytes, at rest | RocksDB's estimate over a relid | none to 8%: exact over a whole store, 1.000 and 1.002 for a heap and a large index, 0.923 for a thousand-row index beside them (§6) |
| bytes, unflushed | a memtable is uncompressed, and the estimate adds it at that size | 7x over, until the rows are flushed (§6). The worst number here, and the one §3.1 now warns about |
| bytes, mid-update | new versions in the memtable, old ones not yet collected | 6.6x over at the peak of a burst that changed no row count, back to exact after a compaction (§6) |
| row count at `sm_tbl_analyze`, no primary key | sampling | exact on a dense table; 0.26% low on one with nine rownos in ten dead, at every run length (§6) |
| row count at `sm_tbl_analyze`, a primary key | sampling, scaled by the store's size estimates | as good as the bytes: a few percent in sorted files, an order of magnitude in memtables ([`STATISTICS.md`](STATISTICS.md#94-the-sample) §9.4) |
| row count between runs | whatever the host scales it by: bytes inherit their error and count a burst of updates as growth; `_id`s see no delete | not measured. PostgreSQL's own version of this was 3.9% low over a tenfold growth (§7) |
| distinct count | sampling, and the likeness of neighbouring rows in a run | the run length decides it, over a 30x range for a column whose neighbours are alike (§6) |
| other column statistics | sampling | as PostgreSQL's on a heap, whose sampler clusters the same way (§3.3) |
| index lookup cost | weights not yet calibrated | still unknown |

A wrong size for a small table matters less than it looks.
PostgreSQL itself assumes a never-analyzed table is ten pages,
and small tables are cheap whichever plan is chosen. Measured,
that assumption is cruder than this file implied: a
never-analyzed table of five rows is planned as **2,550**
rows, five hundred times the truth, and one `ANALYZE` brings
it to exactly five (§7). The condition is `reltuples < 0`,
which is how "never analyzed" is written down, with 0 meaning
an analyzed empty table.

---

## 6. What was measured

[`PGFORK.md`](PGFORK.md#8-what-is-not-verified) §8 and
[`sm3/SM3_OBJECTIVE.md`](sm3/SM3_OBJECTIVE.md) both listed the
accuracy of RocksDB's approximate statistics as unverified.
Four experiments were run against RocksDB 9.11.2 through sm1,
with no PostgreSQL in them, as one program over sm1's own
store options: the same comparator, the same userkey bloom
filter, keys of a 2-byte relid and an 8-byte rowno.

They measured the heap keyed by `rowno`, before tables were
clustered ([`CLUSTER.md`](CLUSTER.md)). Experiment 4 holds for a
keyless table's runs of `_id`s; the key-range sampling of a table
with a primary key (§3.3) is not measured here.

**1. Size, at rest. Accepted.** Tables of 1,000 to 1,000,000
rows at 100 and at 1,000 bytes a row, flushed and compacted,
then the estimate over the heap's relid against the store's
bytes on disk.

| rows | width | disk | estimate | est/disk |
| --- | --- | --- | --- | --- |
| 1,000 | 100 | 27,865 | 27,865 | 1.000 |
| 1,000,000 | 100 | 26,904,808 | 26,904,808 | 1.000 |
| 1,000 | 1,000 | 87,060 | 87,060 | 1.000 |
| 1,000,000 | 1,000 | 88,558,446 | 88,558,446 | 1.000 |

Exact, at every size and both widths, against an acceptance
line of 1.5. Worth knowing why it is *so* exact and not merely
good: the range covers the whole store, so RocksDB has only to
total whole files, and none has to be interpolated. The
acceptance line was really a test of experiment 3.

**2. Size, in motion. The one bad result.** 200,000 rows of
200 bytes, and the same after updating every row three times.

| state | logical | on disk | estimate |
| --- | --- | --- | --- |
| unflushed | 44,400,000 | 0 | 48,400,000 |
| flushed and compacted | 44,400,000 | 6,756,562 | 6,756,562 |
| mid-burst, 3 updates a row | — | — | 44,664,992 |
| burst flushed and compacted | — | 6,767,319 | 6,767,319 |

Unflushed rows are counted at their uncompressed size, so the
estimate was **7.2x** the bytes those same rows occupied once
flushed. Asked without the memtables it answers 0 instead,
which is no better. A burst of updates that changed no row
count took the estimate to 6.6x and a compaction brought it
back. Once anything is flushed and compacted the estimate is
exact again. §3.1 and §5 now say so.

**3. Size, by relid. Accepted.** One store holding a heap of
500,000 rows at 400 bytes and three indexes at 16, of 500,000,
1,000 and 10 rows. The truth is each object loaded alone into
a store of its own, since logical bytes are not the truth when
each object compresses differently — the heap's payload
compressed 8.8x against the index's 1.8x, which is why a share
of logical bytes looked wrong and was not.

| object | rows | alone on disk | estimate in the store | est/alone |
| --- | --- | --- | --- | --- |
| heap | 500,000 | 23,901,543 | 23,890,172 | 1.000 |
| index, big | 500,000 | 10,353,564 | 10,370,944 | 1.002 |
| index, small | 1,000 | 21,827 | 20,153 | 0.923 |
| index, tiny | 10 | 1,462 | 1,443 | 0.987 |

A thousand-row index beside a half-million-row heap is charged
20 KB, not the heap's 24 MB, and the four estimates sum to the
store's bytes exactly. So §3.1 stands and the fallback below
is not needed.

**4. Sampling, by run length. Reported.** 30,000 rows wanted
from 10,000,000 rownos by forward seeks, dense and with nine
rownos in ten never inserted. The column whose neighbours are
alike is `rowno / 32`, so its truth is known. Ten million
rather than the hundred million first written, which changes
none of the ratios below.

Dense, 10,000,000 live, a full scan of it 6,659 ms:

| run | seeks | rows | row count | distinct seen | time |
| --- | --- | --- | --- | --- | --- |
| 1 | 29,959 | 29,959 | 10,000,000 | 28,617 | 395 ms |
| 10 | 2,999 | 29,963 | 10,000,000 | 3,837 | 53 ms |
| 100 | 300 | 29,948 | 10,000,000 | 1,223 | 24 ms |
| 1,000 | 30 | 30,000 | 10,000,000 | 966 | 19 ms |

Sparse, 1,000,000 live of 10,000,000 rownos, a full scan 674 ms:

| run | seeks | rows | row count | truth | time |
| --- | --- | --- | --- | --- | --- |
| 1 | 29,576 | 2,950 | 997,430 | 1,000,000 | 230 ms |
| 10 | 2,996 | 2,996 | 1,000,601 | 1,000,000 | 30 ms |
| 100 | 300 | 2,995 | 1,000,167 | 1,000,000 | 5 ms |
| 1,000 | 30 | 3,000 | 1,000,000 | 1,000,000 | 2 ms |

Three things come out of it.

- **The row count is the easy part.** Exact when dense, and
  0.26% low at worst when sparse, at every run length. §3.2
  needs no more than this.
- **The run length decides the distinct count**, over a 30x
  range, and nothing else here moves as much. A run of 1 is
  what a uniform sample would give; a run of 1,000 sees 966
  distinct groups where the sample holds 30,000 rows.
- **Cost is not the argument for a long run.** Even a run of
  1 cost 395 ms against a 6,659 ms full scan, seventeen times
  less. The spread from 395 ms to 19 ms is real but it is a
  fifth of a second on ten million rows. So the run length
  should be chosen for what it does to the statistics, and
  §3.3 now argues for the length that matches PostgreSQL's
  own clustering rather than the cheapest one.

And the result §3.3 did not expect: sparse with a run of 1
returned 2,950 rows where 30,000 were asked for, because nine
seeks in ten land on a dead rowno. The sampler has to draw
until the sample fills, not draw a fixed count of runs.

The index lookup weights of §3.7 are calibrated last, against
real queries through the fork, and are not part of this.

---

## 7. Checked against PostgreSQL

All six claims were checked against 17.11's source, and the
four that can be observed were also run against a server built
from it. All six hold. Two were imprecise in a way that
changes what the fork builds, and §3.3 and §3.7 are corrected.

| Recalled | Verdict |
| --- | --- |
| the planner re-reads a relation's size at plan time and scales `reltuples` by the stored density | **true, wrong place.** For a *table* `estimate_rel_size` calls the table AM's `relation_estimate_size`; the planner sizes only indexes itself. Measured: a table analyzed at 1,000 rows and grown tenfold with no `ANALYZE` kept `relpages`/`reltuples` at 18/1,000 and planned 9,611 rows against a true 10,000 — the size re-read, the density stored, 3.9% low. §3.7 corrected |
| `ANALYZE`'s standard routine for a column uses nothing of the type but its equality and its ordering operator | **true.** `std_typanalyze` picks `compute_scalar_stats` with both, `compute_distinct_stats` with equality alone, `compute_trivial_stats` with neither — which is §3.4's table of what each statistic needs. But four other analyze routines exist for arrays, ranges, multiranges and tsvectors; §3.4 now records that |
| the planner's selectivity code reads `pg_statistic` only through a few functions, so statistics from elsewhere can be handed to it in the same shape | **true, and the shape is specific.** `get_relation_stats_hook` and `get_index_stats_hook` in `utils/selfuncs.h` are the way in, and what they must return is a `pg_statistic`-shaped `HeapTuple`, read with `GETSTRUCT` and `get_attstatsslot`. §3.7 says so now |
| an index-only scan is costed from the all-visible fraction and nothing else of visibility | **true.** `cost_index` applies `pages_fetched * (1 - allvisfrac)` only `if (indexonly)`. Measured: 50,000 rows, an index-only scan cost 46.81 with `relallvisible` 0 and 32.81 once a `VACUUM` made it equal `relpages` — the whole heap-fetch charge, gone |
| the B-tree cost estimate reads the tree's height from the index's metapage | **true.** `plancat.c` calls `_bt_getrootheight` for a B-tree and leaves the height -1 otherwise. What it buys is a CPU charge, `(height + 1) * 50 * cpu_operator_cost`, not page I/O; an AM that leaves it unknown gets `log(pages)/log(100)` guessed instead |
| the heap's write path is where the insert, update and delete counts are reported, and autovacuum is what launches `ANALYZE` | **true.** `pgstat_count_heap_insert`, `_update` and `_delete` are all in `heapam.c`, and autovacuum compares `mod_since_analyze` against `analyze_base_threshold + analyze_scale_factor * reltuples` |

Four more things the measurements settled, which this file had
either loosely or not at all.

- **`reltuples` is -1 when never analyzed**, not 0, and 0
  means an analyzed empty table. The ten-page floor applies
  only in the -1 state, and it is coarse: five rows plan as
  2,550 (§5).
- **A negative `stadistinct` is a multiplier of total rows**,
  nulls included. A column 99% null with 100 distinct values
  in 10,000 rows came back as -0.00999999. The header in
  `pg_statistic.h` gives the reason, and it is sm's reason
  too: the row count is refreshed more often than the
  statistics, so a multiplier survives the drift §3.2 creates.
- **The statistics target sizes the output as well as the
  sample.** 300 rows a unit going in; target + 1 histogram
  bounds coming out, measured at 11, 101 and 301 for targets
  of 10, 100 and 300. Most common values and a histogram are
  complementary: a column of seven values got a list of seven
  and no histogram, a unique one a histogram and no list.
- **PostgreSQL's sampler clusters**, which §3.3 had backwards
  and now states correctly.

### 7.1 An alternative this file does not take

PostgreSQL's table AM has analyze callbacks of its own,
`scan_analyze_next_block` and `scan_analyze_next_tuple`, and
`acquire_sample_rows` drives them: it chooses blocks and asks
the AM for the tuples of each. A fork could implement them
with a block standing for a run of rownos — §3.3's sampling
unit, exactly — and then PostgreSQL's own sampler, reservoir
and estimators would run unchanged, and §3.4 would have
nothing to port.

It is not free. The results would still have nowhere to go:
`update_attstats` writes `pg_statistic`, which the fork does
not have, so that half must be replaced regardless. And it
would put the sample's shape under PostgreSQL's control rather
than the stack's, against principle 2, and leave sm3 unable to
analyze anything without a host.

This file keeps the stack analyzing. The choice is real, and
§9.1 makes it on purpose.

---

## 8. Order of work

1. ~~The four measurements of §6.~~ **Done**: both acceptance
   lines pass, and §6 carries the numbers. What they leave for
   the design: what to report for a table whose rows are still
   unflushed (§6, experiment 2), and what run length to sample
   at (§6, experiment 4, and §3.3).
2. ~~[`STATISTICS.md`](STATISTICS.md#9-the-design) §9, from this
   file and what was measured, with the format of §3.6 written
   out, and with §7.1's choice made on purpose.~~ **Done**: the
   stack analyzes (§6.1 there), and §6.9 there has steps 3 to 7
   with what it settled. Steps 3 to 7 are built, as
   [`STATISTICS.md`](STATISTICS.md#99-tests) §9.9 records.

3. The sm1 primitives of §4, with sm2 and sm3 over them.
   → verify: a table's and an index's size follow the rows
   loaded; `N` is the sequence's last value.
4. Statistics in the catalog, and the map beside it.
   → verify: they survive a restart; writing them blocks no
   reader or writer of the table; a table's are loaded on the
   first plan that wants them and not at startup; an
   `sm_tbl_analyze` that aborts leaves the old ones in place; and
   a planner holding one is unaffected by another publishing
   the next.
5. The sampler, and the row count from it.
   → verify: against a full count, on dense and sparse tables.
6. The estimators, one statistic at a time, tests first.
   → verify: each against a full scan of generated data:
   uniform, skewed, clustered, and mostly NULL.
7. `sm_tbl_analyze` in `include/sm.h`, and the `rel` verbs.
   → verify: a `rel` script analyzes a table with a partial
   and an expression index and prints what it expects.
8. ~~A table with a primary key sampled by key ranges~~ **Built**
   ([`ROWSTORE.md`](ROWSTORE.md#26-reading-many-rows) §2.6):
   slots of its bytes, the row count per byte, correlation in key
   order; TABLESAMPLE the same. A table with a primary key has no
   `_id` limit, 0 in its statistics, and grows by its bytes
   ([`ROWSTORE.md`](ROWSTORE.md#2-row-keys) §2, step 4).

The fork's own work in §4 is digres's, in `../dg/`, and built
([`../dg/STATISTICS.md`](../dg/STATISTICS.md),
[`../dg/WORKNOTE.md`](../dg/WORKNOTE.md) steps 74 to 78), but
for something to launch `ANALYZE`: nothing analyzes automatically
([`../dg/STATISTICS.md`](../dg/STATISTICS.md#4-left-out) §4).

---

## 9. The design

This section makes the choices the strategy leaves open, and
writes out the format. All of it is built. The host's part, the
planner's use of these statistics, is in
[`../dg/STATISTICS.md`](../dg/STATISTICS.md).

In brief: `tbl_analyze` samples a table by runs of `_id`s, or a
table with a primary key by slots of its bytes in key order. It
computes PostgreSQL's statistics from the sample with
PostgreSQL's estimators. It writes them to catalog entries of
kind `STATS`. A map beside the Catalog holds them in memory for
the planner. Sizes, the `_id` limit and the probes are answered
live and are not stored.

### 9.1 The stack analyzes

**Decision: sm3 samples and estimates, and digres does not
implement the table access method's analyze callbacks**
(`scan_analyze_next_block`, `scan_analyze_next_tuple`). §7.1
gives that alternative.

- **Half the callback route must go anyway.** Its results go to
  `update_attstats`, which writes `pg_statistic`, and digres has
  no `pg_statistic`. §9.6's storage is needed on either route.
- **The sample's shape stays the stack's.** The measurements
  turned on the run length and the sparse-table rule of §9.4.
  Through the callbacks, PostgreSQL's block arithmetic would
  decide them, against principle 2.
- **sm3 is tested without a host** (principle 3). Each estimate
  is checked against a full scan of generated data.
- **The cost is a port.** `compute_scalar_stats` and its helpers
  are copied and adapted into sm3 (§9.5). An upstream fix to them
  is ported by hand, as every upstream fix is
  ([`PGFORK.md`](PGFORK.md#10-digres-how-the-fork-is-to-be-made)
  §10).

### 9.2 Sizes, and the unflushed rows

**Decision: a size is two numbers, never one.** sm1 answers, for
a key range of a store:

| Part | What it is | From |
| --- | --- | --- |
| `disk` | bytes in sorted files, compressed | RocksDB's `GetApproximateSizes`, files only |
| `mem` | bytes in the memtables, uncompressed | sm1's own count of the writes under the relid (`sm1/src/memcount.h`) |
| `raw` | `disk` before compression, when asked for | `disk` times the ratio of keys and values before compression to the blocks, over the files the range touches (`sm1::files_raw`) |

sm2 asks this of a relid's range, and sm3 of the heap and of each
index. The stack corrects neither part, and does not add them.

- **Why not the sum.** §6 measured the sum at 7.2x the flushed
  size for a table not yet flushed, and at 6.6x mid-burst. `disk`
  alone answers 0 for the same table. Each part is true of what
  it measures. Only the sum is wrong. So the stack reports the
  parts (principle 2), and the host decides what a memtable byte
  is worth.
- **What the host makes of them.** Bytes for the planner are
  `disk + mem × c`. `c` is the table's compression as last
  recorded: its heap `disk` over live rows times average row
  bytes, at most 1, and 1 when nothing was on disk at the last
  analyze (`smstore.c`). So a table never flushed costs its
  uncompressed size, which it occupies. A flushed table's rows in
  memory cost its own compression.
- **`raw` makes a flush no shrink.** A row counts in `raw + mem`
  near the same before and after a flush, and `c` is not needed.
  The host scales a table's rows by `raw + mem` now over the same
  at the analyze. Before `raw`, a table analyzed with nothing on
  disk had `c` 1, and a flush since read its rows at their
  compressed size: a table of 60,000 rows of a primary key and an
  `int8` planned as about 34,000. A file holds the keys of other
  ranges too, so the ratio is the files', not the range's own. An
  analyze records the heap's `raw`, `heap_raw`.
- **A column store table's `raw` is its delta store's alone.**
  Its row groups are compressed files, which compare with no
  memtable byte. So `tbl_size` gives their rows instead, as
  `sealed`, from the RG keys it reads for `disk`
  ([`COLSTORE.md`](COLSTORE.md#7-the-size-of-an-rg) §7).
- **`mem` is counted exactly for a relid** (§3.1). A range that
  is not whole relids, as the bisection of §9.4 asks, still gets
  RocksDB's sample.
- **A chained heap has more than one kind of key.** `tbl_size`
  adds `sm1::chain_approxsize`'s file bytes, older versions
  included, to `disk`. `mem` already counts them under the row's
  relid.
- **An index's size follows its kind.** A primary key adds 0,
  because its entries are the rows. A B-tree Index gives its
  pages' bytes (`sm2::idx_tree_size`).

### 9.3 The `_id` limit and the probes

- **`N`, the `_id` limit**, is the last value the table's `_id`
  sequence `sm3.id.<oid>` handed out, read without drawing one
  (`sm1::lastseq`). It is 0 for a table that never had a row, and
  `_id`s start at 1. A value lost to a crash, or drawn by a
  transaction that aborted, is an `_id` with no row. That costs
  the row count nothing, because §9.4 measures the live fraction
  over the same `1..N` it multiplies, gaps included. A table with
  a primary key draws no `_id`: its `N` is 0, its sample is by
  its bytes, and digres grows its row count with its bytes.
- **Probes** are §3.5's count: the sorted runs a point lookup of
  the store may visit. The heap and the indexes share it, because
  it is the store's. Level 0's files overlap, so each file is a
  probe. A lower level is one probe.

Sizes, `N` and probes are answered live on an open table and are
never stored. So they need no analyze.

### 9.4 The sample

`tbl_analyze(table, target)` wants `300 × target` rows, 30,000 at
PostgreSQL's default of 100. It reads through forward cursors on
the rows, in the caller's transaction, at its snapshot. The code
is `sm3/src/analyze/sample.cc`.

A table without a primary key is sampled so:

1. **Read a pilot.** Read `min(300, N)` single `_id`s, drawn
   uniformly from `1..N`, through a cursor of its own. It gives a
   live fraction `f0` and an average row bytes `w0`. It costs
   some 4 ms on ten million `_id`s (§6, experiment 4), and is not
   part of the sample.
2. **Set the run length.** `B = max(1, 512 / w0)`, at most `N`:
   the rows of 512 bytes at that width. `w0` is the stored row as
   sm2 encodes it, uncompressed. The runs are short so that the
   sample comes from many places. A run of 8 KB gave a table of
   3,000,000 rows about 60 runs, and a histogram of a column that
   follows the `_id`s had large gaps (`../ISSUE.md`, dg issue
   96).
3. **Set the run count.** `k = ⌈1.2 × 300 × target / (B × f0)⌉`.
   Dividing by `f0` is the sparse-table rule: a table with nine
   `_id`s in ten dead gets ten times the runs. The 1.2 is margin
   for the pilot's error. A pilot that finds nothing live counts
   as one live row in one more than it read, with `B = 1`.
4. **Apply the budget.** The runs cover at most `10 × 300 ×
   target` `_id`s, 300,000 at the default target, whatever the
   table's size. So `k` is capped at that over `B`. Nothing walks
   a larger table. A table emptied by deletes gives fewer rows
   than wanted, and the estimators take any sample size. A table
   no larger than the budget is read whole, as one run with no
   draw, even when fewer runs would give the rows wanted.
   The reservoir then draws from every row, so a column that
   follows the `_id`s is not estimated from a few runs.
   PostgreSQL reads a table under its sample whole too. The row
   count is then exact.
5. **Read the runs.** `1..N` is cut into `⌈N / B⌉` aligned slots
   of `B` `_id`s. **Floyd's algorithm** draws `k` of them without
   replacement and looks at no other slot, so the work is `O(k
   log k)` whatever `N` is. They are read in ascending order
   through one forward cursor, moved to each slot's first `_id`
   with `scan_seek`. A row the cursor returns past a slot is held
   for the next, so every seek is forward (principle 6).
6. **Draw more if short.** If the runs give fewer rows than
   wanted, draw more slots among those not read, as many as the
   live fraction so far says, while the budget lasts. Each round
   uses a cursor of its own.
7. **Count the rows.** The row count is the live rows found over
   the `_id`s the runs covered, times `N`.
8. **Keep a reservoir.** Algorithm R keeps a uniform `300 ×
   target` of the rows found, each with its `_id`. Every row in a
   run is read anyway, so Vitter's algorithm Z, which saves
   random draws by skipping rows, would save nothing.
9. **Sort.** The kept rows go back into `_id` order, for the
   correlation of §9.5.

A table with a primary key is sampled so:

1. **Cut it into slots** of 8 KB of its bytes, `tbl_size`'s disk
   and memtables together. A slot's rows are those between the
   keys at its two ends, `tbl_keys_at`: positions found by
   bisecting the key range with sm1's size estimates, to a data
   block or so, with no row read. The search stops at 4 KB. It
   also stops at one end of a block, which sm1 counts whole in
   however short a range, so that all the bytes stay in one half.
   Many blocks whose keys share a prefix look the same, as the
   rows of one tenant do. So the search takes a range of at most
   20 KB for a block only at its limit of 256 halvings. It keeps
   that block's bytes, and from then on stops at any such range
   of at most one and a half times as many. Until a halving
   splits the table, none is taken for a block: those go down the
   prefix that all its keys share.
2. **Read a pilot** of up to 30 slots, drawn by Floyd's
   algorithm. It gives the rows a slot.
3. **Apply the budget**: the same `10 × 300 × target` rows, in
   slots. A table the budget covers is read whole, by one scan
   that keeps every row in the reservoir's draw, and counted
   exactly.
4. **Draw more slots** until the rows read are five times the
   rows wanted, while the budget lasts. A slot cannot be made
   shorter than a data block, so the sample reads more slots to
   spread over the table. `more_slots()` cuts the slots left
   into equal parts, and draws one from each: slots drawn at
   random leave gaps in the histogram of a column that follows
   the key (dg issue 96). They are read through
   one forward cursor in key order, which seeks each slot's
   start.
5. **Count the rows.** The row count is the rows read per byte
   the slots span, by the same estimate, times the table's bytes.
   With no byte spanned, it is the rows a slot, times the slots.
   It is good to a few percent in sorted files, and to an order
   of magnitude in memtables.
6. **Sort.** The kept rows go into key order, the rows' own, for
   the correlation of §9.5.

**The rows read are the caller's snapshot.** The cursors see what
the caller's transaction sees, its own writes among them. So a
table loaded and analyzed in one transaction is analyzed loaded.

**Under SERIALIZABLE the runs leave SIREADs**, as any scan does
(XCTMGR.md), and a writer into a run makes an rw-edge to the
analyze. PostgreSQL's `ANALYZE` takes no predicate locks. This is
accepted, because only the host launches an analyze, and the host
can run it at READ COMMITTED. If an analyze inside a serializable
transaction is wanted, the fix is a cursor that records no
SIREAD: a new sm1 flag, justified because statistics are
approximate (principle 4).

### 9.5 The estimators

**They are ported from PostgreSQL 18.6's `analyze.c`**, not
reinvented, so the numbers mean what the selectivity code assumes
(§3.4). The code is `sm3/src/analyze/estimate.cc`. For each
column, and for each expression of an expression index, the
routine is `compute_scalar_stats`, with `analyze_mcv_list`. It
gives all six statistics.

It is the only routine ported. Every type sm2 has today has an
order, a key encoding. So `compute_distinct_stats`, for equality
without order, and `compute_trivial_stats`, for neither, have no
case yet. Each comes with the first type that needs it. The
analyze routines for arrays, ranges and tsvectors are not ported
either, and §3.4 gives the cost.

**Equality and order are the column's key encoding**, compared
with `memcmp`. `cmp` takes no collation, and `key_encode` does.
Its bytes order as the type does under the collation, and are
equal where PostgreSQL calls the values equal, a
non-deterministic collation included
([`sm2/TYPE.md`](sm2/TYPE.md#3-the-types) §3). So each
sampled value is encoded once, and the port sorts and groups the
keys.

- **Sort by key, then by place in the sample.** Equal values come
  together, so PostgreSQL's `tupnoLink` is not needed.
- **The catalog keeps the datum, not its key.** A common value or
  a histogram bound is a datum, since a key under a
  non-deterministic collation keeps no datum. Within an equal
  group, the first datum seen is kept.
- **A datum out of line is never fetched.** It counts as too wide
  to sort, and as wide as its TOAST pointer says, plus 4.

**These carry over unchanged:**

- the distinct estimator, Haas and Stokes' `Duj1`, and the rule
  that stores a distinct count as a negated multiplier of total
  rows above 10% of them;
- which values are common enough to list;
- histogram bounds over the rest, target + 1 of them;
- the correlation of each column's order with the sample's order;
- `WIDTH_THRESHOLD`: a value over 1 KB counts as distinct and
  stays out of the lists.

A column's own statistics target is not here: one target a call.

**Expressions and predicates.** For an index with an eval, each
sampled row goes to the catalog's evaluator (`index_eval_fn`), on
the analyzing thread. What the evaluator reads is fetched first,
if out of line. The evaluator gives whether the row belongs to
the index, and each expression's value. An expression's values
get the six statistics. For a partial index, the expressions are
over the rows that belong, and the fraction of sampled rows that
belong is recorded beside them. An index's entries are then
estimated, not counted: live rows times that fraction. With no
evaluator in the catalog, the analyze fails with
`SM_ERR_INVALID`.

### 9.6 What is recorded

**A table has one catalog entry of kind `STATS`, value 10, and
one more for each statistic.** They are outside the `TABLE` entry
and its DDL (§3.6). The key after the kind is (table oid, index
oid, n):

| Key | Entry |
| --- | --- |
| (t, 0, 0) | the table's own |
| (t, 0, attnum + 1) | a column's, the attnum 0-based |
| (t, index oid, place + 1) | an index expression's |

So a table's entries are together, its own first. Each value is
parts. A part is an sm2 tuple under a fixed schema, with its
length as a varint, as in every catalog value (CATALOG.md):

```
the table's entry     = table | index × nindex
a statistic's entry   = statistic | mcv × nmcv | bound × nbound
```

| Part | Fields |
| --- | --- |
| table | format `int4`, target `int4`, run length `int4`, rows sampled `int8`, `_id` limit `int8`, live rows `float8`, heap disk `int8`, heap mem `int8`, average row bytes `int4`, nindex `int4`, nstat `int4` |
| index | index oid `int8`, disk `int8`, mem `int8`, entries `float8`, fraction that belongs `float4` |
| statistic | index oid `int8` or null, position `int4`, null fraction `float4`, width `int4`, distinct `float4`, correlation `float4` or null, nmcv `int4`, nbound `int4` |
| mcv | value, frequency `float4` |
| bound | value |

- **Why an entry a statistic, not one a table.** An sm1 value is
  at most 64 MB (`sm1::max_datalen`). A statistic keeps up to
  `target` common values and `target + 1` bounds of up to 1 KB
  each: some 200 KB a column at the default target, and 20 MB at
  the largest, 10,000. One entry a table would not hold a wide
  table, nor three columns at that target, and its analyze would
  fail. An entry a statistic holds the largest with room to
  spare, and lets one column be analyzed alone later.
- **A statistic is a column's or an expression's.** A null index
  oid makes `position` the column's attnum. An index oid makes it
  the expression's place among that index's key columns. The two
  share one schema, because they carry the same six things.
- **A value has the type of what it describes**, in sm2's
  encoding of it: its bytes as `sm2::datum_bytes` gives them. So
  the schema of an `mcv` or a `bound` part is built from the
  definition at read time. A value is read by the definition it
  was written under. That holds because `ALTER COLUMN TYPE`
  erases the column's entry (§9.7), and an index's expressions
  are fixed when it is made.
- **Sizes are kept as recorded**, `disk` and `mem` apart. So the
  host has the compression of §9.2 and the growth since (§3.2)
  from one entry.
- **`run length`** is `B`, or the rows a slot in a table with a
  primary key. **`rows sampled`** is the rows the reservoir kept.
- **The format field** starts at 1. The kind's value is on disk
  and frozen with the rest. The field versions the parts'
  schemas.

The format is declared in `include/sm_stats.h`, and `sm3.h` names
it `stats_t`. sm3 reads and writes it: unlike an index's eval, it
is no blob to sm3. The codec is in `sm3/src/catalog/blob.cc`, and
the puts and the load in `sm3/src/catalog/ddl.cc`.

### 9.7 Writing, reading, and DDL

**Statistics are written in the caller's transaction.** So they
commit, roll back and survive a crash with it, with no undo of
sm3's own.

- **Locks.** `tbl_analyze` runs on a table opened IS, the
  table-oid lock of a reader. It blocks no reader, no writer and
  no index build, and DDL waits for it, so the definition does
  not change while it samples. Before sampling, it takes
  `catkv_lock` X on the table's own `STATS` key. So two analyzes
  of one table queue, rather than both sampling and one losing at
  commit. At REPEATABLE READ and above the second then fails on
  the first's newer version, which is retryable. The host's
  analyze runs at READ COMMITTED.
- **An interrupt stops it.** Each loop over rows, slots or draws
  polls `sm_should_stop()`, and the analyze fails with
  `SM_ERR_INTERRUPTED`. It writes nothing before its end, so the
  caller can call it again. `analyze_sort()` merges sorted
  pieces, as `std::sort` cannot be stopped. Its buffer holds the
  shorter run of a merge, so half the items at most.
- **`tbl_tryanalyze` does not wait.** It returns 1, having
  sampled and recorded nothing, if another transaction's analyze
  holds that lock. SQL's `ANALYZE (SKIP_LOCKED)` asks so.
- **A temporary table has no statistics yet.** The analyze fails
  with `SM_ERR_INVALID`, and `cat_get_stats` gives none.
- **Publishing is after commit.** The commit swaps the map entry,
  from table oid to `std::shared_ptr<const stats_t>` (§3.6).
  Until then a planner reads the old ones, a stale read, which is
  allowed. A crash between the two loses nothing, because the map
  is rebuilt from store 0.
- **Reading is lazy, and never through sm1 at plan time.**
  `cat_get_stats` gives the transaction's own, then the map's.
  Only the first call for a table reads store 0, in a READ
  COMMITTED transaction of the Catalog's own, so the caller's
  takes no lock and records no SIREAD (§3.6). The map remembers a
  table never analyzed as such. What is loaded under a definition
  the transaction changed stays out of the map, as that
  definition may abort.
- **A table never analyzed** has no entry. The host plans it as
  PostgreSQL plans `reltuples` -1.

**What DDL does.** A stale statistic is a worse plan, and never a
wrong answer:

| DDL | Its statistics |
| --- | --- |
| `DROP TABLE` | every entry it may have is erased with the table's others, and its map entry dropped after commit |
| `DROP INDEX`, `DROP COLUMN` | the index's expressions' entries, or the column's, are erased with it; the table's own entry stays, and a reader skips its part for an index gone |
| `ADD COLUMN`, `CREATE INDEX` | none until the next analyze; the planner's defaults meanwhile |
| `ALTER COLUMN TYPE` | the column's entries are erased; the table's in memory are forgotten at commit and loaded again, and its transaction reads none |
| `TRUNCATE` | left, as PostgreSQL leaves `pg_statistic` |

Dropping a column or an index erases only that one's entries,
never the table's own, which `tbl_analyze` locks. DDL holds the
table-oid lock X, so no analyze writes meanwhile. An analyze
writes each entry the definition allows, or erases it if it has
no statistic for it. It reads each as of the newest commit under
its lock, so it needs no scan. `DROP TABLE` erases them the same
way. An attnum is never reused, nor is an index oid (CATALOG.md).
So an index part left behind is never read as another's.

**After a `TRUNCATE`.** §3.6 asks for a choice of floor on rows.
**Decision: a heap of 0 bytes, `disk` and `mem` both, whose
sample reads no row, is not analyzed**, and keeps the statistics
it had. The host plans it as PostgreSQL plans a truncated table,
`reltuples` -1 and its ten-page guess, not as empty. Only a new
store is 0 bytes: a table emptied by `DELETE` keeps its
tombstones until compaction, and is planned from its statistics.
The bytes in sorted files are an estimate, so mid-flush a heap
with rows may read 0. The sample then has the last word: rows
read are recorded, whatever the bytes. This needs nothing of the
truncate itself.

### 9.8 The calls

| Level | Call | Gives |
| --- | --- | --- |
| sm1 | `approxsize(store, lo, hi, disk, mem)` | §9.2's two parts for a key range |
| sm1 | `lastseq(name, out)` | a sequence's last value, drawing none |
| sm1 | `probes(store, out)` | §9.3's probe count |
| sm2 | `relid_size(session, store, relid, disk, mem, old)`, the same by a rel's relid; `idx_tree_size` for a tree | §9.2 |
| sm2, sm3 | `rel_keys_at`, `rel_range_size`, `rel_scan_seek_key`; `tbl_keys_at`, `tbl_range_size`, `tbl_scan_seek_key` | §9.4's slots: the keys at fractions of a table's bytes, a range's bytes, a seek forward by key |
| sm3 | `tbl_size`, `tbl_idx_size`, `tbl_id_limit`, `tbl_probes` | live, on an open table |
| sm3 | `tbl_analyze(table, target)`, `tbl_tryanalyze` | §9.4 to §9.7 |
| sm3 | `cat_put_stats(session, table oid, stats)` | records a `stats_t` in the session's transaction, published at its commit |
| sm3 | `cat_get_stats(session, table oid, out)` | §9.7's read; null if never analyzed |
| top | `sm_tbl_analyze`, `sm_tbl_tryanalyze`, `sm_tbl_stats` | the same, in `include/sm.h`; `sm_tbl_stats` hands out `cat_get_stats`'s object itself, `stats_t` being the root's `sm_stats_t` |
| top | `sm_tbl_size`, `sm_tbl_idx_size`, `sm_tbl_rowno_limit`, `sm_tbl_probes` | the four live calls |
| top | `sm_tbl_keys_at`, `sm_row_scan_seek_key` | for digres's TABLESAMPLE |
| top | `sm_datum_of_bytes` | a kept value as a datum |
| `rel` | `analyze`, `stats` | testing |

A statistic's `position` is a column's attnum 0-based, as sm3's
positions are everywhere.

### 9.9 Tests

Paths are relative to each level.

| Test | What it proves |
| --- | --- |
| `sm1/test/test_stats.cc` | `disk` and `mem` follow a load before and after a flush; probes rise with level-0 files and fall after compaction |
| `sm3/test/test_sample.cc` | Floyd's draws; the row count against a full count, dense and sparse; a small table read whole, with no draw of its slots; an emptied table read no further than the budget; a table with a primary key sampled by slots |
| `sm3/test/test_estimate.cc` | each statistic against known truth on uniform, skewed, clustered and mostly-null data; text under a non-deterministic collation groups as it compares; `tbl_analyze` end to end, with an evaluator |
| `sm3/test/test_analyze_stop.cc` | an analyze stops for an interrupt at any of its polls, on both storages, and records nothing; its sort orders as `std::sort` |
| `sm3/test/test_stats.cc` | statistics survive a restart; an aborted analyze leaves the old; a planner holding one is unaffected by the next publish; an entry is loaded on first use and not at startup; §9.7's DDL table |
| `rel/test/test_stats.rel` | a script analyzes a table with a partial and an expression index, and prints what it expects |
