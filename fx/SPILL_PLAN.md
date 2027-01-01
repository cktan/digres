# SPILL_PLAN: grouped aggregation past the memory limit

This is the design of the spill, merged into `main`. It closes
dg issue 31 ([`../ISSUE.md`](../ISSUE.md)): a `GROUP BY` whose
groups pass `memory_limit` used to fail with `FX_ERR_LIMIT`.
Where the code differs from the first plan, the text below says
what the code does. The files are `src/fx_spill.{h,cc}`,
`src/fx_group.cc`, `src/fx_exec.cc`, and `test/test_spill.cc`.

The plan uses the algorithm and the code of the hash
aggregation in the author's `hop` project (`src/hashagg.c`,
`src/spill.c`, `src/rfile.c`). The author owns hop, so its code
may be copied. The table stays fx's own, which follows DuckDB
([`FX_DESIGN.md`](FX_DESIGN.md), "Groups").

What is taken from hop, and changed to fit fx's batches:

- The bucket routing of `spill.c`, and the write buffer of
  `rfile.c`. They are now in sm0 (`sm0_spill.h`, `sm0_rfile.h`,
  [`../sm/RFILE.md`](../sm/RFILE.md)), and fx uses them as they
  are, in raw mode (section 5).
- The driver of the levels (`start_subhagg` and `hagg_finalize`):
  emit, free, then a child on each file. Its stack is `fx_next`'s
  child execution, and not an iterator with a stack.

What is not taken:

- `hagg_feed` and its callbacks: they work on one record. fx
  works on a batch.
- `chtab` and the atom chains: fx's table is its own.
- `komihash.h` and `sse2neon.h`: they are other authors' code.
  fx has its hash.

A file that has code from hop says so in its header, with the
notice of fx's files.

## 1. The algorithm

1. The table of groups fills until the limit.
2. A row whose group is in the table goes on aggregating.
3. A row whose group is not in the table, once the table is
   full, goes to one of 16 spill files, by bits of its hash.
4. When the input ends, fx gives the groups of the table, and
   frees the table.
5. For each spill file, fx runs the same aggregation again on
   the rows of the file, with a new hash seed. This is a level
   deeper. That run can spill too.

One fact makes it simple. The table never removes a group, and
once it is full it stays full. So every group is wholly in one
place: all its rows are in the table, or all are in one file, in
input order. There is no partial state, no combine step, and a
result equals the result of one pass without a limit.

## 2. Why this and not DuckDB's

DuckDB 2.0.1 writes partial states of radix partitions, and
combines them in a table for each partition. Its code cannot be
linked: it needs 279 headers on `DataChunk`, `Vector` and the
buffer manager.

| Part | hop's algorithm | DuckDB's |
| --- | --- | --- |
| A row on disk | the input values it needs | the whole row, the 24-byte cells included |
| Combine of states | none | needed, for each aggregate |
| Order of float ties | as one pass | as the partials were made |
| Repartition, abandon cycles | none | needed |
| Duplicates of a group not in memory | all written | pre-combined in each cycle |

The last row is the cost of this plan: many rows of a few
groups that are not in memory are all written. A table that
holds the groups of a skewed key keeps the hot groups, as the
first rows to come make them.

## 3. What is written

A spill record is one row of the batch, after the filter, as
fixed-width bytes:

    [null bits][each key column][each aggregate column]

- The columns are the plan's key columns and the columns its
  aggregates read, each once. A column that is both a key and
  an aggregate's input is written once.
- The null bits are 1 for null, one bit for each column,
  rounded up to bytes. A null value has zero bytes.
- The hash is not written. Each level hashes the keys again,
  with its own seed (section 6).
- For `x, count(*), count(x), sum(x), min(x), max(x)` the record
  is one byte and 4 bytes: 5 bytes. A record of the row-based
  DuckDB design for the same plan is about 136.

## 4. The table: what changes

`fx_group_table_t` changes in three places:

1. **`find_or_create` does not fail at the limit.** Before this
   change it returned -1 with `FX_ERR_LIMIT` before taking a
   block or a bigger table. It now sets `m_full` and does not
   make the group. The flag stays set.
2. **It gives the rows that have no group.** Besides `addr`,
   it fills a list of the rows it could not place. A row is in
   the list if its group is not in the table and the table is
   full. The rows of the list are not accumulated.
3. **A seed.** The whole hash of a row goes through the
   Murmur finalizer once more, with the seed of the level
   mixed in: `mix64(hash ^ seed)`. Level 0 has seed 0, and its
   hash is the hash of before.

A row gets its group, or goes to the list. The table never has
a group whose first row went to the list: after the flag is
set, no group is made.

The in-memory path pays for one test of the flag, and the list
is empty.

## 5. The spill files

The files are sm0's row files in raw mode, and the 16 files of a
level are an sm0 spill ([`../sm/RFILE.md`](../sm/RFILE.md)). The
plan gets an optional `fx_spill_t`, which says where they go:

| Field | What it is |
| --- | --- |
| `dir` | the directory of the files; fx makes it if it is not there; empty for no spill |
| `prefix` | a name the files start with |
| `grow(ctx, bytes)` | optional: called before a file grows; nonzero refuses |
| `gone(ctx, path, bytes)` | optional: a file was deleted, with its size, for a log |

- A refusal of `grow` and any failure of a file give
  `FX_ERR_SPILL`. `FX_ERR_SPILL` follows `FX_ERR_LIMIT`. The host
  keeps its own message, as a source does.
- The host stops a plan by the `check` of its `cancel`, an
  `fx_cancel_t`, with a spill or with none. That gives
  `FX_ERR_INTERRUPTED`.
- A file is raw: the row's bytes and no header. The rows are of
  fixed width, so fx finds a row's end by its layout, and the
  hash is not stored: a child level hashes the keys again with
  its seed. The bucket of a row is its hash bits 32 to 35, and
  fx gives the spill that number as the hash.
- fx copies the rows a column at a time. The aggregation packs up
  to 256 rows (`FX_SPILL_PACK`), and then gives each row to its
  file. The reader takes all the whole rows in the read buffer.
  The join packs its rows one by one, as its loop sends some to
  a file and keeps the others.
- A file's buffer is 64 KB, for each of the 16 files. These 1 MB
  are not in the limit. A read buffer is the same.
- fx deletes each file it made: when a child has read it, and
  at `fx_close` for all that are left, as an error unwinds too.
  The files of a plan and its children share one sm0 registry.
- With no `dir`, a full table fails with `FX_ERR_LIMIT`, as it
  did before.

In dg the directory is PostgreSQL's temporary directory
(`base/pgsql_tmp`). The files are named `pgsql_tmp-<pid>-...`, so
a restart removes any that a crash left. The hooks keep
`temp_file_limit` and `log_temp_files` (`temp_files_grow` and
`temp_files_gone` in `fd.c`), and `check` is
`CHECK_FOR_INTERRUPTS`. The files go through sm's virtual files
(`sm_vfd.h`), as before. This is a thin glue in `fx_scan.c`.

## 6. The levels

A level is one aggregation over a source: the plan's source at
level 0, a spill file at each level below.

1. **Which file.** A row's file is bits 32 to 35 of its hash. The
   index of the table is the low bits, and the salt the upper 16
   bits, so these are free.
2. **The seed.** Level `k` has seed `k * C`, with `C` an odd
   64-bit constant. Rows that shared a file at level `k` hash
   apart at level `k + 1`.
3. **Run a level.** Pull batches, filter, make groups, and write
   the rows of the list to their files (section 3).
4. **Emit.** When the source ends, `fx_next` gives the groups of
   the table, 10,000 in a batch, as now.
5. **Free.** After the last group is given, free the table, and
   close the writes of the 16 files.
6. **Go down.** For each file, in order, open a child execution
   of the same plan over the records of the file, one level
   deeper. The child deletes the file when it has read it, before
   its own children run. `fx_next` gives the child's results
   until it ends, then closes it.
7. **The child's plan.** Its columns are the record's columns,
   its keys and aggregates are the same ones with new column
   numbers, and it has no filter. Its memory limit and its
   `fx_spill_t` are the parent's. Its source reads records,
   10,000 at a time, and makes flat columns and flags.
8. **Limits on depth.** If a level makes no group and has rows,
   fail with `FX_ERR_LIMIT`: the limit holds no group. If the
   level is 10, fail the same way, as hop does.

A group at each level is wholly in that level's table or in one
of its files, so the groups given by the levels are distinct. A
plan with no keys does not spill: it has one cell.

## 7. Memory and disk

- **Memory.** The table takes the limit, as now. The buffers
  take 1 MB. A child runs only after its parent's table is
  freed, so one table is live at a time, and one child's
  buffers.
- **Disk.** Each row that misses the table is written once for
  each level it goes through. With the default 256 MB and about
  150 bytes for a group with its entry, 1.7 million groups stay
  in memory. The reproduction of dg issue 31 (1.9 million groups
  in a table of 1 column) writes about 0.2 million records of
  5 bytes: 1 MB. Ten million distinct keys write 8.3 million
  records: about 40 MB.
- **Worst case.** A plan with wide aggregate inputs, and many
  rows of groups that are not in memory, writes each row at each
  level. A level divides the groups by 16, so a plan needs about
  `log16(groups / groups in memory)` levels.

## 8. Where the code goes

| Part | Change |
| --- | --- |
| `fx.h` | `fx_spill_t`; a field of `fx_plan_t`; `FX_ERR_SPILL`; the comment of `memory_limit` |
| `fx_error.cc` | the name of `FX_ERR_SPILL` |
| `fx_group.{h,cc}` | the `full` flag, the list of rows without a group, the seed |
| `fx_exec.cc` | write the list; free and close; the child; the source of records |
| `fx_spill.{h,cc}` | the row layout, the writer on an sm0 spill, and the reader |
| `dg/.../fx_scan.c`, `fd.c` | the directory and the hooks: `temp_file_limit`, `log_temp_files`, interrupts |
| `fx/Makefile`, `sm/sm0/sm0.mk` | fx links `libsm0.a` |
| `FX_DESIGN.md` | the table of differences; "What comes next" |

## 9. Tests

`test/test_spill.cc`, with a `fx_spill_t` over a real directory
under `TMPDIR`, whose hooks count calls, refuse the Nth `grow`
and stop the plan at the Nth `check`. The first three are the
components of hop's own tests (its
`unit/rfile*` and `test1/hagg*`), changed to fit; hop's tests of
its priority queue, its hash table and a merge of files are for
code fx does not take.

1. **A file gives back its rows** (hop's `rfile1`): 100 rows of
   three types with nulls, a buffer of 3 rows, batches of 7;
   the end; the file deleted once, and its bytes granted.
2. **16 files in step** (hop's `rfile3` and `rfile4`): each file
   has its own rows in order; a bucket with no row has no file;
   the writer deletes the files it was not asked for.
3. **A file that ends within a row** is `FX_ERR_SPILL`.
4. **A seed splits a bucket:** keys that shared a file at level 0
   spread over the 16 files at level 1.
5. **A full table stays full:** resident groups keep their rows,
   a missed key misses again with the same hash.
6. **Misses in the order of the rows,** after a salt collision (a
   mutant with no sort fails it).
7. **Past the limit, the same groups** (hop's `hagg2`): 100,000
   rows, 30,000 keys, nulls, floats that tie (`-0.0`, `0.0`,
   `NaN`), every aggregate; equal byte for byte to the run with
   no limit, a group given once, and files on two levels.
8. **One level;** a table that fills in a batch; keys that differ
   in high bits, and two keys (hop's `hagg6`).
9. **A host that refuses:** `grow` refuses at its 1st, 3rd and
   8th call: `FX_ERR_SPILL`, no file left. A host that stops
   the plan from `check`, in the writing and in the reading.
10. **A limit that holds no group:** `FX_ERR_LIMIT`, no file
    left.
11. **No file unless the table is full** (hop's `hagg4` and
    `hagg5`); a plan with no spill still fails at the limit; a
    plan with hooks and no directory is invalid.
12. **dg, `fx_scan.sh`:** the reproduction of dg issue 31 returns
    a row; 2.4 million groups equal the row store twin's, byte
    for byte; the log shows the temporary files, as for
    PostgreSQL's; none is left after the query, after a timeout,
    nor after a stop by `temp_file_limit`.

Not tested: the level limit of 10 (it needs about 16^10 groups).

## 10. Later

The Sort and fx now share sm0's row files. The hash join uses
the same spill ([`JOIN_PLAN.md`](JOIN_PLAN.md)), and not yet its
bloom filter (`spill_can_ignore`).

## 11. Open points

1. **The numbers.** 16 files, 64 KB buffers and 10 levels are
   hop's choices (hop has 8 files), not measured on fx.
2. **The limit that dg passes.** Closed: it is `work_mem` times
   `hash_mem_multiplier`, as for PostgreSQL's hash aggregate. An
   aggregate over a join takes half, and the join the other half.
