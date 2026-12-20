# MEMTREE_PLAN: an LSM Index read through a tree in memory

Status: an alternative design, not built and not scheduled. It
keeps the LSM Index's small writes and gives its reads a tree's
cost.

- **The LSM Index stays as it is**
  ([`LSMINDEX.md`](LSMINDEX.md)). Its entries are the only copy
  on disk. A write puts one entry of about 40 bytes.
- **Each LSM Index also has a tree in memory**: the B-link tree
  of [`BTREEINDEX.md`](BTREEINDEX.md), with its pages in the
  buffer pool. A page is never written to RocksDB and never
  evicted.
- **Reads go through the tree.** Writes go to both. A restart
  builds the tree again from the LSM entries.

---

## 1. Why

Each index kind is good at one half
([`BTREEINDEX.md`](BTREEINDEX.md#10-what-a-tree-costs) §10,
[`../LSM_DECISIONS.md`](../LSM_DECISIONS.md)):

| | an LSM Index | a tree |
| --- | --- | --- |
| q1, instructions over PostgreSQL's | 1.45 | 1.06 |
| q2 | 3.08 | 1.44 |
| q3 | 2.34 | 2.00 |
| an indexed write | one entry, about 40 bytes | the page whole, up to 4 KB |
| a million rows loaded, seconds | 12 | 66 |

The tree's ratios were measured before the LSM work of
2026-12-19; some of that work applies to the tree too.

- **An LSM Index reads slowly because of RocksDB**, not because
  of disk: the bench's blocks are all in the cache. A step costs
  about 1,400 instructions in RocksDB's iterator, and a probe
  about 13,800.
- **A tree writes slowly because a page is written whole**
  through RocksDB's WAL and memtable, for each change.
- **A tree in memory, rebuilt from the LSM entries**, needs no
  page write. Its reads cost what a tree's reads cost today, as
  a warm tree's reads touch only the buffer pool.

q3 stays near 2 times PostgreSQL's in every design: its rows are
read by RocksDB's `MultiGet`, about 9,000 instructions a row.

---

## 2. The design

### 2.1 What each part holds

- **The LSM Index**: the durable entries, with their versions
  (LSMINDEX.md §3). sm1's unique check (`SM_ERR_DUPKEY`) and its
  SSI keys stay on them.
- **The tree**: one entry for each userkey, with no version, as
  BTREEINDEX.md §2.2 has it. **The row decides visibility.** A
  scan reads the row at its snapshot and checks that the row
  still has the entry's key.
- **The in-doubt bit, the all-visible flag and the btree
  reaper** work as in BTREEINDEX.md §8 and §9. The all-visible
  flag lets an index-only scan skip the row read, which q1 and
  q2 need.

### 2.2 A write

1. Write the row, as today.
2. Write the LSM entry, as today.
3. Change the tree in memory: insert the new entry, or mark the
   old one in doubt, as BTREEINDEX.md §6 does. Write no page.

The tree's change is in the same statement, before the commit,
so a snapshot that sees the commit finds the entry.
Uniqueness is sm1's check in step 2; the tree does not check it.

### 2.3 A read

1. If the index's tree is built, scan the tree.
2. Otherwise, scan the LSM entries, as today.

sm chooses the path for each scan. The planner does not change.

### 2.4 Reads take no latch

A reader validates instead of pinning (optimistic lock coupling,
Leis et al., 2016):

1. Read the frame's version.
2. Read the page, or copy the entries the scan needs, with no
   latch.
3. Read the version again. If it changed, go back to step 1.

Writers still pin EX. A reader writes nothing shared, so no
cache line moves between cores. The tree's rules make this safe:

- A frame lasts the pool's life, and a tree in memory evicts
  none, so a stale read reads valid memory.
- No page is ever freed, so a retry finds its way, by the right
  link if the page split.
- A frame already has a version, for the session's copy of page
  0 (BTREEINDEX.md §5.5).

On the single-client bench this saves little: a probe takes 3
or 4 pins, a few hundred instructions. It saves more under many
clients, where pins move the hot pages' descriptor lines between
cores.

### 2.5 Building a tree

A build reads the index's LSM entries, and builds the tree whole
(BTREEINDEX.md §6.7). For each userkey's run of versions:

1. If the newest version is a tombstone at or below the GC
   watermark, add nothing.
2. If the newest version is live and stamped at or below the
   watermark, add the entry, settled.
3. Otherwise, if any version is live and its writer did not
   abort, add the entry in doubt.

A leaf is all visible if every entry on it is settled. An extra
entry is harmless: the row check skips it, and a reap removes
it. A prepared transaction's entries are LSM entries, so a build
adds them in doubt.

A build runs at a restart, and when memory is reclaimed (§2.6).
While it runs, writers change the LSM entries and the new tree,
as for a pending index (INDEXBUILD.md), and readers read the LSM
entries.

### 2.6 Reclaiming memory

A tree does not shrink: no page is freed
(BTREEINDEX.md §2.2). To reclaim memory:

1. Count each tree's live entries and its pages.
2. If a tree is under half full, build a new one (§2.5).
3. Swap the new tree in.
4. Free the old tree when no cursor or descent holds it: one
   count for a whole tree, not one for each page.

Build one tree at a time, so the peak is one tree's size more.

### 2.7 A full pool

A tree's pages cannot leave the pool. If the trees do not fit,
drop one index's tree, and read its LSM entries until there is
room. Which tree to drop is open (§5).

---

## 3. What it costs

- **Memory**: every page of every tree, all the time. The pool
  is a quarter of the cache budget today, and must grow to hold
  the trees.
- **Startup**: every tree is built from its LSM entries. The
  time grows with the indexes' size. A lazy build per index,
  with reads on the LSM entries until it ends, removes the wait.
- **CPU for each write**: the LSM entry, and the tree's change.
  That is more than either kind alone, but with no page write.
- **Code**:
  - `page_write()` skips RocksDB for a tree in memory.
  - The pool never evicts such a page.
  - A build at open, and the swap of §2.6.
  - The scan's choice of path (§2.3).
  - The tree's read path validates instead of pinning (§2.4).

---

## 4. Cases

| Case | What happens |
| --- | --- |
| TOAST | an entry is built from the detoasted value, as in a tree today |
| non-unique, unique, primary-key indexes | a tree for each secondary index; sm1 checks uniqueness on the LSM entries; a primary key has no entries, so no tree |
| expression, partial, INCLUDE | the entry bytes are the LSM entry's, so a build needs no evaluator; the row check runs it, as in a tree today |
| cut keys | as in a tree: always read the row |
| update A to B to A | the tree's in-doubt bits, as BTREEINDEX.md §13 |
| INCLUDE-only update, primary key change | as in a tree |
| delete then reinsert | as in a tree |
| abort, savepoint rollback, undo-cap overflow | the tree's entry stays in doubt; the row check skips it, and a reap removes it |
| crash | nothing to recover in the tree; it is built again |
| 2PC across a restart | the build adds a prepared transaction's entries in doubt |
| two writers | the leaf's EX pin orders them, as today |
| old RR snapshot, RC re-read, open cursor | the row decides, as in a tree; an old snapshot holds the watermark, so entries stay in doubt |
| SSI | a scan registers its range under the relid, as a tree does; writes report their keys |
| GC watermark, `CF:txn` sweep | the tree holds no xid, so neither needs the tree |
| CREATE INDEX pending | the LSM entries are built as today; the tree is built after |
| DROP INDEX, TRUNCATE, ALTER rewrite | the tree is freed; a new store gets new trees |
| temporary tables | a tree in the session, as its rows |
| keyless (`_id`) tables | the row key is the `_id` |
| bulk load, its rollback | the LSM entries as today; the tree is built after the load; a rollback leaves dead entries, which a rebuild packs out |

---

## 5. Open

- The memory budget for trees, and what happens past it (§2.7).
- A build at open, or lazily on an index's first scan.
- Measure the tree's q1 to q3 on the code as it stands, at 1 and
  at 16 clients, before building anything.
- Whether every LSM Index gets a tree, or only those the user
  marks.

---

## 6. Rejected

| Alternative | Why not |
| --- | --- |
| A larger block cache, or pinned blocks | the bench's blocks are all in the cache already; the cost is RocksDB's code path |
| RocksDB's PlainTable on mmap | no compression, no checksums; it saves only the block iterator's part of a step |
| LSM entries kept in the memtable, never flushed | the WAL grows without bound; RocksDB's iterator stays |
| A tree of versioned entries, such as a 2-3-4 tree | compaction stamps and drops versions in RocksDB's threads, which a mirror cannot see; a narrow node misses the cache more |
| A hash table | equality on every key column only; no range, no order |
| A skip list | a cache miss an entry; no grouping for the all-visible flag; deleting a node under lock-free readers is hard |
| Page merge | it breaks "no page is ever freed"; PostgreSQL frees only empty pages; a rebuild (§2.6) reclaims all |
| An immutable tree with a list of recent changes | each read searches and merges the list; the list needs merging into the tree; optimistic reads (§2.4) give latch-free reads without either |
