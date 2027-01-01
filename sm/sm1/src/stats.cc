/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * stats.cc -- what a store's LSM looks like now: sm1::approxsize
 * and sm1::probes (../STATISTICS.md §9.2, §9.3 at the stack's
 * root); sm1::compact, which merges it into one level; and
 * sm1::checkpoint, which flushes every store of the database.
 *
 * Each works on RocksDB's column family of a store, and none
 * reads a version, so none needs a transaction, takes a lock, or
 * sees a snapshot.
 */

#include "error.h"
#include "memcount.h"
#include "session.h"
#include "sm_sys.h"
#include "version.h"

#include <atomic>
#include <charconv>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include <rocksdb/options.h>
#include <rocksdb/table_properties.h>

using namespace sm1_internal;

namespace {

/*
 * Check a session for a call that reads no transaction: it must
 * exist and must not hold a prepared transaction. Returns 0 or -1.
 */
int check_session(sm1::session_t *s, const char *call) {
  // Require a session.
  if (!s) {
    return set_error(sm1::SM_ERR_INVALID, "{}: session is NULL", call);
  }
  // A session holding a prepared transaction does nothing else.
  if (!s->active && !s->prepared_gid.empty()) {
    return set_error(sm1::SM_ERR_PREPARED, "the transaction is prepared as {}",
                     s->prepared_gid.c_str());
  }
  return 0;
}

/* The store storeid, its cf NULL with SM_ERR_NOTFOUND set. */
store_t find_store(sm1::session_t *s, uint64_t storeid) {
  // Look the store up by its CF, not its catalog row.
  store_t st = db_store(s->db, storeid);
  // Another session's temporary store is not there to this one.
  if (!st.cf || (st.owner && st.owner != s)) {
    set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
    return store_t{};
  }
  return st;
}

/* sm1::approxsize, minus the out-of-memory guard. */
int approxsize(sm1::session_t *s, uint64_t storeid, const char *lo,
               size_t lolen, const char *hi, size_t hilen, uint64_t *disk,
               uint64_t *mem, uint64_t *raw) {
  // Require a usable session and a store.
  if (check_session(s, "sm1_approxsize") != 0) {
    return -1;
  }
  store_t store = find_store(s, storeid);
  if (!store.cf) {
    return -1;
  }
  // Bound by version keys: a tail of zeros sorts before every
  // version of its userkey, so [lo, hi) holds every version of
  // every userkey in it. No bound is the store's first or last
  // possible key.
  std::string start =
      version_bound(lo ? rocksdb::Slice(lo, lolen) : rocksdb::Slice(), '\x00');
  std::string limit;
  if (hi) {
    limit = version_bound(rocksdb::Slice(hi, hilen), '\x00');
  } else {
    std::string top(sm1::max_keylen + 1, '\xff'); // above every userkey
    limit = version_bound(rocksdb::Slice(top), '\x00');
  }
  rocksdb::Range range(start, limit);

  // Sorted files only: the memtables are reported apart, since
  // they hold versions uncompressed. The files change only with the
  // tree's version, read first, so an estimate kept under it is one
  // RocksDB made of those files or newer ones.
  uint64_t version = 0;
  bool versioned =
      store.files &&
      store.rdb->GetIntProperty(
          store.cf, rocksdb::DB::Properties::kCurrentSuperVersionNumber,
          &version);
  uint64_t files = 0;
  if (!versioned || !store.files->find(start, limit, version, files)) {
    rocksdb::SizeApproximationOptions so;
    so.include_memtables = false;
    so.include_files = true;
    rocksdb::Status st =
        store.rdb->GetApproximateSizes(so, store.cf, &range, 1, &files);
    if (!st.ok()) {
      return set_status_error(st, "approximate store size");
    }
    if (versioned) {
      store.files->put(start, limit, version, files);
    }
  }
  *disk = files;
  // The files' bytes before compression, read only when asked: the
  // estimate of a table's rows (../STATISTICS.md §9.2) compares
  // them with memtable bytes.
  if (raw) {
    *raw = files_raw(store.rdb, store.cf, &range, 1, files);
  }
  // The memtables' share of a range of whole 2-byte prefixes, a heap's
  // or an index's: counted as written (memcount.h). Of any other
  // range, RocksDB's sample of its memtables.
  if ((!lo || lolen == 2) && (!hi || hilen == 2) && store.mem) {
    uint32_t from = lo ? key_prefix(std::string_view(lo, lolen)) : 0;
    uint32_t to = hi ? key_prefix(std::string_view(hi, hilen)) : 0x10000;
    // The sealed memtables RocksDB has not flushed yet: a seal and a
    // flush each raise the tree's version, so a count kept under it
    // is one RocksDB gave at that version or later.
    uint64_t unflushed = 0;
    if (!versioned || !store.files->find_unflushed(version, unflushed)) {
      store.rdb->GetIntProperty(
          store.cf, rocksdb::DB::Properties::kNumImmutableMemTable, &unflushed);
      if (versioned) {
        store.files->put_unflushed(version, unflushed);
      }
    }
    *mem = store.mem->bytes(from, to, unflushed);
    return 0;
  }
  uint64_t count = 0, bytes = 0;
  store.rdb->GetApproximateMemTableStats(store.cf, range, &count, &bytes);
  *mem = bytes;
  return 0;
}

} // namespace

/* The bytes of ranges in cf's files before compression; see memcount.h. */
uint64_t sm1_internal::files_raw(rocksdb::DB *db,
                                 rocksdb::ColumnFamilyHandle *cf,
                                 const rocksdb::Range *ranges, size_t n,
                                 uint64_t disk) {
  rocksdb::TablePropertiesCollection props;
  if (disk == 0 ||
      !db->GetPropertiesOfTablesInRange(cf, ranges, n, &props).ok()) {
    return disk;
  }
  // 1. Sum the touched files' blocks, and their keys and values
  //    before compression, each key less RocksDB's 8-byte tail. The
  //    blocks are the data's, the index's and the filter's, as a
  //    range over a whole file measures them all.
  // 2. Scale disk by the ratio of the two.
  uint64_t data = 0, plain = 0;
  for (const auto &[name, p] : props) {
    data += p->data_size + p->index_size + p->filter_size;
    plain += p->raw_key_size - 8 * p->num_entries + p->raw_value_size;
  }
  if (data == 0) {
    return disk;
  }
  return static_cast<uint64_t>(static_cast<double>(disk) * plain / data);
}

namespace {

/* An integer property of store, or 0 if RocksDB has none. */
uint64_t int_property(const store_t &store, const std::string &name) {
  uint64_t v = 0;
  return store.rdb->GetIntProperty(store.cf, name, &v) ? v : 0;
}

/* sm1::probes, minus the out-of-memory guard. */
int probes(sm1::session_t *s, uint64_t storeid, uint64_t *out) {
  // Require a usable session and a store.
  if (check_session(s, "sm1_probes") != 0) {
    return -1;
  }
  store_t store = find_store(s, storeid);
  if (!store.cf) {
    return -1;
  }
  uint64_t n = 0;
  // The active memtable, when it holds anything.
  if (int_property(store, rocksdb::DB::Properties::kNumEntriesActiveMemTable) >
      0) {
    n += 1;
  }
  // Each immutable memtable not yet flushed.
  n += int_property(store, rocksdb::DB::Properties::kNumImmutableMemTable);
  // Level 0's files overlap, so each is a probe; a lower level
  // is one probe if it has any file.
  int levels = store.rdb->NumberLevels(store.cf);
  for (int l = 0; l < levels; l++) {
    std::string v;
    if (!store.rdb->GetProperty(
            store.cf,
            rocksdb::DB::Properties::kNumFilesAtLevelPrefix + std::to_string(l),
            &v)) {
      continue;
    }
    uint64_t files = 0;
    std::from_chars(v.data(), v.data() + v.size(), files);
    n += l == 0 ? files : (files > 0 ? 1 : 0);
  }
  *out = n;
  return 0;
}

/*
 * sm1::compact, minus the out-of-memory guard. RocksDB looks at a flag to
 * know that it is to stop, and only the session's own thread can say
 * whether an interrupt stops its work, so that thread must not be in it:
 * 1. Run CompactRange() on a thread of its own.
 * 2. Wait for it, as sm_wait_work() does.
 * 3. At an interrupt that stops the work, set the flag. RocksDB ends at
 *    the next key it merges, and keeps the files it was to replace.
 * 4. Join the thread. Fail only if the compaction did not end well: one
 *    that was done as the flag was set has done its work.
 */
int compact(sm1::session_t *s, uint64_t storeid) {
  // Require a usable session and a store.
  if (check_session(s, "sm1_compact") != 0) {
    return -1;
  }
  store_t store = find_store(s, storeid);
  if (!store.cf) {
    return -1;
  }
  rocksdb::CompactRangeOptions opt;
  // Into the bottom level, without compacting again the files this
  // compaction writes there.
  opt.bottommost_level_compaction =
      rocksdb::BottommostLevelCompaction::kForceOptimized;
  // Other stores' compactions go on meanwhile.
  opt.exclusive_manual_compaction = false;
  std::atomic<bool> canceled{false};
  opt.canceled = &canceled;

  // What the two threads share, guarded by mu.
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  rocksdb::Status st;
  // The whole store, its memtables flushed first.
  std::thread worker([&] {
    rocksdb::Status r =
        store.rdb->CompactRange(opt, store.cf, nullptr, nullptr);
    std::lock_guard<std::mutex> guard(mu);
    st = r;
    done = true;
    cv.notify_one();
  });
  {
    std::unique_lock<std::mutex> lock(mu);
    sm_wait_pred_t is_done = [](void *arg) {
      return *static_cast<bool *>(arg);
    };
    if (SM_WAIT_INTERRUPTED ==
        sm_wait_work(&lock, &cv, is_done, &done, SM_FOREVER)) {
      canceled = true;
      if (s->db->test_compact_canceled) {
        s->db->test_compact_canceled();
      }
    }
  }
  // It has ended, or ends soon: it reads this function's variables.
  worker.join();
  if (canceled && st.IsIncomplete()) {
    return set_error(sm1::SM_ERR_INTERRUPTED, "compact store: interrupted");
  }
  if (!st.ok()) {
    return set_status_error(st, "compact store");
  }
  return 0;
}

/*
 * sm1::checkpoint, minus the out-of-memory guard: flush every memtable of
 * the session's database, so RocksDB can delete the logs that hold their
 * writes.
 * 1. Copy the stores under store_mu.  Each copy keeps its handle good if
 *    the store is dropped meanwhile.
 * 2. Flush each column family with no lock held, one after the other.
 *    RocksDB skips an empty memtable, and a dropped family holds no log.
 * 3. Before each flush, stop if an interrupt says so. What is flushed
 *    stays so, and the next checkpoint has less to do.
 */
int checkpoint(sm1::session_t *s) {
  // Require a usable session.
  if (check_session(s, "sm1_checkpoint") != 0) {
    return -1;
  }
  db_t *db = s->db;
  std::vector<store_t> stores;
  {
    // Hold store_mu shared while reading the map.
    std::shared_lock<std::shared_mutex> guard(db->store_mu);
    for (const auto &kv : db->stores) {
      // A temporary store has no log.
      if (!kv.second.owner) {
        stores.push_back(kv.second);
      }
    }
  }
  std::vector<rocksdb::ColumnFamilyHandle *> cfs = {db->cf_default, db->cf_txn,
                                                    db->cf_meta};
  for (const store_t &store : stores) {
    cfs.push_back(store.cf);
  }
  for (rocksdb::ColumnFamilyHandle *cf : cfs) {
    if (sm_should_stop()) {
      return set_error(sm1::SM_ERR_INTERRUPTED, "checkpoint: interrupted");
    }
    rocksdb::Status st = db->rdb->Flush(rocksdb::FlushOptions(), cf);
    if (!st.ok() && !st.IsColumnFamilyDropped()) {
      return set_status_error(st, "checkpoint");
    }
  }
  return 0;
}

} // namespace

/* Estimate the bytes of a key range, in files and in memtables. */
int sm1::approxsize(sm1::session_t *session, uint64_t storeid, const char *lo,
                    size_t lolen, const char *hi, size_t hilen, uint64_t &disk,
                    uint64_t &mem, uint64_t *raw) {
  return ::approxsize(session, storeid, lo, lolen, hi, hilen, &disk, &mem, raw);
}

/* Count the sorted runs a point lookup of a store may visit. */
int sm1::probes(sm1::session_t *session, uint64_t storeid, uint64_t &out) {
  return ::probes(session, storeid, &out);
}

/* Merge a store's memtables and levels into its bottom level. */
int sm1::compact(sm1::session_t *session, uint64_t storeid) {
  return ::compact(session, storeid);
}

/* Flush every memtable of the session's database. */
int sm1::checkpoint(sm1::session_t *session) { return ::checkpoint(session); }
