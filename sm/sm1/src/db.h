/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * db.h -- the layout of one database directory: its column
 * families, their options, and CF:meta's keys (../DBMGR.md §6).
 */
#ifndef SM1_DB_H
#define SM1_DB_H

#include "bufpool.h"
#include "hintq.h"
#include "locktab.h"
#include "sm0_blist.h"
#include "sm1.h"

#include <stdint.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <semaphore>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rocksdb/cache.h>
#include <rocksdb/compaction_filter.h>
#include <rocksdb/db.h>
#include <rocksdb/options.h>

#include "memcount.h"

/* Database format version, stored in CF:meta. Version 4 added
 * the mode byte on each lock key of a PREPARED record (../XCTMGR.md §10);
 * version 6 renamed each store's column family from rel.<id>
 * to store.<id>. */
#define SM1_DB_VERSION 6

/* Column family names. */
#define SM1_CF_TXN "txn"
#define SM1_CF_META "meta"

/* CF:meta keys (../DBMGR.md §6.7, ../XCTMGR.md §2.3). */
#define SM1_META_VERSION "version"
#define SM1_META_NEXT_TS "next_ts"
#define SM1_META_NEXT_OBJID "next_objid"

/*
 * The first object id handed out: 1 to 999 are reserved for
 * objects a database is made with (../XCTMGR.md §2.3).
 */
#define SM1_FIRST_OBJID 1000

/* CF:meta key prefix of a sequence's lease: "seq." | be64(seqid). Its value
   is a be64, or a be64 and a byte: see seq_last_left() in db.cc. */
#define SM1_META_SEQ_PREFIX "seq."

namespace sm1_internal {

struct ssi_range_t;

/*
 * A store as the engine reaches it: the RocksDB instance that holds
 * it, and its column family there (TEMPTABLE.md §3.1). cf is NULL
 * where there is no store.
 */
struct store_t {
  rocksdb::DB *rdb = nullptr;
  rocksdb::ColumnFamilyHandle *cf = nullptr;
  /* The session a temporary store belongs to; NULL for any other. */
  sm1::session_t *owner = nullptr;
  /*
   * The bytes its writes put in its memtables, by key prefix
   * (memcount.h): shared, so a writer holding this copy may count
   * into it though the store is dropped meanwhile.
   */
  std::shared_ptr<memcount_t> mem;
  /* Its sorted files' bytes as last estimated (memcount.h): shared. */
  std::shared_ptr<filesize_t> files;
  /*
   * Made chained (sm1::mkstore, ../ROWSTORE.md §3.5): its CF is named
   * chain.<storeid>.
   */
  bool chained = false;
  /*
   * cf's owner, shared by every copy (../DBMGR.md §6.2): the last
   * copy destroys the handle, so a copy taken before the store is
   * dropped stays good after it. NULL with cf.
   */
  std::shared_ptr<struct cf_owner_t> hold;
};

/*
 * A column family handle's owner: destroys it once, when the last copy
 * of a store_t goes, or when the database closes with copies left, as
 * RocksDB needs every handle gone before it closes.
 */
struct cf_owner_t {
  rocksdb::DB *rdb = nullptr;
  rocksdb::ColumnFamilyHandle *cf = nullptr;
  /*
   * Set once the handle is destroyed. For a dropped column family,
   * RocksDB has then deleted its files, in the destroying thread
   * (../GC.md §6): sm1::finish_drops waits for it.
   */
  std::shared_ptr<std::atomic<bool>> gone =
      std::make_shared<std::atomic<bool>>(false);

  /* Destroy the handle now, if it is not already. */
  void destroy() {
    if (rdb && cf) {
      rdb->DestroyColumnFamilyHandle(cf);
    }
    cf = nullptr;
    gone->store(true, std::memory_order_release);
  }
  ~cf_owner_t() { destroy(); }
};

/* The owner of rdb's column family handle cf, for store_t's hold. */
std::shared_ptr<cf_owner_t> hold_cf(rocksdb::DB *rdb,
                                    rocksdb::ColumnFamilyHandle *cf);

/*
 * Count a write that put bytes into store's memtable under the user
 * key userkey: its version's key and value, or a tombstone's key
 * (memcount.h).
 */
inline void count_write(const store_t &store, std::string_view userkey,
                        uint64_t bytes) {
  if (store.mem) {
    store.mem->add(userkey, bytes);
  }
}

/*
 * The options of a write to store: a temporary store's writes are
 * never logged (TEMPTABLE.md §2).
 */
inline rocksdb::WriteOptions store_write_options(const store_t &store) {
  rocksdb::WriteOptions wo;
  wo.disableWAL = store.owner != nullptr;
  return wo;
}

struct ssi_range_t;

/*
 * The ranges that a transaction read lately, by where they begin: a storeid,
 * a lower bound and whether it is in the range. One range begins at a place.
 * It is a hash table of pointers with linear probing, at most 3/4 full, as
 * nothing is taken out but all at once. It is small enough for a processor's
 * cache, and forgets all when it is full: that loses no conflict, as a range
 * it forgot is still tracked, and one read again is tracked twice.
 */
class ssi_starts_t {
public:
  /* The most slots, a power of 2: 384 kB of them. */
  static constexpr size_t max_slots = 16384;
  /* The range that begins where r, of storeid, does, or nullptr. */
  ssi_range_t *find(uint64_t storeid, const ssi_range_t &r) const;
  /* Put in r, which find() does not find, and which stays where it is. */
  void add(uint64_t storeid, ssi_range_t *r);
  /* Take out all, and free the memory. */
  void clear() {
    // Not "= {}", which assigns an empty list and keeps the capacity.
    std::vector<slot_t>().swap(m_slots);
    m_used = 0;
  }
  /* The slots it has memory for; for tests. */
  size_t slots() const { return m_slots.capacity(); }

private:
  struct slot_t {
    size_t hash;
    uint64_t storeid;
    ssi_range_t *range; /* nullptr: the slot is free */
  };
  /* The slot of a range that begins so, or the free one it would take. */
  size_t probe(size_t hash, uint64_t storeid, const ssi_range_t &r) const;

  std::vector<slot_t> m_slots; /* a power of 2 of them, or none */
  size_t m_used = 0;
};

/*
 * A SERIALIZABLE transaction in the SSI tracker (§7, Cahill et
 * al. 2008). It outlives its transaction's commit, as its SIREAD
 * entries must, and is freed once nothing concurrent remains.
 */
struct ssi_node_t {
  uint64_t snapshot_ts = 0;
  uint64_t xid = 0;       /* 0 while it has written nothing */
  bool committed = false; /* passed its commit check */
  bool ended = false;     /* committed, and its session let go of it */
  uint64_t end_ts = 0;    /* once committed: when it ended */
  /* Declared read-only, or committed having written nothing. */
  bool read_only = false;
  /* Its rw-edges, by the node at the other end (../XCTMGR.md §7.3): readers
     of what it wrote, and writers of what it read. */
  std::vector<ssi_node_t *> in_edges;
  std::vector<ssi_node_t *> out_edges;
  /* Of the edges out to nodes that are gone, freed or merged into a summary,
     the earliest commit: a T3 whose time is all the rules need
     (../XCTMGR.md §7.7). UINT64_MAX if there is none. */
  uint64_t gone_out_ts = UINT64_MAX;
  /* The safe-snapshot watch (../XCTMGR.md §7.5): a declared read-only node
     waits on the writers concurrent with its snapshot, each of
     which lists it among its watchers. Once safe, the node holds
     no SIREAD entry and makes no edge; once unsafe, never safe. */
  std::vector<ssi_node_t *> watching;
  std::vector<ssi_node_t *> watchers;
  bool safe = false;
  bool unsafe = false;
  bool doomed = false;             /* must fail at its commit */
  std::vector<std::string> points; /* its SIREAD point keys */
  std::vector<std::pair<uint64_t, std::list<ssi_range_t>::iterator>>
      ranges; /* its SIREAD ranges, by storeid */
  /* While it runs, those of them that no cursor will narrow: a new range is
     merged into the one that begins where it does (merge_range() in
     ssi.cc). */
  ssi_starts_t closed;
};

/* A range SIREAD entry: [lo, hi] with inclusive flags; empty = open. */
struct ssi_range_t {
  ssi_node_t *owner;
  bool open = false; /* a cursor will still narrow it */
  bool has_lo, lo_incl;
  std::string lo;
  bool has_hi, hi_incl;
  std::string hi;
};

/*
 * A writer whose node a summary took (../XCTMGR.md §7.8): what a reader that
 * steps past a version of it must know. gone_out_ts is the earliest commit,
 * before its own, of a transaction it had an edge out to, or UINT64_MAX.
 */
struct ssi_merged_t {
  uint64_t commit_ts;
  uint64_t gone_out_ts;
};

/*
 * An entry of a session's lock list (../LOCKMGR.md §3.2): a lock it took, row
 * or OID, by its id alone; no row's key is kept.
 */
struct lockref_t {
  lockid_t id{}; /* its lock table entry's id */
  sm1::locktype_t type = sm1::LOCKTYPE_ROW;
  sm1::lockmode_t mode = sm1::SM_LOCKMODE_SH; /* held now, after
                                                 conversions */
  uint16_t kind = 0;   /* the caller's (sm1::lock_row), never read */
  bool latest = false; /* read_latest done: the write may go ahead */
  int8_t slot = -1;    /* its fast-path slot, or -1 in the table */
  bool strong = false; /* counted in the db's fp_strong */
  uint8_t part = 0;    /* its id's partition (locktab_t::part_of) */
};

/*
 * A session's locks in one partition of the lock table, in the
 * order it took them: blocks whose entries never move, so a
 * pointer into them holds until a cut. 32 to a block, as a
 * session has sixteen.
 */
using lock_list_t = sm0::blist_t<lockref_t, 32>;

/*
 * A session's lock list: a list for each partition of the lock
 * table, as PostgreSQL keeps a backend's locks by partition
 * (PGPROC's myProcLocks), so a release takes each partition's
 * mutex once and walks only its own. A lock's entry is in its
 * id's partition's list from the start, a fast-path slot's too.
 */
class lock_lists_t {
public:
  /* A point in every list, for a savepoint to cut back to. */
  struct mark_t {
    lock_list_t::mark_t at[locktab_t::parts];
  };

  /* The list of partition i. */
  lock_list_t &part(size_t i) { return m_parts[i]; }

  /* A mark at the end of every list. */
  mark_t mark() const {
    mark_t m;
    for (size_t i = 0; i < locktab_t::parts; i++) {
      m.at[i] = m_parts[i].mark();
    }
    return m;
  }

  /* Drop every entry after m, keeping the blocks. */
  void cut(const mark_t &m) {
    for (size_t i = 0; i < locktab_t::parts; i++) {
      m_parts[i].cut(m.at[i]);
    }
  }

  /* Call fn on every entry, a partition's in the order taken. */
  template <class F> void each(F fn) {
    for (lock_list_t &l : m_parts) {
      l.each(fn);
    }
  }
  template <class F> void each(F fn) const {
    for (const lock_list_t &l : m_parts) {
      l.each(fn);
    }
  }

  /* The entries, in every list. */
  size_t size() const {
    size_t n = 0;
    for (const lock_list_t &l : m_parts) {
      n += l.size();
    }
    return n;
  }
  bool empty() const { return 0 == size(); }

  /* Exchange two sessions' lists. */
  void swap(lock_lists_t &o) {
    for (size_t i = 0; i < locktab_t::parts; i++) {
      m_parts[i].swap(o.m_parts[i]);
    }
  }

private:
  lock_list_t m_parts[locktab_t::parts];
};

/* A point in the lists, for a savepoint to cut back to. */
using lock_mark_t = lock_lists_t::mark_t;

/*
 * One open database, shared by every session on it and held
 * in the environment's registry (../DBMGR.md §1).
 */
/* A COMMITTED record's size: its state, snapshot_ts and commit_ts. */
constexpr size_t txn_record_size = 1 + 8 + 8;

/*
 * What a commit puts into memory as it becomes visible, under mu
 * (sm1::commit with a publish function).
 */
struct commit_publish_t {
  std::shared_mutex &mu;
  std::function<void()> fn;
};

/*
 * A commit in the commit queue (../XCTMGR.md §8.2), on its session's
 * stack: its xid, commit_ts and COMMITTED record. The leader of its
 * batch releases wake once the batch is published, or with lead set,
 * for it to lead the next batch.
 */
struct commit_entry_t {
  uint64_t xid = 0;
  uint64_t commit_ts = 0;
  char record[txn_record_size];
  bool logged = false; /* it wrote the WAL: its batch syncs */
  const commit_publish_t *publish = nullptr; /* for the leader to run */
  bool lead = false;              /* set by a leader: lead the next batch */
  commit_entry_t *next = nullptr; /* the next newer, under commit_mu */
  std::binary_semaphore wake{0};
};

struct db_t {
  std::string name;
  rocksdb::DB *rdb = nullptr;
  /* The environment's block cache, every CF of rdb's reads through. */
  std::shared_ptr<rocksdb::Cache> block_cache;
  /*
   * The environment's temporary instance and this database's dbid,
   * which names its stores there (TEMPTABLE.md §2), and the
   * environment's buffer pool, which holds its pages. Set once a
   * session opens the database; a database opened only to be
   * recovered has none of them.
   */
  rocksdb::DB *tmp = nullptr;
  uint64_t dbid = 0;
  bufpool_t *bufpool = nullptr;
  /*
   * The listeners of rdb's and tmp's memtables, which keep each
   * store's counts in step with RocksDB's sealing and flushing
   * (memcount.h). tmp's is the environment's, set with tmp.
   */
  std::shared_ptr<memcount_listener_t> listener;
  memcount_listener_t *tmp_listener = nullptr;
  /* Whether a temporary store was ever made; guarded by store_mu. */
  bool had_temp = false;
  rocksdb::ColumnFamilyHandle *cf_default = nullptr;
  rocksdb::ColumnFamilyHandle *cf_txn = nullptr;
  rocksdb::ColumnFamilyHandle *cf_meta = nullptr;
  int durability_sync = 1;
  int nsessions = 0; /* guarded by the env's mu */
  /*
   * How long the database stays open with no session, and since when
   * it has had none (sm1::closedb), both read under the env's mu.
   */
  long long idle_close_ms = 0;
  std::chrono::steady_clock::time_point idle_since;
  /*
   * The options it was opened with, its RocksDB options string apart,
   * so a session asking for others reopens it once it is idle.
   */
  sm1::options_t opts;
  std::string rocksdb_options;

  /* storeid -> its instance and CF handle, for every live store CF. */
  std::shared_mutex store_mu;
  std::unordered_map<uint64_t, store_t> stores;
  /*
   * Raised by one at every change to stores, before a dropped
   * store's handle is destroyed: a session's handles read at
   * another are read again (../DBMGR.md). Loaded, not locked.
   */
  std::atomic<uint64_t> stores_version{0};

  /* The ts and object-id allocators and their leases (../DBMGR.md §17.1). */
  std::mutex alloc_mu;
  uint64_t lease = 0;
  /*
   * The timestamp counter. Values are taken with fetch_add and
   * no lock; a commit_ts is taken under commit_mu, with its entry
   * into the commit queue (../XCTMGR.md §3.2). ts_limit is written
   * only under alloc_mu.
   */
  std::atomic<uint64_t> global_ts{0}; /* next ts to hand out */
  std::atomic<uint64_t> ts_limit{0};  /* persisted; never handed out */
  uint64_t next_objid = 0;            /* next storeid or seqid to hand out */
  uint64_t objid_limit = 0;

  /*
   * A sequence in use, by seqid (../DBMGR.md §7). The state is built on
   * the first sm1::nextseq and kept until the database closes;
   * it is guarded by seq_mu, not alloc_mu. A block's renewal is a
   * synced write, made with neither held: only the draws on that
   * sequence, and its drop, wait for it, on seq_cv.
   */
  struct seq_state_t {
    uint64_t increment = 1;
    uint64_t next = 0;      /* next value to hand out */
    uint64_t limit = 0;     /* persisted; never handed out */
    bool exhausted = false; /* the last value is handed out */
    bool renewing = false;  /* a draw is writing the next lease */
  };
  std::mutex seq_mu;
  std::condition_variable seq_cv; /* a renewal ended; with seq_mu */
  std::unordered_map<uint64_t, seq_state_t> seqs;

  /* Every commit_ts at or below this is published (../XCTMGR.md §3.2). */
  std::atomic<uint64_t> visible_ts{0};

  /*
   * The largest commit_ts of a transaction that made or dropped a
   * store, raised before that commit_ts is published: a session's
   * store cache trusts an entry only from below it (../DBMGR.md §7).
   */
  std::atomic<uint64_t> last_ddl_ts{0};

  /*
   * The active transaction table and the commit cache (../DBMGR.md §6.6),
   * under one mutex so a committing xid moves from one to the
   * other atomically. The cache holds commits as they happen
   * and commits read back from CF:txn, in sets of two slots: an
   * xid hashes to a set, and a new entry takes the slot of the
   * smaller xid (../XCTMGR.md §9.2). An empty slot has xid 0,
   * which no transaction has.
   */
  std::mutex txn_mu;
  std::unordered_set<uint64_t> active; /* xids in flight */
  /* The transaction object running each xid in flight, for a
     writer that waits for it (../LOCKMGR.md §1.11). */
  std::unordered_map<uint64_t, sm1::session_t *> xid_owner;
  struct cache_slot_t {
    uint64_t xid = 0;
    uint64_t commit_ts = 0;
  };
  std::vector<cache_slot_t> cache; /* cache_sets sets, two slots each */
  size_t cache_sets = 0;

  /* The most one transaction's undo list may hold (../LOCKMGR.md §3). */
  size_t undo_max_bytes = 0;

  /* A bulk load's sizes (BULKLOAD.md §5; sm_options.h). */
  size_t load_small_bytes = 0;
  size_t load_sort_bytes = 0;
  size_t load_file_bytes = 0;

  /*
   * Test hook: called by a batch's leader for each commit in it,
   * before it writes the batch's records. A non-OK status stands
   * in for the write's failure. Empty outside tests.
   */
  std::function<rocksdb::Status(uint64_t commit_ts)> test_before_commit;

  /*
   * The commit queue (../XCTMGR.md §8.2): the commits claimed and
   * not yet taken by a leader, oldest first, and whether a commit
   * leads a batch now or has been handed the next one. Under
   * commit_mu, which a commit holds to claim its commit_ts, pass
   * SSI and join the queue, so the queue is in commit_ts order and
   * every commit_ts not yet published is in it or in the batch
   * being written.
   */
  std::mutex commit_mu;
  commit_entry_t *commit_head = nullptr;
  commit_entry_t *commit_tail = nullptr;
  bool commit_leading = false;

  /*
   * Test hook: called by a commit leading a sync, before
   * FlushWAL(true). A non-OK status stands in for the sync's
   * failure.
   * Empty outside tests.
   */
  std::function<rocksdb::Status()> test_before_sync;

  /*
   * The lock table (../LOCKMGR.md §3.2): lock key -> the transactions holding
   * it. Each holder holds it in a mode of its own, and every pair of holders'
   * modes is compatible (sm1.h, lockmode_t). It is in partitions, each with its
   * mutex (locktab.h) and here its condition, lock_cv[i], which a release in
   * the partition and every doom notify; a waiter for a lock sleeps on its
   * partition's. A deadlock walk holds every partition's mutex,
   * then xact_mu (lock_all_t), so it sees a still waits-for graph.
   *
   * A holder's owner is its session, and its first the session's
   * lock list entry for the id, which made the hold and releases
   * it. A second entry is an OID lock's slot, moved there after the
   * hold was made (fp_move); the hold's mode covers both.
   */
  locktab_t lock_table;
  std::condition_variable lock_cv[locktab_t::parts];
  /*
   * The sessions in a wait for a transaction (lock_wait_xact), by its
   * xid, under xact_mu. Each sleeps on its own xact_cv, which the end of
   * that transaction, its rollback to a savepoint, and a doom of the
   * session notify. A waiter keeps its iterator, so the map must leave
   * it valid as others come and go.
   */
  std::mutex xact_mu;
  std::multimap<uint64_t, sm1::session_t *> xact_waiters;
  /* Rollbacks to a savepoint so far, each counted past its deletes, under
   * xact_mu: a waiter compares it with its session's rollbacks_seen. */
  uint64_t rollbacks = 0;
  /* Sleeps of lock_wait_xact that ended, under xact_mu. For tests. */
  uint64_t xact_wakeups = 0;
  int deadlock_ms = 50;
  /*
   * The directories of file sets whose entries are durable in their
   * parents, and each parent's in its own, up to the database's
   * directory (fileset.cc, ../COLSTORE.md §13): a set's file in one
   * syncs no parent. A store's directory goes only with the store,
   * whose entries go with it; its storeid is never used again.
   */
  std::mutex fs_dirs_mu;
  std::unordered_set<std::string> fs_dirs;
  /* Told each directory a file set fsyncs. Empty outside tests. */
  std::function<void(const std::string &dir)> test_on_dir_sync;
  /*
   * The fast path (../LOCKMGR.md §3.2): the strong OID locks (S, SIX, X) held
   * or being asked, by the hash of their key; a weak one takes a
   * slot of its session's only while its key's count is 0. A
   * strong locker counts itself, then moves every session's
   * slots for its key into the table: the sessions of the
   * database, in fp_sessions, under fp_reg_mu. Order: the env's
   * mu, fp_reg_mu, a session's fp_mu (lock_status holds many, in
   * the order of their addresses), the partitions' mutexes in their
   * order, xact_mu.
   */
  static constexpr size_t fp_strong_slots = 1024;
  std::atomic<uint32_t> fp_strong[fp_strong_slots] = {};
  std::mutex fp_reg_mu;
  std::vector<sm1::session_t *> fp_sessions;

  /*
   * Write latches (../LOCKMGR.md §3.5): a write holds the one its
   * store and key hash to while it checks the key and puts its
   * version, and never while it waits.
   */
  static constexpr size_t write_latches = 4096;
  std::mutex write_latch[write_latches];

  /* Hands out sm1::session_t::begin_seq. */
  std::atomic<uint64_t> begin_seq{0};

  /*
   * The begin snapshots of active transactions, whose minimum
   * is gc_watermark (../LOCKMGR.md). Taking a snapshot and registering
   * it happen under snap_mu, the mutex the watermark is read
   * under, so no snapshot lands below a watermark in use.
   */
  std::mutex snap_mu;
  std::multiset<uint64_t> snapshots;

  /*
   * A copy of the watermark, stored under snap_mu each time a
   * snapshot is taken, registered or released, and read with no
   * mutex. It may be stale but never above the watermark, as the
   * watermark never moves backwards: a version committed at or
   * below it is settled (../GC.md §13.3). The reader's push to the
   * row reaper uses it (../GC.md §13.5).
   */
  std::atomic<uint64_t> watermark_cache{0};

  /*
   * When each registered snapshot was taken, and those already
   * warned about, for the warning about a snapshot holding back
   * GC for over stuck_warn_secs. Guarded by snap_mu.
   */
  std::multimap<uint64_t, std::chrono::steady_clock::time_point> snap_since;
  std::unordered_set<uint64_t> snap_warned;
  int stuck_warn_secs = 60;

  /*
   * Garbage collection (../GC.md §1). The compaction filter runs only
   * once gc_ready is set, after the handles above are valid.
   * It cannot write, so it queues tombstones to purge; a
   * committed sm1::rmstore queues its storeids to drop once the
   * watermark passes its commit. The worker drains both.
   */
  std::atomic<bool> gc_ready{false};
  std::mutex gc_mu;
  std::condition_variable gc_cv;
  /*
   * The worker is to stop. Stored under gc_mu; RocksDB reads it with no
   * lock, to cancel a sweep's compaction.
   */
  std::atomic<bool> gc_stopping{false};
  /*
   * A run is due (gc_kick). The worker clears it before each run, so
   * a kick during a run starts another at once, and is not lost.
   */
  bool gc_kicked = false;
  /* How long the worker sleeps when not woken; tests lengthen it. */
  std::chrono::milliseconds gc_tick{1000};
  /*
   * The tombstones to purge: each record holds the store and the
   * tombstone's version key. A bounded hint, with each key queued
   * once until the worker takes the queue (../PURGE_PLAN.md §2.4).
   */
  hint_queue_t purges;
  /*
   * Chained keys whose newest version is a dead transaction's (xid),
   * which the compaction filter found, for the worker to put back
   * (../GC.md §4.2). A bounded hint: a key it drops is reported
   * again by the next compaction that meets it.
   */
  hint_queue_t repairs;
  /*
   * Chained keys whose CURR a reader saw committed with a prev, for
   * the row reaper's pass to cut the chain behind it once it is
   * settled (../GC.md §13.5). A bounded hint: a key it drops is
   * queued again by the next read.
   */
  hint_queue_t reaps;
  std::multimap<uint64_t, uint64_t> drops; /* commit_ts -> storeid */
  /*
   * The oldest commit_ts in drops, or UINT64_MAX: stored under gc_mu,
   * read with no lock by db_release_snapshot, which kicks the worker
   * once the watermark reaches it.
   */
  std::atomic<uint64_t> drops_next{UINT64_MAX};
  std::thread gc_thread;
  std::mutex gc_run_mu; /* one gc_run_once at a time */
  /*
   * A session for locks alone, made by gc_start: a run's IX on the
   * stores it repairs and purges (gc_store_try), under gc_run_mu. It
   * lets go of them before a sweep.
   */
  sm1::session_t *gc_locker = nullptr;

  /*
   * Read epochs, for the CF:txn sweep (../GC.md §1 step 3). Every
   * reader -- a point read, a write's existence check, a
   * cursor for its whole life -- is counted in the current
   * epoch's slot from before it opens an iterator until it is
   * done resolving what it read. The sweep flips the epoch
   * after its compaction pass and deletes records only once
   * the old slot drains: every reader that could still see a
   * pre-pass, unstamped version has finished.
   */
  std::atomic<uint64_t> read_epoch{0};
  std::atomic<int64_t> readers[2] = {};

  /*
   * The CF:txn sweep in progress: after its pass and epoch
   * flip it waits, across GC runs, for the old epoch's readers
   * before deleting COMMITTED records at or below sweep_w0.
   * gc_filter_errors counts versions the filter kept unstamped
   * out of doubt; a pass that saw any may not delete records.
   */
  bool sweep_pending = false;
  uint64_t sweep_w0 = 0;
  uint64_t sweep_epoch = 0;
  std::atomic<uint64_t> gc_filter_errors{0};
  uint64_t txn_sweep_records = 1000000; /* CF:txn keys to trigger */
  /*
   * Back-off: the records a sweep left (or could not remove). The next
   * sweep starts only when CF:txn holds txn_sweep_records more than this.
   */
  uint64_t sweep_floor = 0;
  uint64_t sweep_records = 0; /* CF:txn keys when the pending sweep began */

  /*
   * The SSI tracker (../XCTMGR.md §7), for SERIALIZABLE transactions only:
   * their nodes, SIREAD entries on points and ranges, and the
   * map from a writer's xid to its node. One mutex covers all
   * of it. A committed node stays until the GC watermark
   * passes its end, when no transaction concurrent with it
   * remains.
   */
  std::mutex ssi_mu;
  std::unordered_set<ssi_node_t *> ssi_nodes;
  std::unordered_map<std::string, std::vector<ssi_node_t *>> ssi_points;
  std::unordered_map<uint64_t, std::list<ssi_range_t>>
      ssi_ranges; /* by storeid */
  std::unordered_map<uint64_t, ssi_node_t *> ssi_by_xid;
  /* A committed writer's node by its commit_ts, for a reader that
     steps past a stamped version, which carries no xid. */
  std::unordered_map<uint64_t, ssi_node_t *> ssi_by_commit_ts;
  /*
   * The limit on the above (../XCTMGR.md §7.8): ssi_entries counts the
   * SIREAD entries, points and ranges. Past ssi_trip, which starts at
   * ssi_max, they are made coarser. ssi_merged lists the writers whose
   * nodes went into a summary, in commit_ts order.
   */
  size_t ssi_entries = 0;
  size_t ssi_max = 0;
  size_t ssi_trip = 0;
  std::vector<ssi_merged_t> ssi_merged;
  /* The watermark of the last ssi_cleanup that looked at every node. */
  uint64_t ssi_cleaned_ts = 0;

  /*
   * Restored prepared transactions, xid -> commit_ts (0 while
   * in doubt), for ../XCTMGR.md §10's rule: a serializable reader that
   * steps past one of their versions is doomed. An entry stays
   * after commit until the watermark passes its commit_ts.
   * Guarded by ssi_mu.
   */
  std::unordered_map<uint64_t, uint64_t> ssi_restored;

  /*
   * Prepared transactions by gid (../XCTMGR.md §10, §10.6). The preparing
   * session knows its own by the xid, as a resolved gid can be
   * taken again. g is the database-owned sm1::session_t holding the
   * transaction; it is null while a resolver holds the entry, and
   * while sm1::prepare reserves the gid, with xid 0.
   */
  struct prepared_entry_t {
    uint64_t xid = 0;
    sm1::session_t *g = nullptr;
  };
  std::mutex prepared_mu;
  std::map<std::string, prepared_entry_t> prepared;

  /* Test hook, as test_before_commit, for the PREPARED record. */
  std::function<rocksdb::Status()> test_before_prepare;

  /* Test hook: true fails prepare after its allocations, before the SSI check.
   */
  std::function<bool()> test_prepare_before_ssi;

  /* Test hook, as test_before_commit, for a CF:meta read of key. */
  std::function<rocksdb::Status(rocksdb::Slice key)> test_before_meta_read;

  /* Test hook, as test_before_commit, for a prepared one's ABORTED record. */
  std::function<rocksdb::Status()> test_before_abort_prepared;

  /* Test hook, as test_before_commit, for a Sequence's lease write. */
  std::function<rocksdb::Status()> test_before_seq_lease;

  /* Test hook: called as a wait for a transaction begins, before it is listed.
   */
  std::function<void()> test_before_xact_wait;

  /* Test hook, as test_before_commit, for the drop of a column family. */
  std::function<rocksdb::Status()> test_before_cf_drop;

  /* Test hook: called by xct_fail_retryable before it aborts. */
  std::function<void()> test_in_fail_retryable;

  /* Test hook, as test_before_commit, for a timestamp lease's write. */
  std::function<rocksdb::Status()> test_before_lease;

  /* How long sm1::finish_drops waits for the last copies of its stores'
   * handles; a test makes it shorter. */
  int64_t drop_wait_us = 10'000'000;

  /* Test hook: called by sm1::page_drop and sm1::keys_drop between the
   * look for keys and the range delete. */
  std::function<void()> test_before_drop_range;

  /* Test hook: called between the look for the stores and the one write
   * that erases a transaction's pending file set keys in them. */
  std::function<void()> test_before_pending_erase;

  /* Test hook: called by gc_run_once after its drops. */
  std::function<void()> test_gc_after_drops;

  /* Test hook: called by a CF:txn sweep before it compacts the stores. */
  std::function<void()> test_gc_in_sweep;

  /* Test hook: called by sm1::compact as it cancels its compaction. */
  std::function<void()> test_compact_canceled;

  /* Destroy the CF handles and close RocksDB. */
  ~db_t();
};

/*
 * Open database dbname at path with every column family it
 * has, and load its allocators from CF:meta (../DBMGR.md §9.1
 * steps 1-3), every column family reading through cache, the
 * environment's block cache, and its files written through renv,
 * the environment's Env, or RocksDB's default if NULL
 * (../DBMGR.md). Returns NULL with the error set.
 */
db_t *db_open(const std::string &path, const char *dbname,
              const sm1::options_t *opt,
              const std::shared_ptr<rocksdb::Cache> &cache,
              rocksdb::Env *renv = nullptr);

/* Allocate a timestamp: lock-free within the lease. Returns 0 or -1. */
int db_alloc_ts(db_t *db, uint64_t *out);

/* Allocate an object id -- a storeid or a seqid. Returns 0 or -1. */
int db_alloc_objid(db_t *db, uint64_t *out);

/*
 * Hand out sequence seqid's next value, extending and
 * persisting its lease when it runs out. increment and start
 * describe the sequence, as its catalog row does. Returns 0
 * or -1.
 */
int db_next_seq(db_t *db, uint64_t seqid, uint64_t start, uint64_t increment,
                uint64_t *out);

/*
 * Set *out to the last value sequence seqid handed out, without
 * handing one out or extending its lease. Before its first
 * sm1::nextseq in this process that is the value below its
 * persisted lease, an upper bound. Returns 0, 1 if it never
 * handed one out, or -1.
 */
int db_last_seq(db_t *db, uint64_t seqid, uint64_t start, uint64_t increment,
                uint64_t *out);

/*
 * Forget sequence seqid and delete its lease from CF:meta, after a
 * renewal of it that is under way.
 */
void db_forget_seq(db_t *db, uint64_t seqid);

/* The store storeid, its cf NULL if there is none. */
store_t db_store(db_t *db, uint64_t storeid);

/*
 * The CF handle of storeid alone, or NULL: for the isolation
 * scenarios in mvcc/, which are not edited to follow a rename.
 */
inline rocksdb::ColumnFamilyHandle *db_store_cf(db_t *db, uint64_t storeid) {
  return db_store(db, storeid).cf;
}

/*
 * Create the CF for storeid and register it: in the database's
 * instance, or with owner given, a temporary store's in the
 * temporary instance; with chained, a chained store's
 * (../ROWSTORE.md §3.5). Returns 0 or -1.
 */
int db_create_store_cf(db_t *db, uint64_t storeid,
                       sm1::session_t *owner = nullptr, bool chained = false);

/*
 * Drop storeid's CF and unregister it. Returns 0 or -1. With gone,
 * *gone is the flag its handle's owner sets once the last copy goes.
 */
int db_drop_store_cf(db_t *db, uint64_t storeid,
                     std::shared_ptr<std::atomic<bool>> *gone = nullptr);

/*
 * The column family name of store storeid: store.<storeid>, or for a
 * chained store chain.<storeid>.
 */
std::string store_cf_name(uint64_t storeid, bool chained = false);

/*
 * How many range tombstones a store CF's memtable holds before
 * RocksDB flushes it: the tombstone purge's DeleteRanges cost
 * every overlapping read while they sit there (../GC.md §1).
 */
constexpr uint32_t store_max_range_deletions = 1000;

/*
 * The size of a store CF's data blocks, as MyRocks sets it: four
 * times RocksDB's 4 KB, so a scan looks up a quarter as many
 * blocks in the block cache, and a point read is no slower (../DBMGR.md §10).
 */
constexpr size_t store_block_size = 16 << 10;

/*
 * Entries between a store CF's data block restart points, not
 * RocksDB's 16: a Get that the hash index lands on a restart point
 * reads a quarter as many entries to find its key (../DBMGR.md §10).
 */
constexpr int store_restart_interval = 4;

/*
 * Entries between an index block's restart points, not RocksDB's 1: the
 * binary search over the restart points touches fewer lines of memory,
 * and the index is smaller (../DBMGR.md §10).
 */
constexpr int store_index_restart_interval = 4;

/*
 * Options for a fixed CF: RocksDB's defaults, LZ4, its
 * blocks read through cache when one is given.
 */
rocksdb::ColumnFamilyOptions
fixed_cf_options(const std::shared_ptr<rocksdb::Cache> &cache = nullptr);

/*
 * Options for a store CF: a fixed CF's, with the comparator,
 * prefix extractor, bloom filter, range-tombstone flush limit,
 * and -- when db is given -- the GC compaction filter for
 * storeid.
 */
rocksdb::ColumnFamilyOptions store_cf_options(db_t *db = nullptr,
                                              uint64_t storeid = 0);

/* Enter the current read epoch; returns it for db_read_leave. */
uint64_t db_read_enter(db_t *db);

/* Leave the read epoch returned by db_read_enter. */
void db_read_leave(db_t *db, uint64_t epoch);

/* Take a transaction's begin snapshot and register it (../GC.md §1). */
uint64_t db_take_snapshot(db_t *db);

/* Register a snapshot taken earlier, such as a restored one's. */
void db_register_snapshot(db_t *db, uint64_t snapshot_ts);

/* Unregister a snapshot taken by db_take_snapshot. */
void db_release_snapshot(db_t *db, uint64_t snapshot_ts);

/*
 * gc_watermark (../GC.md §1): the oldest registered snapshot, or
 * visible_ts if none. It never moves backwards.
 */
uint64_t db_watermark(db_t *db);

/* The GC compaction filter factory for store storeid. */
std::shared_ptr<rocksdb::CompactionFilterFactory>
gc_filter_factory(db_t *db, uint64_t storeid);

/* Start the GC worker thread. */
void gc_start(db_t *db);

/* Stop the GC worker thread and wait for it. */
void gc_stop(db_t *db);

/* Queue storeids dropped by a transaction committed at commit_ts. */
void gc_queue_drops(db_t *db, uint64_t commit_ts,
                    const std::vector<uint64_t> &storeids);

/* Make the worker run now, or once more after the run it is in. */
void gc_kick(db_t *db);

/*
 * Queue storeid's chained key, whose newest version is xid's, a dead
 * transaction's, for the worker to put back (../GC.md §4.2;
 * chain.cc).
 */
void chain_report(db_t *db, uint64_t storeid, rocksdb::Slice key, uint64_t xid);

/* Put back each queued chained key (chain.cc), under gc_store_try. */
void chain_repair(db_t *db, const hint_queue_t::batch_t &repairs);

/*
 * Whether a GC run may write to storeid (gc.cc): 0 with IX held on it
 * by db->gc_locker, to the end of the run's repairs and purges, and its
 * CF there; 1 if a drop or a create of the store holds X, for the next
 * run; 2 if it is gone.
 * Its permanent stores' drops are the run's own, before its writes,
 * which find such a store gone; a session's drop of a temporary
 * store, or an abort's of a store it made, holds X
 * (sm1::store_work_begin).
 */
int gc_store_try(db_t *db, uint64_t storeid);

/*
 * Do the GC work that is due now. The worker calls this; tests call
 * it to run GC synchronously.
 * 1. Take the drops the watermark has passed.
 * 2. Drop each of those stores first, so that no other work delays
 *    the space.
 * 3. Take the queued purges and the queued chained keys to repair.
 * 4. Put back the chained keys compaction found dead (chain_repair).
 * 5. Purge the queued tombstones.
 * 6. Free the SSI nodes the watermark has passed (ssi_cleanup).
 * 7. Warn about snapshots that hold back GC too long (warn_stuck).
 * 8. Finish a pending CF:txn sweep, or start one once CF:txn has
 *    grown past its threshold.
 */
void gc_run_once(db_t *db);

/*
 * Advance the CF:txn sweep (../GC.md §1). With none pending and start
 * set, run the compaction pass and flip the read epoch. With
 * one pending, delete the swept COMMITTED records once the old
 * epoch's readers are gone. Returns the number of records
 * deleted when a sweep completes, 0 if one is still pending,
 * and -1 if the pass failed or could not be trusted. It takes gc_run_mu,
 * unless the caller holds it: a caller that has a key's latch must take
 * gc_run_mu before the latch, as a GC run does.
 */
int64_t gc_sweep_txn(db_t *db, bool start, bool held = false);

/*
 * Apply opt->rocksdb_options, if any, on top of *out. Returns 0,
 * or -1 with SM_ERR_INVALID if the string does not parse.
 */
int db_options(const sm1::options_t *opt, rocksdb::DBOptions *out);

} // namespace sm1_internal

#endif /* SM1_DB_H */
