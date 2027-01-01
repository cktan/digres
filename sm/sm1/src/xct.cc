/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * xct.cc -- sm1::begin, sm1::commit, sm1::abort, and the commit
 * status table CF:txn (../DBMGR.md §6.5, §6.6, ../XCTMGR.md §4, §8.2).
 *
 * A transaction enters the active table when it allocates its
 * xid and leaves it at commit or abort. A commit runs in this
 * order (../XCTMGR.md §8.2):
 * 1. Claim a commit_ts from the sequencer.
 * 2. Write the status record.
 * 3. Move the xid from the active table into the commit cache.
 * 4. Publish, only after step 3.
 * Abort writes nothing: absence of a record resolves as dead
 * (../DBMGR.md §6.6).
 *
 * A retryable error (CONFLICT, DEADLOCK) aborts the transaction
 * on the engine's side before it is reported (../DBMGR.md §11).
 *
 * sm1::prepare moves the transaction into a database-owned object
 * registered under its gid, holding its locks, snapshot, and
 * SSI state; any session can then commit or abort it by gid,
 * and recovery rebuilds the same object from the PREPARED
 * record (../XCTMGR.md §10, ../DBMGR.md §9.1).
 */

#include "error.h"
#include "log.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm0_defer.h"
#include "ty.h"
#include "version.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <map>
#include <memory>
#include <vector>

#include <rocksdb/write_batch.h>

using namespace sm1_internal;

namespace {

/* CF:txn states (../DBMGR.md §6.5). */
constexpr uint8_t txn_prepared = 1;
constexpr uint8_t txn_committed = 2;
constexpr uint8_t txn_aborted = 3;

int finish_commit(sm1::session_t *s, bool prepared,
                  const commit_publish_t *publish);
void publish_commit(sm1::session_t *s, uint64_t commit_ts) noexcept;
int resolve(db_t *db, const std::string &gid, uint64_t xid, bool commit_it);
bool pending_prepared(sm1::session_t *s);

/*
 * The on_commit functions of the transaction this thread has just
 * committed, kept by the commit for its entry point to run once it
 * has left sm1.
 */
thread_local std::vector<std::function<void()>> committed_fns;

/*
 * The commit_ts of the transaction this thread has just committed, 0 if
 * it wrote nothing (sm1::committed_ts).
 */
thread_local uint64_t committed_ts = 0;

/*
 * The stores the transaction this thread has just committed dropped
 * with locked (sm1::rmstore), for its entry point to hand to the
 * calling session's sm1::finish_drops.
 */
thread_local std::vector<
    std::pair<uint64_t, std::shared_ptr<std::atomic<bool>>>>
    committed_drops;

/* Hand the stores the commit dropped under a lock to session. */
void take_committed_drops(sm1::session_t *session) {
  if (nullptr != session) {
    session->drops_due.insert(session->drops_due.end(), committed_drops.begin(),
                              committed_drops.end());
  }
  committed_drops.clear();
}

/*
 * Run what the commit kept, newest first, as the caller's code:
 * outside sm1 and outside any transaction.
 */
void run_committed_fns() {
  // Take them first: one may commit a transaction of its own.
  std::vector<std::function<void()>> fns;
  fns.swap(committed_fns);
  // A function that commits another transaction changes committed_ts:
  // each function sees this commit's, and the caller after them.
  const uint64_t ts = committed_ts;
  for (auto fn = fns.rbegin(); fn != fns.rend(); ++fn) {
    committed_ts = ts;
    (*fn)();
  }
  committed_ts = ts;
}

/*
 * Resolve the session's own prepared transaction, from its
 * sm1::commit or sm1::abort. Another session may resolve it first,
 * even between the caller's check and this call; the session
 * then simply has no transaction, as if it had seen that. While
 * another resolver holds it, the session keeps the gid and fails
 * with SM_ERR_NOTFOUND, to try again if that resolver fails.
 */
int resolve_own(sm1::session_t *s, bool commit_it) {
  // Resolve the transaction by gid.
  if (resolve(s->db, s->prepared_gid, s->prepared_xid, commit_it) != 0) {
    // A held entry is still in doubt: only an absent entry ends it.
    if (sm1::SM_ERR_NOTFOUND == sm1::errnum() && !pending_prepared(s)) {
      return set_error(sm1::SM_ERR_NOTRANS, "no active transaction");
    }
    // Still in doubt: the session keeps the gid, to try again.
    return -1;
  }
  // Resolved: the session no longer refers to the gid.
  s->prepared_gid.clear();
  return 0;
}

/*
 * Whether the session's prepared transaction is still in doubt.
 * Once some session has resolved it, the session forgets the gid
 * and has no transaction at all.
 */
bool pending_prepared(sm1::session_t *s) {
  // No prepared transaction on this session.
  if (s->prepared_gid.empty()) {
    return false;
  }
  // Hold prepared_mu while reading the registry.
  std::lock_guard<std::mutex> guard(s->db->prepared_mu);
  // Still registered: still in doubt. Another's under the same gid is not.
  auto it = s->db->prepared.find(s->prepared_gid);
  if (it != s->db->prepared.end() && it->second.xid == s->prepared_xid) {
    return true;
  }
  // Resolved elsewhere: forget the gid.
  s->prepared_gid.clear();
  return false;
}

/* The CF:txn key of xid. */
std::string txn_key(uint64_t xid) {
  std::string k;
  // The xid, big-endian, so records sort by xid.
  sm0::put_be64(k, xid);
  return k;
}

/* Remove xid from the active table: its versions now resolve dead. */
void leave_active(db_t *db, uint64_t xid) {
  {
    // Hold txn_mu while editing the active table.
    std::lock_guard<std::mutex> guard(db->txn_mu);
    // Its versions now resolve through CF:txn, or as dead.
    db->active.erase(xid);
    db->xid_owner.erase(xid);
  }
  // Writers waiting for it look again (../LOCKMGR.md §1.11).
  lock_wake(db, xid, false);
}

/* The first of the two slots of xid's set in the commit cache. */
db_t::cache_slot_t *cache_set(db_t *db, uint64_t xid) {
  // xids are sparse -- one counter hands out every timestamp --
  // so mix the bits before taking the set.
  uint64_t h = xid * 0x9e3779b97f4a7c15ULL;
  return &db->cache[2 * ((h >> 32) % db->cache_sets)];
}

/*
 * Put xid's commit_ts in the commit cache, with txn_mu held. It
 * takes the slot in its set that holds the smaller xid, so a
 * lookup of an old transaction never pushes out the newer entry
 * of the two (../XCTMGR.md §9.3). Eviction cannot change an
 * answer: the status record was written before any entry is made.
 */
void cache_put_locked(db_t *db, uint64_t xid, uint64_t commit_ts) noexcept {
  db_t::cache_slot_t *set = cache_set(db, xid);
  // Already cached, by a commit or by another reader: keep it.
  if (set[0].xid == xid || set[1].xid == xid) {
    return;
  }
  // The slot of the smaller xid, an empty one, holding 0, first.
  db_t::cache_slot_t *victim = set[0].xid <= set[1].xid ? &set[0] : &set[1];
  victim->xid = xid;
  victim->commit_ts = commit_ts;
}

/* The commit_ts cached for xid, with txn_mu held; false if none. */
bool cache_get_locked(db_t *db, uint64_t xid, uint64_t *commit_ts) {
  db_t::cache_slot_t *set = cache_set(db, xid);
  for (int i = 0; i < 2; i++) {
    if (set[i].xid == xid) {
      *commit_ts = set[i].commit_ts;
      return true;
    }
  }
  return false;
}

/*
 * Move xid from the active table into the commit cache, with txn_mu
 * held. It never throws: running out of memory aborts the process
 * (env.cc's new-handler).
 */
void enter_cache_locked(db_t *db, uint64_t xid, uint64_t commit_ts) noexcept {
  // No longer in flight.
  db->active.erase(xid);
  db->xid_owner.erase(xid);
  // Cache its commit_ts by xid.
  cache_put_locked(db, xid, commit_ts);
}

/*
 * Keep the session's store handles weakly from now on: its next lookup of
 * a store takes the handle back. For a session that has let go of its
 * locks: it then keeps no store's files after a drop (sm1::finish_drops).
 * No entry goes, so a reference to one stays good.
 */
void weaken_store_handles(sm1::session_t *s) {
  for (auto &kv : s->store_handles) {
    if (kv.second.store.hold) {
      kv.second.weak = kv.second.store.hold;
      kv.second.store.hold.reset();
    }
  }
}

/*
 * Forget the transaction; the session has none afterwards. Its
 * snapshot stops holding back gc_watermark.
 */
void reset(sm1::session_t *s) {
  // Stop holding back the GC watermark.
  if (s->snapshot_registered) {
    // Unregister the snapshot.
    db_release_snapshot(s->db, s->snapshot_ts);
    s->snapshot_registered = false;
  }
  // No active transaction, and none of its state.
  s->active = false;
  // A time the host started stays: sm's own transactions end here too.
  if (!s->clock_hosted) {
    s->xact_start = INT64_MIN;
  }
  s->xid = 0;
  s->seq = 0;
  s->seq_hwm = 0;
  s->wts_hi = 0;
  s->created.clear();
  s->dropped.clear();
  s->dropped_locked.clear();
  s->dropped_seqs.clear();
  s->temp_touched = false;
  s->logged = false;
  s->loaded_stores.clear();
  s->temp_seqs_made.clear();
  s->temp_seqs_dropped.clear();
  s->undo.clear();
  s->undo_bytes = 0;
  // A commit or a prepare keeps the files; an abort unlinked them.
  // Their pending keys were erased, or went with a prepare.
  s->fs_files.clear();
  s->fs_pending.clear();
  s->fs_puts.clear();
  // Its files still open to append to are closed.
  fileset_close_appends(s, 0);
  // Its on_commit functions go with it, run or not.
  s->on_commit.clear();
  // The savepoints end with the transaction.
  s->savepoints.clear();
  s->lost_marks = 0;
  // So does the statement snapshot (../XCTMGR.md §5).
  s->stmt_pinned = false;
  s->stmt_taken = false;
  s->stmt_snapshot_ts = 0;
  s->stmt_marked = false;
  s->stmt_seq = 0;
  s->view_latest = false;
  s->view_taken = false;
  s->view_ts = 0;
  s->over_moved_in = false;
  // Its store handles of an older store map go (../DBMGR.md).
  uint64_t version = s->db->stores_version.load(std::memory_order_acquire);
  std::erase_if(s->store_handles,
                [&](const auto &kv) { return kv.second.version != version; });
  // The rest it keeps weakly, so an idle session holds no store's
  // files after a drop.
  weaken_store_handles(s);
}

/*
 * Drop a store the transaction created. A permanent one is under the
 * X its sm1::mkstore took; a temporary one takes no lock until now, so
 * it takes X for its drop (../LOCKMGR.md §2.3), and is the session's
 * no longer.
 */
void drop_created_store(sm1::session_t *s, uint64_t storeid) {
  if (s->temp_stores.erase(storeid)) {
    lock_store(s, storeid, sm1::SM_LOCKMODE_EX, false);
  }
  db_drop_store_cf(s->db, storeid);
}

/*
 * Drop the column families this transaction created, newest
 * first (../DBMGR.md §7.6). A failure leaves an orphan CF with no catalog
 * row, which the startup sweep (../DBMGR.md §7.6 step 6) is meant to catch.
 */
void drop_created(sm1::session_t *s) {
  // Drop each created CF, newest first.
  for (auto it = s->created.rbegin(); it != s->created.rend(); ++it) {
    drop_created_store(s, *it);
  }
}

/*
 * Drop the temporary stores the committing transaction dropped
 * (TEMPTABLE.md §3.2): its cursors are closed, and no other session
 * could read them. Its dropped temporary sequences go with them.
 */
void drop_temp_dropped(sm1::session_t *s) noexcept {
  for (uint64_t storeid : s->dropped) {
    if (s->temp_stores.erase(storeid)) {
      db_drop_store_cf(s->db, storeid);
    }
  }
  for (const std::string &name : s->temp_seqs_dropped) {
    s->temp_seqs.erase(name);
  }
}

/*
 * Take out the temporary sequences the transaction made from the
 * from'th on, newest first, as it ends without committing or rolls
 * back past them.
 */
void drop_temp_seqs_made(sm1::session_t *s, size_t from) {
  while (s->temp_seqs_made.size() > from) {
    s->temp_seqs.erase(s->temp_seqs_made.back());
    s->temp_seqs_made.pop_back();
  }
}

/*
 * End the transaction without committing (../XCTMGR.md §4.4).
 * 1. Close its cursors.
 * 2. Take it out of the active table, so its versions resolve dead.
 * 3. Drop the stores it created.
 * 4. Release its locks.
 */
void discard(sm1::session_t *s) {
  // A load still open ends here, and its files with it.
  load_discard(s);
  // So do the file set files it wrote: no committed key names them.
  fileset_discard(s, 0, 0);
  // Close the transaction's cursors, and let go of its lent row.
  xct_end_scans(s);
  sm1::unpin(&s->readpin);
  ssi_end(s); // an aborted node constrains nobody: freed
  // Take a writer out of the active table: its versions die.
  if (s->xid != 0) {
    leave_active(s->db, s->xid);
  }
  // Drop the stores it created, and its temporary sequences.
  drop_created(s);
  drop_temp_seqs_made(s, 0);
  // Release its locks.
  lock_release_all(s);
  // Forget the transaction.
  reset(s);
}

/* sm1::stmt_begin, minus the out-of-memory guard. */
int stmt_begin(sm1::session_t *s) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // Turn statement snapshots on, and end any statement running.
  s->stmt_pinned = true;
  // The next read takes the new statement's snapshot (../XCTMGR.md §5).
  s->stmt_taken = false;
  s->stmt_snapshot_ts = 0;
  // Its reads see the transaction's own writes made before now.
  s->stmt_marked = true;
  s->stmt_seq = s->seq;
  return 0;
}
/* sm1::stmt_advance, minus the out-of-memory guard. */
int stmt_advance(sm1::session_t *s) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // Move the mark only: the snapshot stays the statement's (../XCTMGR.md §5).
  if (s->stmt_marked) {
    s->stmt_seq = s->seq;
  }
  return 0;
}

/*
 * The mark at depth, or NULL with the error set. Depth counts
 * from 1 at the outermost savepoint (../XCTMGR.md §6).
 */
sm1::session_t::mark_t *mark_at(sm1::session_t *s, int depth) {
  // Reject a depth outside the stack.
  if (depth < 1 || static_cast<size_t>(depth) > s->savepoints.size()) {
    set_error(sm1::SM_ERR_NOSAVEPOINT,
              "no savepoint at depth {}; the stack holds {}", depth,
              s->savepoints.size());
    return nullptr;
  }
  return &s->savepoints[depth - 1];
}

/* Free the session's undo list, not just empty it: it may be large. */
void undo_free(sm1::session_t *s) {
  std::vector<sm1::session_t::undo_t>().swap(s->undo);
  s->undo_bytes = 0;
}

/* sm1::savepoint, minus the out-of-memory guard. */
int savepoint(sm1::session_t *s) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // A load is whole: a mark inside it could not undo its keys
  // after the mark apart from those before (BULKLOAD.md §3.5).
  if (s->loader) {
    return set_error(sm1::SM_ERR_INVALID,
                     "a savepoint cannot be set with a bulk load open");
  }
  // Refuse to nest deeper than the limit.
  if (s->savepoints.size() >= sm1::max_savepoints) {
    return set_error(sm1::SM_ERR_INVALID, "savepoint stack is full at {}",
                     sm1::max_savepoints);
  }
  // Mark the current positions; the mark goes on top.
  sm1::session_t::mark_t m;
  m.undo = s->undo.size();
  m.seq_hwm = s->seq_hwm;
  m.created = s->created.size();
  m.dropped = s->dropped.size();
  m.dropped_locked = s->dropped_locked.size();
  m.dropped_seqs = s->dropped_seqs.size();
  m.temp_seqs_made = s->temp_seqs_made.size();
  m.temp_seqs_dropped = s->temp_seqs_dropped.size();
  m.scan_id = s->next_scan_id;
  m.on_commit = s->on_commit.size();
  m.loaded_stores = s->loaded_stores.size();
  m.fs_files = s->fs_files.size();
  m.fs_pending = s->fs_pending.size();
  m.fs_puts = s->fs_puts.size();
  m.fs_appends = s->fs_appends.size();
  // Mark the lock list: only this session's thread changes it.
  m.locks = s->locks.mark();
  s->savepoints.push_back(m);
  // The new mark's depth.
  return static_cast<int>(s->savepoints.size());
}

/* sm1::forget, minus the out-of-memory guard. */
int forget(sm1::session_t *s, int depth) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // Require a mark at that depth.
  if (!mark_at(s, depth)) {
    return -1;
  }
  // Drop it and every mark inside it; the writes stay, and so
  // do the locks (../XCTMGR.md §6).
  s->savepoints.resize(static_cast<size_t>(depth) - 1);
  // A lost mark that is forgotten is no longer counted.
  s->lost_marks = std::min(s->lost_marks, s->savepoints.size());
  // With no mark left that can be rolled back to, no rollback
  // can reach the writes listed.
  if (s->savepoints.size() == s->lost_marks) {
    undo_free(s);
  }
  return 0;
}

/*
 * The range [first, end) that holds every version of store, below its
 * pages, which no transaction wrote (../BTREEINDEX.md §2): 0, 1 if it
 * holds none, or -1 with the error set.
 */
int store_range(const store_t &store, std::string &first, std::string &end) {
  rocksdb::ReadOptions ro;
  rocksdb::Slice pages(&key_class_page, 1);
  ro.iterate_upper_bound = &pages;
  ro.total_order_seek = true;
  std::unique_ptr<rocksdb::Iterator> it(store.rdb->NewIterator(ro, store.cf));
  it->SeekToFirst();
  if (it->Valid()) {
    first = it->key().ToString();
    it->SeekToLast();
  }
  if (!it->Valid()) {
    return it->status().ok()
               ? 1
               : set_status_error(it->status(), "roll back to savepoint");
  }
  // Just past the last key: no key sorts between it and itself
  // with a zero byte added.
  end = it->key().ToString();
  end.push_back('\0');
  return 0;
}

/*
 * Doom the transaction a rollback failed for, keeping the error set:
 * the writes it was to undo are still there, so every later call but
 * an abort fails (../XCTMGR.md §6).
 */
int doom(sm1::session_t *s) {
  s->doom_msg = sm1::errmsg();
  s->doomed = sm1::SM_ERR_DOOMED;
  return -1;
}

/* sm1::rollback, minus the out-of-memory guard. */
int rollback(sm1::session_t *s, int depth) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // A load is whole, and its loader is its caller's to close
  // (BULKLOAD.md §3.5).
  if (s->loader) {
    return set_error(sm1::SM_ERR_INVALID,
                     "a savepoint cannot be rolled back to with a bulk "
                     "load open");
  }
  // Require a mark at that depth.
  sm1::session_t::mark_t *mp = mark_at(s, depth);
  if (!mp) {
    return -1;
  }
  // Fail at a mark whose undo list was dropped at the cap: the
  // versions to delete are no longer known (§6.5).
  if (static_cast<size_t>(depth) <= s->lost_marks) {
    set_error(sm1::SM_ERR_UNDOLIMIT,
              "savepoint {} can no longer be rolled back to: the "
              "transaction passed savepoint_undo_bytes",
              depth);
    return doom(s);
  }
  // Copy it: the stack is truncated before it is used below.
  const sm1::session_t::mark_t m = *mp;
  // The shared database object.
  db_t *db = s->db;

  // Delete exactly the versions written since the mark, in one
  // batch for each instance that holds some (TEMPTABLE.md §3.1). If
  // one fails the transaction is doomed: some deletes may be written
  // and others not.
  std::map<rocksdb::DB *, rocksdb::WriteBatch> batches;
  // The chained keys written after the mark, put back below.
  std::vector<const sm1::session_t::undo_t *> chained;
  // Queue a delete for each version written after the mark.
  for (size_t i = s->undo.size(); i-- > m.undo;) {
    // The next undo entry, newest first.
    const sm1::session_t::undo_t &u = s->undo[i];
    if (u.chained) {
      chained.push_back(&u);
      continue;
    }
    // Find its store.
    store_t store = db_store(db, u.storeid);
    // Skip a CF already dropped.
    if (store.cf) {
      // Erase the exact version: key, its wts, its seq. It was put
      // once, so by a SingleDelete, as every version key is erased
      // (../PURGE_PLAN.md §3).
      std::string vkey = version_key(u.key, u.wts, u.seq, u.cls);
      batches[store.rdb].SingleDelete(store.cf, vkey);
      // The tombstone is in the memtable, written or not below: a
      // failed write fails the transaction, which aborts.
      count_write(store, u.key, vkey.size());
    }
  }
  // Empty each store loaded since the mark: a load lists no key,
  // and the store holds only what the transaction wrote since it
  // opened the load (BULKLOAD.md §3.5). One made since the mark is
  // dropped below instead.
  for (size_t i = m.loaded_stores; i < s->loaded_stores.size(); i++) {
    uint64_t storeid = s->loaded_stores[i];
    if (std::find(s->created.begin() + m.created, s->created.end(), storeid) !=
        s->created.end()) {
      continue;
    }
    store_t store = db_store(db, storeid);
    std::string first, end;
    int rc = store.cf ? store_range(store, first, end) : 1;
    if (rc < 0) {
      return doom(s);
    }
    if (rc == 0) {
      batches[store.rdb].DeleteRange(store.cf, first, end);
      rocksdb::Slice userkey = version_userkey(first);
      count_write(store, std::string_view(userkey.data(), userkey.size()),
                  first.size() + end.size());
    }
  }
  // Apply each instance's deletes in one write.
  for (auto &kv : batches) {
    // The temporary instance is never logged.
    rocksdb::WriteOptions wo;
    wo.disableWAL = kv.first == db->tmp;
    rocksdb::Status st = kv.first->Write(wo, &kv.second);
    if (!st.ok()) {
      set_status_error(st, "roll back to savepoint");
      return doom(s);
    }
  }

  // Put back each chained key written after the mark, to the version
  // in effect at it, under its latch (../ROWSTORE.md §4.7). A key written
  // twice finds nothing left to undo the second time.
  for (const sm1::session_t::undo_t *u : chained) {
    store_t store = db_store(db, u->storeid);
    // A store made since the mark is dropped below.
    if (!store.chained) {
      continue;
    }
    std::lock_guard<std::mutex> latch(lock_latch(db, u->storeid, u->key));
    if (chain_restore(db, store, u->key, s->xid, m.seq_hwm) != 0) {
      return doom(s);
    }
  }

  // Close the cursors opened after the mark: their snapshot
  // and frozen seq_hwm would still admit the undone versions.
  // Each stays the session's, failing every read, until its
  // caller ends it: one that is used again gets an error, not
  // freed memory.
  for (sm1::scan_t *c : s->scans) {
    // Opened after the mark, and not closed by a rollback yet.
    if (c->id > m.scan_id && !c->rolled_back) {
      scan_release(c);
      c->rolled_back = true;
    }
  }
  // And every batch iterator's: the stores made after the mark go
  // below, and the next batch read makes a new iterator.
  batch_iters_release(s);
  // And the session's own read pin, as an abort or a commit lets go of
  // it: its iterator may be on a store dropped below. No iterator opened
  // before the rollback serves a read after it.
  sm1::unpin(&s->readpin);
  s->write_gen++;

  // Drop the stores created after the mark, newest first.
  for (size_t i = s->created.size(); i-- > m.created;) {
    drop_created_store(s, s->created[i]);
  }
  // Forget those stores.
  s->created.resize(m.created);
  s->dropped.resize(m.dropped); // the undo restored their rows
  s->dropped_locked.resize(m.dropped_locked);
  s->dropped_seqs.resize(m.dropped_seqs); // and their sequences
  // Temporary sequences made after the mark go; dropped ones stay.
  drop_temp_seqs_made(s, m.temp_seqs_made);
  s->temp_seqs_dropped.resize(m.temp_seqs_dropped);
  // Drop the on_commit functions added after the mark.
  s->on_commit.resize(m.on_commit);
  // The loads since the mark are undone.
  s->loaded_stores.resize(m.loaded_stores);
  // Unlink the file set files written since the mark: their keys
  // are gone with the undo list above.
  fileset_close_appends(s, m.fs_appends);
  fileset_discard(s, m.fs_files, m.fs_pending);
  s->fs_puts.resize(m.fs_puts); // their keys are gone with the undo

  // Stop counting the entries undone.
  for (size_t i = m.undo; i < s->undo.size(); i++) {
    s->undo_bytes -= sizeof(sm1::session_t::undo_t) + s->undo[i].key.size();
  }
  // Rewind seq with seq_hwm, so the own versions still in
  // effect are exactly seqs 1..seq_hwm (../XCTMGR.md §6).
  s->undo.resize(m.undo);
  // The last write still in effect: the one before the mark,
  // which the list does not hold if no savepoint was set then.
  s->seq_hwm = m.seq_hwm;
  // The next write reuses the undone seqs.
  s->seq = s->seq_hwm;
  // A statement's mark must stay below them: they are its own
  // writes again (../XCTMGR.md §5).
  s->stmt_seq = std::min(s->stmt_seq, s->seq);

  // Keep no store's files once its lock goes below: another session
  // may drop the store then, while this transaction goes on.
  weaken_store_handles(s);
  // Give back the locks taken after the mark; nobody saw our
  // intent on those rows.
  lock_release_from(s, m.locks);
  // Writers waiting for this transaction look again: the
  // versions they waited on may be gone (../LOCKMGR.md §1.10).
  lock_wake(db, s->xid, true);
  // The mark survives, so it can be rolled back to again; the
  // marks set inside it are gone with the work they covered.
  s->savepoints.resize(static_cast<size_t>(depth));
  return 0;
}

/* The wall clock now, as a timestamptz: microseconds since 2000-01-01 UTC. */
static int64_t wall_clock_timestamptz() {
  // Seconds from 1970-01-01 to 2000-01-01.
  const int64_t unix_to_pg_epoch = 946684800;
  struct timespec ts;

  // The transaction's time is a calendar time, not the monotonic clock.
  clock_gettime(CLOCK_REALTIME, &ts);
  return ((int64_t)ts.tv_sec - unix_to_pg_epoch) * 1000000 + ts.tv_nsec / 1000;
}

/* sm1::begin, minus the out-of-memory guard. */
int begin(sm1::session_t *s, sm1::xctlevel_t level, bool read_only) {
  // Reject a NULL session.
  if (!s) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_begin: session is NULL");
  }
  // Refuse a second transaction.
  if (s->active) {
    return set_error(sm1::SM_ERR_INTRANS, "a transaction is already active");
  }
  // Refuse while this session's prepared transaction is in doubt.
  if (pending_prepared(s)) {
    return set_error(sm1::SM_ERR_INTRANS,
                     "the session's transaction is prepared as {}",
                     s->prepared_gid.c_str());
  }
  // Reject an unknown isolation level.
  if (level != sm1::xctlevel_t::read_committed &&
      level != sm1::xctlevel_t::repeatable_read &&
      level != sm1::xctlevel_t::serializable) {
    return set_error(sm1::SM_ERR_INVALID, "unknown isolation level {}",
                     (int)level);
  }
  // Clear any state of an earlier transaction.
  reset(s);
  // Free the cursors it ended that their callers did not.
  xct_free_scans(s);
  // Record the level, and whether it may write.
  s->level = level;
  s->read_only = read_only;
  // Record begin order, for deadlock victim choice.
  s->begin_seq = ++s->db->begin_seq;
  // A new transaction starts undoomed.
  s->doomed = 0;
  s->doom_msg.clear();
  // Take the snapshot: the current visible_ts (../XCTMGR.md §2.1). Read
  // committed also counts in the watermark at this one, for
  // its whole life (../GC.md §1).
  s->snapshot_ts = db_take_snapshot(s->db);
  // The start time is the time the host started the clock, or else the time
  // of the first snapshot of the transaction.
  if (!s->clock_hosted) {
    s->xact_start = wall_clock_timestamptz();
  }
  // Let ty on this thread read the start time through the session, unless
  // ty reads the clock of a session that has a transaction or a host.
  if (!s->clock_hosted) {
    const int64_t *held = ty_xact_clock();

    if (nullptr == held || INT64_MIN == *held) {
      ty_set_xact_clock(&s->xact_start);
    }
  }
  // The snapshot now counts in the watermark.
  s->snapshot_registered = true;
  // Give a SERIALIZABLE transaction its SSI node.
  ssi_begin(s);
  // The transaction is active.
  s->active = true;
  return 0;
}

/*
 * Run what a commit publishes; its mutex is held. Past the commit point, so
 * nothing may throw (publish_commit()).
 */
void run_publish(const commit_publish_t &p) noexcept { p.fn(); }

/*
 * sm1::commit, minus the out-of-memory guard; publish is what it puts into
 * memory, or nullptr.
 */
int commit(sm1::session_t *s, const commit_publish_t *publish) {
  // A prepared transaction on this session: resolve it by gid.
  if (s && !s->active && pending_prepared(s)) {
    // The coordinator's commit decision, on the preparing session.
    return resolve_own(s, true);
  }
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // A load's rows are not in the database until it is closed.
  if (s->loader) {
    return set_error(sm1::SM_ERR_INVALID,
                     "a transaction with a bulk load open cannot commit");
  }
  // Close cursors first, releasing their snapshots and
  // narrowing their SIREAD ranges before validation (../XCTMGR.md §8.2).
  // The lent row goes with them: the transaction ends here.
  xct_end_scans(s);
  sm1::unpin(&s->readpin);
  // The shared database object.
  db_t *db = s->db;
  // No xid: the transaction never wrote.
  if (s->xid == 0) {
    // Read-only: nothing to publish. Under SSI it ended just
    // after the current visible_ts (../XCTMGR.md §7.4).
    if (ssi_precommit(s, db->visible_ts.load() + 1) != 0) {
      // Not serializable: fail, and the engine aborts it.
      return xct_fail_retryable(s, sm1::SM_ERR_SERIALIZATION,
                                "not serializable");
    }
    // What it changed in memory alone, before its locks go.
    if (publish) {
      std::unique_lock<std::shared_mutex> shared(publish->mu);
      run_publish(*publish);
    }
    // Keep the committed SSI node for its overlaps.
    ssi_end(s);
    // It may have dropped a temporary store, which writes nothing:
    // under its X, so no work on the store meets the drop.
    drop_temp_dropped(s);
    // It may have written files of a temporary store's file sets and put
    // no key, which takes no xid: they go.
    if (!s->fs_pending.empty()) {
      fileset_committed(s);
    }
    // Release its locks: a transaction that never wrote can
    // still hold them, through sm1::lock_row or
    // sm1::lock_oid (../LOCKMGR.md §3.2).
    lock_release_all(s);
    // Keep its on_commit functions for the entry point to run.
    committed_fns.swap(s->on_commit);
    // It wrote nothing: no commit_ts.
    committed_ts = 0;
    // Forget the transaction.
    reset(s);
    return 0;
  }

  // Claim commit_ts, validate under SSI, write the record, publish,
  // and release (../XCTMGR.md §8.2).
  int rc = finish_commit(s, false, publish);
  if (rc < 0) {
    // The claim failed and no record was queued: the transaction is
    // dead.
    discard(s);
    return -1;
  }
  if (1 == rc) {
    // SSI failed it before the commit point; its commit_ts goes
    // unused (../XCTMGR.md §7.4).
    return xct_fail_retryable(s, sm1::SM_ERR_SERIALIZATION, "not serializable");
  }
  return 0;
}

/*
 * Claim commit_ts, validate, and join the commit queue, in one hold
 * of commit_mu (../XCTMGR.md §8.2): 0, with lead set if the caller
 * is to lead the next batch; 1 if SSI fails the transaction; -1 if
 * the claim fails. On 1 or -1 nothing is queued.
 * 1. Claim commit_ts, under its lease.
 * 2. A prepared transaction, validated at its prepare, records its
 *    end; another is validated under SSI with commit_ts.
 * 3. Raise last_ddl_ts if it made or dropped a store: before its
 *    publication, which a leader may make at once.
 * 4. Build the COMMITTED record, and append the entry at the tail.
 * 5. Lead if no commit leads.
 */
int enter_queue(sm1::session_t *s, commit_entry_t &e, bool prepared,
                bool &lead) {
  db_t *db = s->db;
  // Hold commit_mu: the queue stays in commit_ts order, and no
  // claimed commit_ts is outside it.
  std::lock_guard<std::mutex> guard(db->commit_mu);
  uint64_t commit_ts;
  if (db_alloc_ts(db, &commit_ts) != 0) {
    return -1;
  }
  if (prepared) {
    // Validated at prepare: the node only learns its end.
    ssi_prepared_committed(s, commit_ts);
  } else if (ssi_precommit(s, commit_ts) != 0) {
    return 1;
  }
  // A commit that made or dropped a store raises last_ddl_ts
  // before its commit_ts is published, so no store cache trusts an
  // entry across it (../DBMGR.md §7). A prepared one restored from
  // the log has both lists from its record (../DBMGR.md §6.5).
  if (!s->created.empty() || !s->dropped.empty()) {
    uint64_t ddl_ts = db->last_ddl_ts.load();
    while (ddl_ts < commit_ts &&
           !db->last_ddl_ts.compare_exchange_weak(ddl_ts, commit_ts)) {
    }
  }
  // The COMMITTED record: state, snapshot, commit_ts.
  e.xid = s->xid;
  e.commit_ts = commit_ts;
  // A prepared transaction wrote no temporary store, so it is logged.
  e.logged = prepared || s->logged;
  e.record[0] = static_cast<char>(txn_committed);
  uint64_t be = sm0::to_be64(s->snapshot_ts);
  memcpy(e.record + 1, &be, sizeof(be));
  be = sm0::to_be64(commit_ts);
  memcpy(e.record + 1 + sizeof(be), &be, sizeof(be));
  // Join the queue, newest.
  if (db->commit_tail) {
    db->commit_tail->next = &e;
  } else {
    db->commit_head = &e;
  }
  db->commit_tail = &e;
  lead = !db->commit_leading;
  db->commit_leading = true;
  return 0;
}

/*
 * Write, sync and publish a batch of the commit queue, as its leader,
 * whose own entry is self; then hand the next batch on
 * (../XCTMGR.md §8.2).
 * 1. Take the whole queue, under commit_mu: the batch.
 * 2. Write the batch's records in one WriteBatch, unsynced, in
 *    commit_ts order.
 * 3. Sync the WAL, unless durability was traded away, or no
 *    transaction of the batch wrote the WAL: one that wrote only
 *    temporary stores keeps nothing a crash would not lose.
 * 4. If a commit of the batch publishes to memory (sm1::commit with a
 *    publish function), take the mutex of that memory. Its readers, and a
 *    later commit's publish, wait from here, and not for the sync: a
 *    session may find a commit from step 5 on, before it is published.
 * 5. Under commit_mu, and in one hold of txn_mu, enter each commit into
 *    the commit cache, so a reader that misses its xid in the active
 *    table finds it (../DBMGR.md §6.6); and raise visible_ts to one below
 *    the queue's first commit_ts, or to global_ts - 1 if the queue is
 *    empty. A session that finds a commit by its xid, as a writer that
 *    waited for it does, so finds it visible.
 * 6. Still under commit_mu, hand the next batch to the queue's first
 *    commit, if any.
 * 7. Wake the next leader first, as the WAL idles until it runs, then the
 *    writers that wait for the batch's xids.
 * 8. Run the batch's publishes, in commit_ts order, and let the memory's
 *    mutex go.
 * 9. Wake the batch's other commits, which then release their locks.
 *
 * A failed write or sync aborts the process: the batch's outcome is
 * unknown, and WAL replay decides (../XCTMGR.md §8.3). A WriteBatch
 * reaches the WAL whole or not at all.
 */
void lead_batch(db_t *db, commit_entry_t *self) {
  commit_entry_t *batch = nullptr;
  {
    // Hold commit_mu to take the queue.
    std::lock_guard<std::mutex> guard(db->commit_mu);
    batch = db->commit_head;
    db->commit_head = nullptr;
    db->commit_tail = nullptr;
  }
  rocksdb::WriteBatch wb;
  rocksdb::Status st;
  bool logged = false;
  for (commit_entry_t *e = batch; nullptr != e && st.ok(); e = e->next) {
    logged = logged || e->logged;
    // Let a test stall or fail a commit's record.
    if (db->test_before_commit) {
      st = db->test_before_commit(e->commit_ts);
    }
    if (st.ok()) {
      uint64_t be = sm0::to_be64(e->xid);
      st = wb.Put(
          db->cf_txn,
          rocksdb::Slice(reinterpret_cast<const char *>(&be), sizeof(be)),
          rocksdb::Slice(e->record, sizeof(e->record)));
    }
  }
  // Write the records unsynced: a synced write in RocksDB's queue
  // makes the writes grouped with it wait for its sync (../DBMGR.md).
  if (st.ok()) {
    st = db->rdb->Write(rocksdb::WriteOptions(), &wb);
  }
  if (!st.ok()) {
    fatal("database {}: commit record write failed, so the outcome of "
          "the commits it carries is unknown: {}. The process is "
          "aborting; reopen the database: WAL replay recovers every "
          "committed transaction.",
          db->name.c_str(), st.ToString().c_str());
  }
  // Sync the WAL past the records: the commit point. Until then each
  // xid is in the active table, so no reader takes a record for a
  // commit. A batch that wrote only temporary stores skips it: a later
  // sync covers its records, the WAL being one sequence.
  if (db->durability_sync && logged) {
    // Let a test stall or fail the sync.
    if (db->test_before_sync) {
      st = db->test_before_sync();
    }
    // FlushWAL(true) writes the WAL buffer of manual_wal_flush out
    // first, which SyncWAL() alone leaves unsynced.
    if (st.ok()) {
      st = db->rdb->FlushWAL(true);
    }
    if (!st.ok()) {
      fatal("database {}: WAL sync failed, so the outcome of the commits "
            "it covers is unknown: {}. The process is aborting; reopen "
            "the database: WAL replay recovers every committed "
            "transaction.",
            db->name.c_str(), st.ToString().c_str());
    }
  }
  // Readers of the memory the batch publishes to wait from here, so none
  // sees a commit of the batch and not what it publishes. One mutex serves
  // every such commit of the database.
  std::unique_lock<std::shared_mutex> shared;
  for (commit_entry_t *e = batch; nullptr != e; e = e->next) {
    if (e->publish && !shared.owns_lock()) {
      shared = std::unique_lock<std::shared_mutex>(e->publish->mu);
    }
    assert(!e->publish || shared.mutex() == &e->publish->mu);
  }
  commit_entry_t *next_lead = nullptr;
  {
    // Hold commit_mu to publish and hand on: no claim runs meanwhile.
    std::lock_guard<std::mutex> guard(db->commit_mu);
    uint64_t v = db->commit_head ? db->commit_head->commit_ts - 1
                                 : db->global_ts.load() - 1;
    {
      // Hold txn_mu over both, so no lookup of an xid runs between them.
      std::lock_guard<std::mutex> txn_guard(db->txn_mu);
      // Resolve before publishing.
      for (commit_entry_t *e = batch; nullptr != e; e = e->next) {
        enter_cache_locked(db, e->xid, e->commit_ts);
      }
      // Never move visible_ts backwards.
      if (v > db->visible_ts.load()) {
        db->visible_ts.store(v);
      }
    }
    next_lead = db->commit_head;
    if (next_lead) {
      next_lead->lead = true;
    } else {
      db->commit_leading = false;
    }
  }
  // Wake the next leader first: the WAL idles until it runs.
  if (next_lead) {
    next_lead->wake.release();
  }
  // Writers waiting for the batch's xids look again (../LOCKMGR.md §1.11).
  lock_wake_batch(db, batch);
  // Each publisher sleeps until it is woken below, its session still.
  if (shared.owns_lock()) {
    for (commit_entry_t *e = batch; nullptr != e; e = e->next) {
      if (e->publish) {
        run_publish(*e->publish);
      }
    }
    shared.unlock();
  }
  // A woken commit may return at once, its entry gone: read next first.
  while (nullptr != batch) {
    commit_entry_t *next = batch->next;
    if (batch != self) {
      batch->wake.release();
    }
    batch = next;
  }
}

/*
 * Commit a transaction that holds no claimed commit_ts yet, through
 * the commit queue (../XCTMGR.md §8.2 steps 3-6): 0; 1 if SSI fails
 * it; -1 if the claim fails. Shared by sm1::commit and the commit of
 * a prepared transaction, whose record this overwrites. publish is what
 * the commit puts into memory, or nullptr.
 * 1. Claim commit_ts, validate, and join the queue.
 * 2. Lead a batch, or sleep until a leader publishes this commit or
 *    hands it the next batch to lead.
 * 3. Release (publish_commit()).
 */
int finish_commit(sm1::session_t *s, bool prepared,
                  const commit_publish_t *publish) {
  db_t *db = s->db;
  commit_entry_t e;
  e.publish = publish;
  bool lead = false;
  int rc = enter_queue(s, e, prepared, lead);
  if (0 != rc) {
    return rc;
  }
  if (!lead) {
    // Sleep until a leader publishes this commit, or hands it the
    // next batch.
    e.wake.acquire();
    lead = e.lead;
  }
  if (lead) {
    lead_batch(db, &e);
  }
  // Keep its on_commit functions for the entry point to run, and its
  // commit_ts for sm1::committed_ts.
  committed_fns.swap(s->on_commit);
  committed_ts = e.commit_ts;
  // Past the commit point, and visible: release, and report success.
  publish_commit(s, e.commit_ts);
  return 0;
}

/*
 * Everything after the commit point (../XCTMGR.md §8.2 steps 4-6). The record
 * is written, so the transaction has committed whatever happens
 * here: nothing may throw, or sm1::commit would report a failure
 * for a committed transaction and a caller's sm1::abort would drop
 * the stores it created. Nothing does: running out of memory
 * aborts the process (env.cc's new-handler), and the next open's WAL
 * replay finds the commit.
 */
void publish_commit(sm1::session_t *s, uint64_t commit_ts) noexcept {
  db_t *db = s->db;
  // The leader of its batch entered it into the commit cache and
  // raised visible_ts past it (lead_batch()). Release the locks only
  // once the commit is visible, and
  // queue dropped stores for removal once no snapshot can
  // see them (../XCTMGR.md §8.4).
  // Drop its dropped temporary stores now, under their X; the queue
  // finds them gone.
  drop_temp_dropped(s);
  // Its file sets are their committed keys' from now on. Its pending keys
  // go before its locks: the table's lock keeps a drop of the store, and
  // so of the column family the erase writes to, waiting until then.
  fileset_committed(s);
  lock_release_all(s);
  // Those dropped under the caller's lock go at once, by the entry
  // point's session (sm1::finish_drops); the queue is their net. Each
  // handle's flag is taken now, while the store is registered: the GC
  // may drop it first, and finish_drops still waits for its files.
  for (uint64_t storeid : s->dropped) {
    if (std::find(s->dropped_locked.begin(), s->dropped_locked.end(),
                  storeid) != s->dropped_locked.end()) {
      store_t st = db_store(db, storeid);

      committed_drops.emplace_back(storeid, st.hold ? st.hold->gone : nullptr);
    }
  }
  // Queue its dropped stores for GC.
  gc_queue_drops(db, commit_ts, s->dropped);
  // Drop each dropped sequence's lease; nothing reads it now
  // that its catalog row is gone.
  for (uint64_t seqid : s->dropped_seqs) {
    db_forget_seq(db, seqid);
  }
  ssi_end(s); // the committed node stays while others overlap it
  // Forget the transaction.
  reset(s);
}

/*
 * sm1::abort, minus the out-of-memory guard. It skips the doomed
 * check: a doomed transaction can still be aborted (../LOCKMGR.md §3.2). A
 * session whose transaction is prepared aborts it by gid.
 */
int abort_xct(sm1::session_t *s) {
  // Reject a NULL session.
  if (!s) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_abort: session is NULL");
  }
  // No active transaction of its own.
  if (!s->active) {
    // Its prepared transaction: abort it by gid.
    if (pending_prepared(s)) {
      return resolve_own(s, false);
    }
    return set_error(sm1::SM_ERR_NOTRANS, "no active transaction");
  }
  // Abort: discard every trace.
  discard(s);
  return 0;
}

/*
 * The PREPARED record (../DBMGR.md §6.5) of t's transaction under gid, prepared
 * at prepared_at: state, snapshot_ts, a zero commit_ts, then
 * prepared_at, gid, the lock set, and the storeids created and
 * dropped. One value, however large the lock set; RocksDB stores
 * it as a blob.
 */
std::string encode_prepared(const sm1::session_t *t, const std::string &gid,
                            long long prepared_at) {
  // Build the PREPARED record.
  std::string v;
  // The state byte.
  v.push_back(static_cast<char>(txn_prepared));
  // The snapshot, for the GC watermark after a restart.
  sm0::put_be64(v, t->snapshot_ts);
  // No commit_ts yet.
  sm0::put_be64(v, 0);
  // When it was prepared.
  sm0::put_be64(v, static_cast<uint64_t>(prepared_at));
  // The gid, length-prefixed.
  sm0::put_be32(v, static_cast<uint32_t>(gid.size()));
  v.append(gid);
  // The lock set: every lock by its id, with its mode and kind,
  // counted (../XCTMGR.md §10).
  sm0::put_be32(v, static_cast<uint32_t>(t->locks.size()));
  t->locks.each(
      [&](const sm1::session_t::lockref_t &l) { lock_put_record(&v, l); });
  // The storeids created, then those dropped, each counted.
  for (const std::vector<uint64_t> *stores : {&t->created, &t->dropped}) {
    sm0::put_be32(v, static_cast<uint32_t>(stores->size()));
    for (uint64_t storeid : *stores) {
      sm0::put_be64(v, storeid);
    }
  }
  // The seqids dropped, counted: only if there are any, so a record
  // without them is as it was, and an older one reads as none.
  if (!t->dropped_seqs.empty()) {
    sm0::put_be32(v, static_cast<uint32_t>(t->dropped_seqs.size()));
    for (uint64_t seqid : t->dropped_seqs) {
      sm0::put_be64(v, seqid);
    }
  }
  return v;
}

/*
 * Make the database-owned object that will hold the session's
 * transaction, and copy its state into it. It allocates and may
 * throw, so prepare calls it before the SSI check; the session is
 * untouched. The caller passes the result to detach_prepared().
 */
std::unique_ptr<sm1::session_t> make_prepared(sm1::session_t *s,
                                              const std::string &gid,
                                              long long prepared_at) {
  // Allocate the database-owned transaction object.
  std::unique_ptr<sm1::session_t> owner(new sm1::session_t);
  sm1::session_t *g = owner.get();
  // Copy the transaction's identity and state.
  g->db = s->db;
  g->active = true;
  g->prepared = true;
  g->level = s->level;
  g->snapshot_ts = s->snapshot_ts;
  g->xid = s->xid;
  g->seq = s->seq;
  g->seq_hwm = s->seq_hwm;
  g->created = s->created;
  g->dropped = s->dropped;
  g->dropped_locked = s->dropped_locked;
  g->dropped_seqs = s->dropped_seqs;
  // Its pending file sets: its fate settles them.
  g->fs_pending = s->fs_pending;
  g->fs_puts = s->fs_puts;
  g->begin_seq = s->begin_seq;
  // Name it by gid.
  g->prepared_gid = gid;
  // Stamp the wall-clock time of the prepare.
  g->prepared_at = prepared_at;
  return owner;
}

/*
 * Move the session's transaction into g, made by make_prepared():
 * its snapshot registration, SSI node, and row locks, whose table
 * entries are re-pointed at the new owner. The session is left
 * with no transaction. It allocates nothing, so it cannot fail
 * once the SSI check has passed.
 */
sm1::session_t *
detach_prepared(sm1::session_t *s,
                std::unique_ptr<sm1::session_t> owner) noexcept {
  // Take ownership: the database owns it from here.
  sm1::session_t *g = owner.release();
  // Move the snapshot registration over.
  g->snapshot_registered = s->snapshot_registered;
  s->snapshot_registered = false;
  // Move the SSI node over.
  g->ssi = s->ssi;
  s->ssi = nullptr;
  // Its on_commit functions go with it, for whoever commits it.
  g->on_commit.swap(s->on_commit);
  if (g->xid != 0) {
    // Hold txn_mu while re-pointing the xid at its new owner.
    std::lock_guard<std::mutex> guard(s->db->txn_mu);
    // A writer waiting for it now waits on the prepared object.
    s->db->xid_owner[g->xid] = g;
  }
  // Hand every held lock, in its mode, and the list to the new
  // owner, at once: a holder's idx points into the list.
  lock_transfer(s->db, s, g);
  // Leave the session with no transaction.
  reset(s);
  return g;
}

/*
 * Register g under gid, which prepare reserved: the entry exists,
 * so this finds it rather than inserting, and allocates nothing.
 * It runs after the PREPARED record is written (../XCTMGR.md §10).
 */
void register_prepared(db_t *db, sm1::session_t *g,
                       const std::string &gid) noexcept {
  // Hold prepared_mu while registering.
  std::lock_guard<std::mutex> guard(db->prepared_mu);
  // Fill in the reservation.
  db->prepared.find(gid)->second = {g->xid, g};
}

/* sm1::prepare, minus the out-of-memory guard. */
int prepare(sm1::session_t *s, const char *gid) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // Validate the gid.
  if (check_name(gid, sm1::max_gid, "gid") != 0) {
    return -1;
  }
  db_t *db = s->db;
  // A prepared transaction outlives the session; its temporary
  // stores would not (TEMPTABLE.md §3.5).
  if (s->temp_touched) {
    return set_error(sm1::SM_ERR_INVALID,
                     "a transaction that made, dropped or wrote a "
                     "temporary store cannot be prepared");
  }
  // An open load bars a prepare: its keys are not in the store yet.
  // A closed one does not; the record lists explicit locks alone,
  // not the keys written (../XCTMGR.md §10.1).
  if (s->loader) {
    return set_error(sm1::SM_ERR_INVALID,
                     "a transaction with a bulk load open cannot be prepared");
  }
  // Own the gid before reserving it: releasing the reservation,
  // and everything after the record is written, must not
  // allocate.
  std::string key(gid);
  // Reserve the gid: unique among unresolved prepared ones.
  {
    // Hold prepared_mu while reserving.
    std::lock_guard<std::mutex> guard(db->prepared_mu);
    // Refuse a gid already in use.
    if (db->prepared.count(key)) {
      return set_error(sm1::SM_ERR_EXISTS, "gid {} is already in use", gid);
    }
    // Reserve it with a null entry.
    db->prepared[key] = {};
  }
  // Release the reservation if the prepare fails before the
  // transaction is detached; dismissed once it is.
  sm0::scope_guard_t unreserve([&] {
    std::lock_guard<std::mutex> guard(db->prepared_mu);
    db->prepared.erase(key);
  });

  // Close cursors, then validate: the last moment the engine
  // may still say no (../XCTMGR.md §10). A passed node counts as committed.
  // The lent row goes with the cursors: the transaction ends.
  xct_end_scans(s);
  sm1::unpin(&s->readpin);
  // Do everything that can fail before the SSI check: it marks the
  // node committed, which a later failure cannot undo, and a
  // committed node whose transaction aborts is never freed.
  // A read-only transaction needs an xid to key its record.
  if (s->xid == 0 && xct_alloc_xid(s) != 0) {
    return -1;
  }
  // Build the record, its key and the prepared object while the
  // transaction is still the session's: a failure here leaves it
  // there to abort.
  long long prepared_at = static_cast<long long>(time(nullptr));
  std::string val = encode_prepared(s, key, prepared_at);
  std::string txnkey = txn_key(s->xid);
  std::unique_ptr<sm1::session_t> owner = make_prepared(s, key, prepared_at);
  // Let a test fail the prepare where a failure used to leak the node.
  if (db->test_prepare_before_ssi && db->test_prepare_before_ssi()) {
    return set_error(sm1::SM_ERR_IO, "injected prepare failure");
  }
  // Validate; a passed node counts as committed. Nothing after this
  // may fail.
  if (ssi_precommit(s, UINT64_MAX) != 0) {
    return xct_fail_retryable(s, sm1::SM_ERR_SERIALIZATION, "not serializable");
  }
  // Move the transaction out of the session; it cannot fail.
  sm1::session_t *g = detach_prepared(s, std::move(owner));
  // From here the entry is replaced: keep the reservation.
  unreserve.dismiss();
  // No error unless the hook or the write says so.
  rocksdb::Status st;
  // Let a test fail the prepare write.
  if (db->test_before_prepare) {
    st = db->test_before_prepare();
  }
  // Write the record unless the hook failed it.
  if (st.ok()) {
    rocksdb::WriteOptions wo;
    wo.sync = true; // a prepare is always synced (../XCTMGR.md §10)
    // Write the PREPARED record: the vote of yes.
    st = db->rdb->Put(wo, db->cf_txn, txnkey, val);
  }
  // The record's fate is unknown: it may have reached the WAL.
  // Abort, and let WAL replay decide (../XCTMGR.md §10).
  if (!st.ok()) {
    fatal("database {}: prepare record write for {} failed, so the "
          "outcome of the prepare is unknown: {}. The process is "
          "aborting; reopen the database: WAL replay recovers every "
          "prepared transaction.",
          db->name.c_str(), gid, st.ToString().c_str());
  }
  // Read g now: once it is registered, a resolver can end and free it.
  const auto xid = g->xid;
  // Register the transaction under its gid.
  register_prepared(db, g, key);
  // The session remembers the gid and the xid; a move cannot allocate.
  s->prepared_xid = xid;
  s->prepared_gid = std::move(key);
  return 0;
}

/* Commit a prepared transaction g (../XCTMGR.md §10: ../XCTMGR.md §8.2 from
 * step 2). */
int commit_prepared_txn(sm1::session_t *g) {
  // Claim commit_ts, write COMMITTED over PREPARED, publish, and
  // release. A failed claim leaves it in doubt.
  return finish_commit(g, true, nullptr);
}

/*
 * Abort a prepared transaction g.
 * 1. Supersede its PREPARED record durably with ABORTED, so a crash
 *    cannot restore it.
 * 2. Discard it as an ordinary abort would.
 */
int abort_prepared_txn(sm1::session_t *g) {
  db_t *db = g->db;
  // Build the ABORTED record.
  std::string val;
  val.push_back(static_cast<char>(txn_aborted));
  sm0::put_be64(val, g->snapshot_ts);
  sm0::put_be64(val, 0);
  // No error unless the hook or the write says so.
  rocksdb::Status st;
  // Let a test fail the abort write.
  if (db->test_before_abort_prepared) {
    st = db->test_before_abort_prepared();
  }
  // Write the record unless the hook failed it.
  if (st.ok()) {
    // Sync it, so the PREPARED record cannot come back.
    rocksdb::WriteOptions wo;
    wo.sync = true;
    // Write the ABORTED record: the coordinator's decision.
    st = db->rdb->Put(wo, db->cf_txn, txn_key(g->xid), val);
  }
  // The record's fate is unknown: it may have reached the WAL.
  // Abort, and let WAL replay decide (../XCTMGR.md §10).
  if (!st.ok()) {
    fatal("database {}: abort record write for {} failed, so the "
          "outcome of the abort is unknown: {}. The process is "
          "aborting; reopen the database: WAL replay recovers the "
          "prepared transaction or its abort.",
          db->name.c_str(), g->prepared_gid.c_str(), st.ToString().c_str());
  }
  // Free its SSI node and restored entry.
  ssi_prepared_aborted(g);
  // Discard it as an ordinary abort would.
  discard(g);
  return 0;
}

/*
 * End a resolution of g under gid: put g back in the entry resolve
 * held for it if it is still unresolved, else drop the entry and
 * free g. The entry is still there, so this allocates nothing.
 */
void unhold_prepared(db_t *db, const std::string &gid,
                     sm1::session_t *g) noexcept {
  // Still in doubt after a failure: it stays registered.
  bool keep = g->active;
  {
    // Hold prepared_mu while editing the registry.
    std::lock_guard<std::mutex> guard(db->prepared_mu);
    // The held entry: only its resolver removes it.
    auto it = db->prepared.find(gid);
    if (keep) {
      // Put it back.
      it->second.g = g;
    } else {
      // Resolved: the gid is free again.
      db->prepared.erase(it);
    }
  }
  // Resolved: free its object.
  if (!keep) {
    delete g;
  }
}

/*
 * Resolve the prepared transaction gid (../XCTMGR.md §10.6). With an
 * xid, only that transaction: its preparing session must not resolve
 * another's under the same gid.
 * 1. Hold its entry null, so a concurrent resolver finds nothing and
 *    no prepare can take the gid.
 * 2. Commit or abort it.
 * 3. Put it back or drop it. Holding the entry rather than erasing it
 *    is what lets a failed resolution put the transaction back
 *    without allocating.
 */
int resolve(db_t *db, const std::string &gid, uint64_t xid, bool commit_it) {
  sm1::session_t *g = nullptr;
  {
    // Hold prepared_mu while taking it from the registry.
    std::lock_guard<std::mutex> guard(db->prepared_mu);
    // Find the gid.
    auto it = db->prepared.find(gid);
    // Unknown, or still being prepared or resolved: nothing to do.
    if (it == db->prepared.end() || !it->second.g ||
        (xid != 0 && it->second.xid != xid)) {
      return set_error(sm1::SM_ERR_NOTFOUND,
                       "no unresolved prepared transaction {}", gid.c_str());
    }
    // Take the transaction, holding its entry null.
    g = it->second.g;
    it->second.g = nullptr;
  }
  // Commit or abort it.
  int rc = commit_it ? commit_prepared_txn(g) : abort_prepared_txn(g);
  // Put it back if still unresolved; otherwise drop and free it.
  unhold_prepared(db, gid, g);
  return rc;
}

/* sm1::list_prepared, minus the out-of-memory guard. */
int list_prepared(sm1::session_t *s, std::vector<sm1::prepared_t> &out) {
  // Require a session.
  if (!s) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_list_prepared: session is NULL");
  }
  // Collect the listable transactions.
  std::vector<sm1::prepared_t> rows;
  {
    // Hold prepared_mu while reading the registry.
    std::lock_guard<std::mutex> guard(s->db->prepared_mu);
    for (auto &kv : s->db->prepared) {
      // Skip reservations.
      if (kv.second.g) {
        rows.push_back({kv.first, kv.second.g->prepared_at});
      }
    }
  }
  // Hand the list to the caller.
  out = std::move(rows);
  return 0;
}

} // namespace

namespace sm1_internal {

/* READONLY if the transaction was declared read-only. */
int xct_check_readonly(sm1::session_t *s) {
  // Declared read-only at sm1::begin: refuse the write.
  if (s->read_only) {
    return set_error(sm1::SM_ERR_READONLY,
                     "the transaction was declared read-only");
  }
  return 0;
}

/* xct_check_active, unless s works with no transaction; see session.h. */
int xct_check_btree_reaper(sm1::session_t *s) {
  return nullptr != s && s->no_transaction ? 0 : xct_check_active(s);
}

/* NOTRANS unless a transaction is active. */
int xct_check_active(sm1::session_t *s) {
  // Reject a NULL session.
  if (!s) {
    return set_error(sm1::SM_ERR_INVALID, "session is NULL");
  }
  // No active transaction of its own.
  if (!s->active) {
    // A prepared one in doubt: data calls are refused.
    if (pending_prepared(s)) {
      return set_error(sm1::SM_ERR_PREPARED,
                       "the transaction is prepared as {}",
                       s->prepared_gid.c_str());
    }
    return set_error(sm1::SM_ERR_NOTRANS, "no active transaction");
  }
  // One a rollback failed for fails here until it is aborted.
  if (s->doomed == sm1::SM_ERR_DOOMED) {
    return set_error(sm1::SM_ERR_DOOMED,
                     "the transaction can only be aborted: a rollback to a "
                     "savepoint failed: {}",
                     s->doom_msg);
  }
  // A doomed transaction fails here, before doing anything.
  if (s->doomed) {
    return xct_fail_retryable(s, sm1::SM_ERR_DEADLOCK,
                              "chosen as a deadlock victim");
  }
  return 0;
}

/* Abort on the engine's side, then report the retryable error. */
int xct_fail_retryable(sm1::session_t *s, sm1::errnum_t e, const char *msg) {
  // Let a test see what the caller still holds.
  if (s->db->test_in_fail_retryable) {
    s->db->test_in_fail_retryable();
  }
  // Abort the transaction on the engine's side.
  discard(s);
  return set_error(e, "{}; the transaction was aborted", msg);
}

/* Read committed takes a statement snapshot; the others reuse the begin one. */
view_t xct_view(sm1::session_t *s) {
  view_t v;
  // RC takes a fresh snapshot per statement; RR and SER keep theirs.
  v.snapshot_ts = s->level == sm1::xctlevel_t::read_committed
                      ? s->db->visible_ts.load()
                      : s->snapshot_ts;
  // Once a statement has its snapshot, RC reads at that one.
  if (s->level == sm1::xctlevel_t::read_committed && s->stmt_taken) {
    v.snapshot_ts = s->stmt_snapshot_ts;
  }
  // Under sm1::view_latest, the newest committed state, at every level;
  // under sm1::view_snapshot, the state when it was turned on.
  if (s->view_latest) {
    v.snapshot_ts = s->db->visible_ts.load();
  } else if (s->view_taken) {
    v.snapshot_ts = s->view_ts;
  }
  // Its own writes, up to the last still in effect, and within
  // a statement only those made before it began.
  v.xid = s->xid;
  v.seq_hwm = s->stmt_marked ? std::min(s->seq_hwm, s->stmt_seq) : s->seq_hwm;
  return v;
}

/*
 * The view a read runs at, taking the statement's snapshot if
 * the statement has not read yet (../XCTMGR.md §5). Only reads take it:
 * a write consults its view to validate the storeid and key, and
 * pinning there would hold a statement's later reads at a
 * snapshot from before the write waited for another writer.
 */
view_t xct_read_view(sm1::session_t *s) {
  // A statement running without its snapshot: this read takes it.
  if (s->level == sm1::xctlevel_t::read_committed && s->stmt_pinned &&
      !s->stmt_taken) {
    s->stmt_snapshot_ts = s->db->visible_ts.load();
    s->stmt_taken = true;
  }
  return xct_view(s);
}

/* Allocate the xid and enter the active table, before any version. */
int xct_alloc_xid(sm1::session_t *s) {
  uint64_t xid;
  // Allocate the xid from the timestamp counter.
  if (db_alloc_ts(s->db, &xid) != 0) {
    return -1;
  }
  {
    // Hold txn_mu while entering the active table.
    std::lock_guard<std::mutex> guard(s->db->txn_mu);
    // In flight from now on, before any version exists.
    s->db->active.insert(xid);
    // Run by this session, for a writer that waits for it.
    s->db->xid_owner[xid] = s;
  }
  // Record the xid.
  s->xid = xid;
  // Map the xid to the SSI node before any version carries it,
  // so a reader that steps past one finds the writer (../XCTMGR.md §7.3).
  ssi_on_xid(s);
  return 0;
}

/*
 * The status of xid (../DBMGR.md §6.6 steps 1-4).
 * 1. Look in the active table: in flight if there.
 * 2. Look in the commit cache: committed if there.
 * 3. Look up its record in CF:txn. A record in any state but
 *    COMMITTED or ABORTED -- PREPARED -- is in flight, so a
 *    compaction filter running before recovery has rebuilt the
 *    active table still leaves it alone.
 * 4. With no record, the transaction never committed: dead.
 */
xct_state_t xct_status(db_t *db, uint64_t xid, uint64_t *commit_ts) {
  {
    // Hold txn_mu while checking the active table and cache.
    std::lock_guard<std::mutex> guard(db->txn_mu);
    // Still in flight, or prepared.
    if (db->active.count(xid)) {
      return XCT_IN_FLIGHT;
    }
    // Committed recently: the cache has its commit_ts.
    if (cache_get_locked(db, xid, commit_ts)) {
      return XCT_COMMITTED;
    }
  }
  std::string val;
  // Look up the status record.
  rocksdb::Status s =
      db->rdb->Get(rocksdb::ReadOptions(), db->cf_txn, txn_key(xid), &val);
  // No record: it never committed.
  if (s.IsNotFound()) {
    return XCT_DEAD;
  }
  // Fail on a read error.
  if (!s.ok()) {
    set_status_error(s, "read CF:txn");
    return XCT_ERROR;
  }
  // Reject a record too short to hold its state.
  if (val.size() < txn_record_size) {
    set_error(sm1::SM_ERR_CORRUPT, "short status record for xid {}", xid);
    return XCT_ERROR;
  }
  // Decide by the record's state.
  switch (static_cast<uint8_t>(val[0])) {
  case txn_committed: {
    *commit_ts = sm0::get_be64(val.data() + 9);
    // Hold txn_mu while adding to the cache.
    std::lock_guard<std::mutex> guard(db->txn_mu);
    // Remember it: the transaction's other versions, and the
    // next reader's, then cost no read of CF:txn. A commit is
    // final, so the entry can never become wrong (../DBMGR.md §6.6).
    cache_put_locked(db, xid, *commit_ts);
    return XCT_COMMITTED;
  }
  case txn_aborted:
    return XCT_DEAD;
  default:
    return XCT_IN_FLIGHT;
  }
}

/* Scan CF:txn and delete, in one batch, the records the sweep covers. */
int64_t xct_drop_committed_records(db_t *db, uint64_t w0) {
  // Collect the deletes into one batch.
  rocksdb::WriteBatch batch;
  // Scan every status record.
  std::unique_ptr<rocksdb::Iterator> it(
      db->rdb->NewIterator(rocksdb::ReadOptions(), db->cf_txn));
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    // Each record's value.
    rocksdb::Slice v = it->value();
    // Its state byte.
    uint8_t state = v.empty() ? 0 : static_cast<uint8_t>(v[0]);
    // ABORTED records always go; COMMITTED ones at or below W0.
    bool swept = state == txn_aborted ||
                 (state == txn_committed && v.size() >= txn_record_size &&
                  sm0::get_be64(v.data() + 9) <= w0);
    // Delete a swept record.
    if (swept) {
      batch.Delete(db->cf_txn, it->key());
    }
  }
  // Fail if the scan failed.
  if (!it->status().ok()) {
    set_status_error(it->status(), "scan CF:txn");
    return -1;
  }
  // Apply the deletes in one write.
  rocksdb::Status s = db->rdb->Write(rocksdb::WriteOptions(), &batch);
  // Fail if they did not apply.
  if (!s.ok()) {
    set_status_error(s, "delete swept status records");
    return -1;
  }
  return batch.Count();
}

/*
 * Decode a PREPARED record into a new database-owned transaction
 * object: false if val is not one, or is malformed.
 */
bool xct_decode_prepared(db_t *db, uint64_t xid, rocksdb::Slice val,
                         sm1::session_t **out) {
  // Reject anything but a PREPARED record long enough to decode.
  if (val.size() < txn_record_size + 8 + 4 ||
      static_cast<uint8_t>(val[0]) != txn_prepared) {
    return false;
  }
  // Allocate the database-owned transaction object.
  std::unique_ptr<sm1::session_t> g(new sm1::session_t);
  // An active, prepared transaction of this database.
  g->db = db;
  g->active = true;
  g->prepared = true;
  // Its xid is the record's key.
  g->xid = xid;
  // Its snapshot, for the GC watermark.
  g->snapshot_ts = sm0::get_be64(val.data() + 1);
  // Walk the record's variable part.
  const char *p = val.data() + txn_record_size;
  const char *end = val.data() + val.size();
  // When it was prepared.
  g->prepared_at = static_cast<long long>(sm0::get_be64(p));
  p += 8;
  // Read a 4-byte count, checking bounds.
  auto take32 = [&](uint32_t *x) {
    if (end - p < 4) {
      return false;
    }
    *x = sm0::get_be32(p);
    p += 4;
    return true;
  };
  uint32_t len, count;
  // Read the gid's length and check it fits.
  if (!take32(&len) || (size_t)(end - p) < len) {
    return false;
  }
  // Take the gid.
  g->prepared_gid.assign(p, len);
  p += len;
  // Read the lock set's size.
  if (!take32(&count)) {
    return false;
  }
  // Read each lock, its id as it was held: no key is hashed again.
  for (uint32_t i = 0; i < count; i++) {
    // Check the lock fits.
    if ((size_t)(end - p) < lock_record_size) {
      return false;
    }
    sm1::session_t::lockref_t l;
    if (!lock_from_record(p, &l)) {
      return false;
    }
    p += lock_record_size;
    g->locks.part(l.part).emplace(l);
  }
  // Read the storeids created, then dropped.
  for (std::vector<uint64_t> *stores : {&g->created, &g->dropped}) {
    // Check the count fits.
    if (!take32(&count) || (size_t)(end - p) < (size_t)count * 8) {
      return false;
    }
    // Take each storeid.
    for (uint32_t i = 0; i < count; i++) {
      stores->push_back(sm0::get_be64(p));
      p += 8;
    }
  }
  // The seqids dropped, if the record has them: older ones end here.
  if (p < end) {
    if (!take32(&count) || (size_t)(end - p) < (size_t)count * 8) {
      return false;
    }
    for (uint32_t i = 0; i < count; i++) {
      g->dropped_seqs.push_back(sm0::get_be64(p));
      p += 8;
    }
  }
  // Hand the object to the caller.
  *out = g.release();
  return true;
}

/* xct_status, folded to committed or not. */
int xct_resolve(db_t *db, uint64_t xid, uint64_t *commit_ts) {
  // Fold the three-way status into committed or not.
  switch (xct_status(db, xid, commit_ts)) {
  case XCT_COMMITTED:
    return 1;
  case XCT_ERROR:
    return -1;
  default:
    return 0;
  }
}

/* Whether the commit cache holds xid. */
bool xct_cache_has(db_t *db, uint64_t xid) {
  std::lock_guard<std::mutex> guard(db->txn_mu);
  uint64_t ts;
  return cache_get_locked(db, xid, &ts);
}

/* How many entries the commit cache holds. */
size_t xct_cache_used(db_t *db) {
  std::lock_guard<std::mutex> guard(db->txn_mu);
  size_t n = 0;
  for (const db_t::cache_slot_t &slot : db->cache) {
    n += slot.xid != 0;
  }
  return n;
}

/* Drop session's undo list, which passed the cap; its marks are lost. */
void xct_undo_overflow(sm1::session_t *s) {
  // Tell the operator: a rollback to these savepoints will fail.
  log_msg(sm1::loglevel_t::warn,
          "database {}: transaction {} passed savepoint_undo_bytes ({}) with "
          "{} savepoint(s) set; they can no longer be rolled back to",
          s->db->name.c_str(), s->xid, s->db->undo_max_bytes,
          s->savepoints.size() - s->lost_marks);
  // Give the memory back.
  undo_free(s);
  // Every mark now set is lost; one set later starts a new list.
  s->lost_marks = s->savepoints.size();
}

} // namespace sm1_internal

/* Begin a statement inside another; see sm1.h. */
int sm1::stmt_begin(sm1::session_t *session, sm1::stmt_t &outer) {
  if (xct_check_active(session) != 0) {
    return -1;
  }
  // Keep the outer statement, for sm1::stmt_end to put back.
  outer.pinned = session->stmt_pinned;
  outer.taken = session->stmt_taken;
  outer.snapshot_ts = session->stmt_snapshot_ts;
  outer.marked = session->stmt_marked;
  outer.seq = session->stmt_seq;
  return ::stmt_begin(session);
}

/* Read at the newest committed state, or not; see sm1.h. */
int sm1::view_latest(sm1::session_t *session, bool on, bool *previous) {
  if (xct_check_active(session) != 0) {
    return -1;
  }
  if (nullptr != previous) {
    *previous = session->view_latest;
  }
  session->view_latest = on;
  return 0;
}

/* Read at one snapshot taken now, or not; see sm1.h. */
int sm1::view_snapshot(sm1::session_t *session, bool on, bool *previous) {
  if (xct_check_active(session) != 0) {
    return -1;
  }
  if (nullptr != previous) {
    *previous = session->view_taken;
  }
  // On already: the snapshot taken first stays.
  if (on && !session->view_taken) {
    session->view_ts = session->db->visible_ts.load();
  }
  session->view_taken = on;
  return 0;
}

/* End a statement begun inside another; see sm1.h. */
int sm1::stmt_end(sm1::session_t *session, const sm1::stmt_t &outer) {
  if (xct_check_active(session) != 0) {
    return -1;
  }
  // Resume the outer statement's snapshot and mark.
  session->stmt_pinned = outer.pinned;
  session->stmt_taken = outer.taken;
  session->stmt_snapshot_ts = outer.snapshot_ts;
  session->stmt_marked = outer.marked;
  // Never above the writes still in effect: a rollback since may
  // have rewound seq below the outer mark (../XCTMGR.md §5).
  session->stmt_seq = std::min(outer.seq, session->seq);
  return 0;
}

namespace sm1_internal {

/*
 * End the hold of every open cursor of the session, and free none:
 * each stays the session's, failing every read, until its caller
 * ends it or the next begin frees it (xct_free_scans).
 */
void xct_end_scans(sm1::session_t *s) {
  for (sm1::scan_t *c : s->scans) {
    // Not closed by a rollback already.
    if (!c->rolled_back) {
      scan_release(c);
      c->rolled_back = true;
    }
  }
  // A batch iterator's caller may not end it: dg drops a scan on an
  // error. Let go of its iterator, so no RocksDB file stays held.
  batch_iters_release(s);
}

/*
 * Free the cursors an earlier transaction ended that no caller has
 * ended: all that the session lists between transactions.
 */
void xct_free_scans(sm1::session_t *s) {
  for (sm1::scan_t *c : s->scans) {
    delete c;
  }
  s->scans.clear();
}

} // namespace sm1_internal

/* Begin a transaction at level, declared read-only or not. */
int sm1::begin(sm1::session_t *session, sm1::xctlevel_t level, bool read_only) {
  return ::begin(session, level, read_only);
}

/* Start the clock of the transaction that the host begins next. */
int sm1::xact_clock_start(sm1::session_t *session) {
  // Reject a NULL session.
  if (!session) {
    return set_error(sm1::SM_ERR_INVALID, "xact_clock_start: session is NULL");
  }
  // The clock of a running transaction does not change.
  if (session->active) {
    return set_error(sm1::SM_ERR_INTRANS, "a transaction is already active");
  }
  session->xact_start = wall_clock_timestamptz();
  // From now on the host owns the time: sm's own transactions keep it.
  session->clock_hosted = true;
  // Let ty on this thread read the start time through the session.
  ty_set_xact_clock(&session->xact_start);
  return 0;
}

/* The start time of the transaction, started by the host or by begin. */
int sm1::xact_start(sm1::session_t *session, int64_t *out) {
  // Reject a NULL session.
  if (!session) {
    return set_error(sm1::SM_ERR_INVALID, "xact_start: session is NULL");
  }
  // Require a start time: from the clock, or from a transaction.
  if (INT64_MIN == session->xact_start) {
    return set_error(sm1::SM_ERR_NOTRANS, "no transaction has a start time");
  }
  *out = session->xact_start;
  return 0;
}

/* Commit the active transaction, then run its on_commit functions. */
int sm1::commit(sm1::session_t *session) {
  int rc = ::commit(session, nullptr);
  take_committed_drops(session);
  run_committed_fns();
  return rc;
}

/* Commit, and publish to the memory mu guards; see sm1.h. */
int sm1::commit(sm1::session_t *session, std::shared_mutex &mu,
                std::function<void()> publish) {
  // A prepared transaction has nothing to publish: refuse its session.
  if (xct_check_active(session) != 0) {
    return -1;
  }
  const commit_publish_t p{mu, std::move(publish)};
  int rc = ::commit(session, &p);
  take_committed_drops(session);
  run_committed_fns();
  return rc;
}

/* Have fn run once the active transaction has committed. */
int sm1::on_commit(sm1::session_t *session, std::function<void()> fn) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(session) != 0) {
    return -1;
  }
  // Reject an empty function.
  if (!fn) {
    return set_error(sm1::SM_ERR_INVALID, "on_commit: no function");
  }
  // Last added runs first.
  session->on_commit.push_back(std::move(fn));
  return 0;
}

/* The commit_ts of this thread's last commit; see sm1.h. */
uint64_t sm1::committed_ts() { return ::committed_ts; }

/* The newest snapshot any transaction can take; see sm1.h. */
uint64_t sm1::visible_ts(sm1::session_t *session) {
  return session->db->visible_ts.load();
}

/* The functions on the active transaction; see sm1.h. */
size_t sm1::on_commit_count(sm1::session_t *session) {
  return session->on_commit.size();
}

/* Read the rest of this statement at one snapshot. */
int sm1::stmt_begin(sm1::session_t *session) { return ::stmt_begin(session); }

/* Advance the running statement's mark; see sm1.h. */
int sm1::stmt_advance(sm1::session_t *session) {
  return ::stmt_advance(session);
}

/* The running statement's snapshot, taken now if not yet; see sm1.h. */
int sm1::stmt_snapshot(sm1::session_t *session, uint64_t &ts) {
  // Require an active, non-prepared transaction.
  if (xct_check_active(session) != 0) {
    return -1;
  }
  // As a read takes it (../XCTMGR.md §5).
  ts = xct_read_view(session).snapshot_ts;
  return 0;
}

/* QA only: make the session's lock requests fail where they would wait. */
int sm1::set_qa_nowait(sm1::session_t *session, bool on) {
  if (!session) {
    return set_error(sm1::SM_ERR_INVALID, "NULL session");
  }
  session->qa_nowait = on;
  return 0;
}

/* Set the session's one savepoint. */
int sm1::savepoint(sm1::session_t *session) { return ::savepoint(session); }

/* Undo every write made since the savepoint at depth. */
int sm1::rollback(sm1::session_t *session, int depth) {
  return ::rollback(session, depth);
}

/* Forget the savepoint at depth, and those inside it. */
int sm1::forget(sm1::session_t *session, int depth) {
  return ::forget(session, depth);
}

/* Prepare the active transaction under gid. */
int sm1::prepare(sm1::session_t *session, std::string_view gid_arg) {
  // Take the name as a C string, as the engine uses it.
  std::string gid_str;
  if (copy_name(gid_arg, "gid", gid_str) != 0) {
    return -1;
  }
  const char *gid = gid_str.c_str();
  return ::prepare(session, gid);
}

/* List the unresolved prepared transactions. */
int sm1::list_prepared(sm1::session_t *session,
                       std::vector<sm1::prepared_t> &out) {
  return ::list_prepared(session, out);
}

/* sm1::commit_prepared, minus the out-of-memory guard. */
static int commit_prepared_gid(sm1::session_t *session,
                               std::string_view gid_arg) {
  // Take the name as a C string, as the engine uses it.
  std::string gid_str;
  if (copy_name(gid_arg, "gid", gid_str) != 0) {
    return -1;
  }
  const char *gid = gid_str.c_str();
  // Require a session and a valid gid.
  if (!session || check_name(gid, sm1::max_gid, "gid") != 0) {
    return session ? -1 : set_error(sm1::SM_ERR_INVALID, "session is NULL");
  }
  // Commit it by gid.
  return resolve(session->db, gid, 0, true);
}

/* Commit a prepared transaction by gid, then run its on_commit functions. */
int sm1::commit_prepared(sm1::session_t *session, std::string_view gid_arg) {
  int rc = commit_prepared_gid(session, gid_arg);
  take_committed_drops(session);
  run_committed_fns();
  return rc;
}

/* Abort a prepared transaction by gid, from any session. */
int sm1::abort_prepared(sm1::session_t *session, std::string_view gid_arg) {
  // Take the name as a C string, as the engine uses it.
  std::string gid_str;
  if (copy_name(gid_arg, "gid", gid_str) != 0) {
    return -1;
  }
  const char *gid = gid_str.c_str();
  // Require a session and a valid gid.
  if (!session || check_name(gid, sm1::max_gid, "gid") != 0) {
    return session ? -1 : set_error(sm1::SM_ERR_INVALID, "session is NULL");
  }
  // Abort it by gid.
  return resolve(session->db, gid, 0, false);
}

/* Abort the active transaction. */
int sm1::abort(sm1::session_t *session) { return abort_xct(session); }

/* Whether the session's prepared transaction is still unresolved. */
bool sm1::in_doubt(sm1::session_t *session) {
  return session != nullptr && !session->active && pending_prepared(session);
}
