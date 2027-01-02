# DISTQUERY: a query on many workers, in slices

This is a plan for distributed query execution. Its remote
exchange and worker slices are not built (local `fx` with spill
files in `sm0`, hash aggregation and hash joins are built; see
[`FX_DESIGN.md`](FX_DESIGN.md)). It extends
[`FX_PLAN.md`](FX_PLAN.md): its terms (primary, worker, ring,
fragment, placement hash) keep their meanings here. It answers
that plan's open question of a join of two large tables. The
choices marked "for review" in section 13 are not yet decided.

## 1. Terms

| Term | Meaning |
| --- | --- |
| executor | the code that takes a plan tree, runs it, and returns its rows |
| plan tree | a tree of nodes: scan, hash join, aggregation, exchange |
| node | one operation of a plan tree; it pulls batches from its inputs and returns batches |
| batch | up to 10,000 rows (`FX_BATCH_MAX`), as one ty vector a column, with its flags (`../ty/include/ty_vec.h`) |
| exchange | a node that moves batches between processes; it has a send half and a receive half |
| slice | a subtree of the plan tree with no exchange inside it; exchanges separate slices |
| slice instance | one copy of a slice, run by one worker or by the primary |
| stream | the batches that one send half sends to one receive half |
| end of stream (EOS) | the last message of a stream: the sender has no more rows |
| delta store | the rows of a column store table not yet sealed into an RG; they are in RocksDB, on the primary |

Names in the diagrams: `X<w>.<s>` is node `X` of slice `s`, on
worker `w`. Worker 0 is the primary.

## 2. The executor

The executor takes a plan tree, runs it, and returns its
result. Each node pulls batches from its inputs, until each
input gives EOS. A node returns a batch, or EOS.

| Node | Child nodes | What it does |
| --- | --- | --- |
| scan (`SC`) | none; it reads a list of RGs | decodes the RGs' CGs to vectors, marks the dead rows, runs the filter and the projection (a ty program) |
| delta scan (`SD`) | none; it reads the delta store | the same, on the rows of the delta store, on the primary |
| hash join (`HJ`) | 2: build, then probe | reads the build input to its EOS into a hash table, then probes the table with each batch of the probe input |
| aggregation (`AG`) | 1 | partial, or final, or both |
| exchange send (`GS`, `RS`, `BS`) | 1 | pulls batches from its child, and sends them to the receive halves |
| exchange receive (`GR`, `RR`, `BR`) | none; it reads streams | returns the batches of its streams, until EOS on every stream |

Each slice instance runs as a pull tree of its own: its root is
a send half, or the plan's root on the primary. Its leaves are
scans and receive halves.

## 3. Slices

A parallel query splits the plan tree into slices, and runs each
slice on several workers at once. Exchanges separate the slices:
a send half is the root of the slice below, and its receive half
is a leaf of the slice above.

The scan of a table splits by RG. The primary knows each RG of
the table its snapshot sees. With 1,000 RGs and 4 workers, each
worker scans about 250 RGs: the RGs whose placement hash its
node owns ([`FX_PLAN.md`](FX_PLAN.md#3-decisions) section 3).
So a worker scans the RGs in its own cache. The count is even
only when the ring is.

A slice instance runs in a thread of its own. Section 6 says
why.

## 4. Exchanges

| Kind | Senders to receivers | Where a row goes |
| --- | --- | --- |
| gather (`GS`, `GR`) | N to 1 | to the one receiver, mostly the primary |
| redistribute (`RS`, `RR`) | N to M | to receiver `hash(key) mod M` |
| broadcast (`BS`, `BR`) | N to M | to every receiver |

The rules of an exchange:

1. A sender sends each batch to its receivers. A redistribute
   splits a batch into one batch a receiver, by the hash of its
   key columns.
2. When its child gives EOS, the sender sends EOS on each of its
   streams.
3. A receiver gives EOS to its parent after it has EOS from every
   sender.
4. A stream has a bounded buffer. A sender waits while the
   receiver's buffer is full: this is back pressure.

## 5. The example, completed: a hash join on 4 workers

```sql
SELECT a.x, b.y
FROM a JOIN b ON a.k = b.k
WHERE b.z < 10;
```

`HJ(Scan a, Scan b)`. Both tables are large, so both are
redistributed by the join key, and `b` is the build side. The
plan has four slices and three exchanges:

```
slice 0 (primary)                  GR0.0
                    +----------+-----+-----+----------+
                    |          |           |          |
slice 1           GS1.1      GS2.1       GS3.1      GS4.1
(w1 to w4)          |          |           |          |
                  HJ1.1      HJ2.1       HJ3.1      HJ4.1
                  /   \      /   \       /   \      /   \
             RRb1.1 RRa1.1 RRb2.1 RRa2.1 RRb3.1 RRa3.1 RRb4.1 RRa4.1
                ^      ^
                |      |   each RRb receives from all 5 RSb,
                |      |   each RRa from all 5 RSa
slice 2      RSb0.2  RSb1.2  RSb2.2  RSb3.2  RSb4.2   by hash(b.k)
(primary,      |       |       |       |       |
 w1 to w4)   SDb0.2  SCb1.2  SCb2.2  SCb3.2  SCb4.2   z < 10
slice 3      RSa0.3  RSa1.3  RSa2.3  RSa3.3  RSa4.3   by hash(a.k)
(primary,      |       |       |       |       |
 w1 to w4)   SDa0.3  SCa1.3  SCa2.3  SCa3.3  SCa4.3
```

| Exchange | Kind | Senders | Receivers | Streams |
| --- | --- | --- | --- | --- |
| b to the join | redistribute by `b.k` | 5: `RSb0.2` to `RSb4.2` | 4: `RRb1.1` to `RRb4.1` | 20 |
| a to the join | redistribute by `a.k` | 5: `RSa0.3` to `RSa4.3` | 4: `RRa1.1` to `RRa4.1` | 20 |
| the join to the primary | gather | 4: `GS1.1` to `GS4.1` | 1: `GR0.0` | 4 |

What the design adds to the first sketch:

- **The send half is in the slice below; the receive half in the
  slice above.** `EX1.1` of the sketch is two receive halves,
  one an input of the join, and five send halves under them.
- **Each scan is a slice of its own.** The sketch put both scans
  under one exchange. Section 6 shows that this deadlocks.
- **The primary is a sender of each scan slice.** The rows of
  `a`'s and `b`'s delta stores are only in the primary's
  RocksDB, and must join too. `SDb0.2` and `SDa0.3` scan them,
  and send their rows by the same hash.
- **The top exchange is a gather to the primary.** `GR0.0` is
  the columnar node in PostgreSQL's plan
  ([`FX_PLAN.md`](FX_PLAN.md#3-decisions) section 3): the nodes
  above it are PostgreSQL's.

How the query runs:

1. **Plan and cut**: the primary plans the query, and cuts the
   columnar subtree into slices at its exchanges.
2. **Read the snapshot**: the primary lists the RGs of `a` and
   `b` its snapshot sees, prunes them by their zonemaps, and
   builds each RG's dead-row bitmap.
3. **Assign the RGs**: each RG goes to the scan instance of the
   worker that owns its placement hash.
4. **Send the slices**: the primary sends each worker its slice
   instances, as text: the plan of the slice, the RG keys and
   bitmaps of its scans, and the addresses of its streams.
5. **Start the receivers first**: each worker starts its
   instances. A receive half is ready before a send half can
   connect to it.
6. **Scan and send**: the instances of slices 2 and 3 scan their
   RGs, filter, and send each row to worker `hash(k) mod 4`. The
   primary scans the delta stores and sends in the same way.
7. **Build**: each `HJ` reads its `RRb` until EOS from all 5
   senders, into a hash table.
8. **Probe**: each `HJ` then reads its `RRa`, and sends the rows
   that match to `GS`.
9. **Gather**: `GR0.0` returns the batches from the 4 workers
   to PostgreSQL's plan, until EOS from all 4.
10. **Fail on any error**: an instance that fails tells the
    primary. The primary cancels every instance, and the
    statement fails (section 11).

## 6. Why each scan is a slice of its own

A hash join reads its build input to EOS before it reads one row
of its probe input. If one thread runs both scans of a worker,
the query can stop forever:

1. The thread sends batches of `a` and of `b`, in turn.
2. `HJ` reads only `b`. The buffers of `a`'s streams fill.
3. The thread waits to send a batch of `a`.
4. So it never sends the rest of `b`, nor its EOS.
5. `HJ` waits for `b`'s EOS. No thread can go on.

With each scan in its own slice, and each slice instance in its
own thread, step 3 stops only the scan of `a`. The scan of `b`
goes on to its EOS, the build ends, and the probe drains `a`.

The rule: when a node reads one input to its EOS before the
other, its two inputs come from different slices. Rows of one
slice instance that wait for its other output go to a spill
file (section 12), not to a blocked thread.

## 7. How a join chooses its exchanges

| Option | What moves | Slices | When |
| --- | --- | --- | --- |
| redistribute both sides | all of `a` and all of `b`, once | 4, as in section 5 | both sides large |
| broadcast the build side | `b` to every worker; `a` stays where it is scanned | 3: the probe scan and `HJ` are one slice | `b` is small: N times `b` is less than `a` plus `b` |
| gather both to the primary | all of `a` and all of `b` | the join runs in PostgreSQL | few rows pass the scans |

With a broadcast, the probe side needs no exchange: each worker
joins the RGs of `a` it scans with all of `b`.

```
slice 0 (primary)               GR0.0
                    +---------+---+---+---------+
slice 1           GS1.1     GS2.1   GS3.1     GS4.1
(w1 to w4)        HJ1.1     HJ2.1   HJ3.1     HJ4.1
                  /   \
             BRb1.1  SCa1.1        (the delta of a: see section 9)
                ^
slice 2      BSb0.2  BSb1.2  ...  BSb4.2
             SDb0.2  SCb1.2  ...  SCb4.2
```

No join is co-located: an RG is placed by its own hash, not by a
key, so no two tables agree on where a key's rows are.

## 8. Aggregation above a join

```sql
SELECT b.y, sum(a.x) FROM a JOIN b ON a.k = b.k GROUP BY b.y;
```

| Option | Plan above `HJ` | When |
| --- | --- | --- |
| two phases on the primary | `AG` partial in slice 1, gather, `AG` final on the primary | few groups |
| redistribute by the group key | `AG` partial in slice 1, redistribute by `b.y`, `AG` final on each worker, gather | many groups |

The partial states and their merge are those of
[`FX_PLAN.md`](FX_PLAN.md#6-the-steps) section 6's partial
aggregation step.

## 9. The delta store, and tables of rows

The primary holds the only copy of the rows not sealed in an RG.
So:

- **A column store table**: the primary runs one instance of
  each scan slice, over the table's delta store. It sends its
  rows like any other instance.
- **With a broadcast, the delta of the probe side** has no
  exchange to go through. The primary sends it by a redistribute
  of its own to the join's instances, or broadcasts the build
  side to itself too and joins the delta on the primary. For
  review in section 13.
- **A table of rows** (not a column store table): the primary
  scans all of it, as the only sender of its slice. A small one
  is broadcast; a large one is redistributed.

## 10. The hash of a join key

A redistribute is correct only if two keys that are equal in SQL
go to the same receiver. So:

- **One hash function for each type, in ty.** Each worker and the
  primary run the same code.
- **Equal values hash the same.** `numeric` 1.0 and 1.00;
  `float8` 0 and -0, and each NaN; `text` under a
  nondeterministic collation, by its sort key.
- **A join across two types** (`int4 = int8`): both sides are
  cast to one type before the hash.
- **A NULL key never matches.** An inner join drops it at the
  sender. An outer join sends it to receiver 0, which emits it
  without a match.

## 11. Failure

A scan fragment of [`FX_PLAN.md`](FX_PLAN.md) can run again on
the RG's new owner, as it holds no state. A slice with a receive
half cannot: its senders have already sent rows to it, and do not
keep them.

| Option | On a failed worker | Cost |
| --- | --- | --- |
| A. Fail the statement; the primary runs it again once | every instance is cancelled; the statement restarts on the new ring | the work done is lost |
| B. Restart the failed instance only | each sender keeps what it sent, so it can send again | memory or disk on every sender; receivers must drop the rows they already had |

Recommendation: A. A query only reads, so to run it again is
safe. A scan-only fragment keeps FX_PLAN's retry on the new
owner.

## 12. Spill storage

An operator that has more rows than its memory budget writes
them to a spill file. sm0 gives the spill file; fx decides what
to write, and when.

| Spill | Written | Read |
| --- | --- | --- |
| a sort | runs, each in order | once, by the merge |
| a hash join too large for memory | one file a partition of the key's hash | once, a partition at a time |
| a hash aggregation with too many groups | one file a partition of the group key's hash | once, a partition at a time |
| an exchange whose receiver is slow (section 6) | batches, in order | once, in order |

Each spill file is written once, at its end, then read once, in
order, then deleted. That is the run file of sm0's sort
(`../sm/SORT.md` section 1.7).

**sm0 gives the spill file:**

- **Create** it in a directory that the caller names.
- **Append** bytes to it, through a buffer.
- **Read** it back once, in order, with a prefetch.
- **Delete** it, at its last read or at its close.
- It is a virtual fd (`../sm/sm0/VFD.md`), under the process's
  one ceiling of real fds.
- It has no pages, no random access, no sync and no recovery: a
  crash loses the query anyway.
- It is taken out of the run file of `sort_t`, so the sort and
  fx use one implementation.

**Not sm1.** A worker has no sm1 and no RocksDB
([`FX_PLAN.md`](FX_PLAN.md#3-decisions) section 3). A spill
through RocksDB would also write each byte again in its WAL, its
memtable and its compactions, for data that is read once.

**fx owns the rest:**

- **The form of a batch on disk**: its vectors and their flags.
  sm0 stores bytes, and knows nothing of ty.
- **When to spill**: a memory budget for each query, which its
  operators share. The fullest operator spills when the total
  passes the budget, as sort's `manual_spill` lets the Bulk Load
  do (`../sm/SORT.md` section 1.9).
- **How to spill**: a hash join or a hash aggregation splits its
  rows into partitions by hash, writes each partition that does
  not fit to its own file, and reads them back one at a time
  (Grace hash join).

**Where the files go:**

- **On a worker**: in a directory of their own, on a real disk,
  with a quota of their own. They are not in the directory of
  the CG cache, so a spill cannot evict CGs.
- **On the primary**: in a directory of the home, as the sort's
  runs are.
- **Their names** carry the process id, as the sort's runs do.
  A worker that starts deletes what an old process left.

## 13. For review, and open questions

Decided:

1. **A thread for each slice instance**, in one worker process.
   The deadlock of section 6 needs only that each instance can
   wait alone, and a thread gives that with no scheduler of our
   own.
   - Rejected: a process for each instance, which costs more.
   - Rejected: C++20 coroutines, many instances on one thread.
     C++20 has no standard task type or scheduler, a frame is a
     heap allocation, and a suspended coroutine has no stack to
     debug. They are worth it only if the count of threads a
     worker runs becomes a cost.

For review:

1. **The probe side's delta under a broadcast** (section 9):
   redistribute it to the join's instances, or join it on the
   primary.
2. **A hash table that does not fit in memory**: fail the
   statement with an error that names the limit, or spill to
   disk (section 12). With sm0's spill file, what is left is
   fx's partitioning. Simplicity says fail first, and spill
   later.

Open questions:

1. **The streams on the wire.** A redistribute of 4 senders to 4
   receivers is 16 streams; of 100 to 100, 10,000. One
   connection for each pair of processes, with the streams
   multiplexed on it, keeps the count down.
2. **The plan of a slice on the wire**: the text of a tree
   ([`FX_DESIGN.md`](FX_DESIGN.md#7-the-text-of-a-plan) section
   7) has scans, joins and aggregates. What is left is a source
   that is an exchange, and where the results go.
3. **Skew**: one hot key sends most rows to one worker.
4. **How many workers a slice gets**: one a ring node for the
   scans, by placement; the join's slice could take fewer.
5. **Where the plan is cut**: in dg, after PostgreSQL's planner,
   on the columnar subtree, with a cost of the bytes each
   exchange moves.
