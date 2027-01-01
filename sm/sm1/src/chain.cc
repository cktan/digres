/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * chain.cc -- a chained store's keys (../ROWSTORE.md): the codec, the
 * chain_ calls, the rollback to a savepoint, and GC's repair.
 *
 * A key's newest version is under its current key; a write moves it
 * to an old key under a fresh id, and the new version points to it.
 * A read Gets the current key and follows prev into the old ones
 * until it finds a version it sees. Both live in the store's one
 * column family, told apart by their class byte (version.h).
 */

#include "chain.h"

#include "error.h"
#include "log.h"
#include "memcount.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm0_defer.h"

#include <cassert>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include <rocksdb/write_batch.h>

using namespace sm1_internal;

namespace sm1_internal {

#ifndef NDEBUG
/* The test hook of a copy; see chain.h. */
thread_local copy_hook_fn g_copy_hook = nullptr;
#endif

/*
 * Queue storeid's chained key for the row reaper, if v, its CURR
 * version that a reader sees, has a prev and is settled: committed at
 * commit_ts, at or below the cached watermark (../GC.md §13.5). A
 * commit_ts of 0 is a version the reader wrote or could not resolve.
 * Inline: the read path pays one test for a key with no prev, and one
 * atomic load for a key with one.
 */
static inline void chain_note_reap(db_t *db, uint64_t storeid,
                                   rocksdb::Slice key, const chain_version_t &v,
                                   uint64_t commit_ts) {
  if (0 == v.prev) {
    return;
  }
  // Not settled, or the reader's own write: the cache is never above W.
  if (0 == commit_ts ||
      commit_ts > db->watermark_cache.load(std::memory_order_relaxed)) {
    return;
  }
  // A full queue or a key already queued drops this one: a hint.
  db->reaps.push(storeid, 0, std::string_view(key.data(), key.size()));
}

/* The same version as the visibility test takes it. */
version_t chain_version_t::as_version() const {
  version_t v;
  v.wts = wts;
  v.seq = seq;
  v.flags = flags;
  v.xid = xid;
  v.commit_ts = commit_ts;
  v.payload = payload;
  return v;
}

/* Encode the header, then displaced for an old one, then the payload. */
std::string chain_value(const chain_version_t &v, bool old) {
  std::string out;
  out.reserve(1 + 8 + 8 + 4 + 8 + (old ? 8 : 0) + v.payload.size());
  out.push_back(static_cast<char>(v.flags));
  // A stamped version carries its commit_ts, an unstamped one its xid.
  sm0::put_be64(out, (v.flags & version_stamped) ? v.commit_ts : v.xid);
  sm0::put_be64(out, v.wts);
  sm0::put_be32(out, v.seq);
  sm0::put_be64(out, v.prev);
  if (old) {
    sm0::put_be64(out, v.displaced);
  }
  out.append(v.payload.data(), v.payload.size());
  return out;
}

/* Decode chain_value's encoding; false if it is cut short. */
bool chain_decode(rocksdb::Slice value, chain_version_t *v, bool old) {
  const size_t header = 1 + 8 + 8 + 4 + 8 + (old ? 8 : 0);
  if (value.size() < header) {
    return false;
  }
  const char *p = value.data();
  v->flags = static_cast<uint8_t>(p[0]);
  uint64_t who = sm0::get_be64(p + 1);
  v->xid = (v->flags & version_stamped) ? 0 : who;
  v->commit_ts = (v->flags & version_stamped) ? who : 0;
  v->wts = sm0::get_be64(p + 9);
  v->seq = sm0::get_be32(p + 17);
  v->prev = sm0::get_be64(p + 21);
  v->displaced = old ? sm0::get_be64(p + 29) : 0;
  v->payload = rocksdb::Slice(p + header, value.size() - header);
  return true;
}

/* The class byte, then the userkey. */
std::string curr_key(rocksdb::Slice userkey) {
  std::string k;
  k.reserve(1 + userkey.size());
  k.push_back(key_class_current);
  k.append(userkey.data(), userkey.size());
  return k;
}

/* The class byte, then be64(id), so old ids sort as numbers. */
std::string old_key(uint64_t id) {
  std::string k(1, key_class_old);
  sm0::put_be64(k, id);
  return k;
}

} // namespace sm1_internal

namespace {

/*
 * Put key and value into batch, adding their bytes to bytes: what
 * the batch puts into the memtable, counted once it is written
 * (memcount.h).
 */
void batch_put(rocksdb::WriteBatch &batch, const store_t &st,
               const std::string &key, const std::string &value,
               uint64_t &bytes) {
  batch.Put(st.cf, key, value);
  bytes += key.size() + value.size();
}

/*
 * Get the old version id of the store CF cf, in rdb, into *v, its
 * bytes kept in *buf, at snap when given: 0, 1 if there is none (GC
 * dropped it: no older version), or -1.
 */
int get_old_in(rocksdb::DB *rdb, rocksdb::ColumnFamilyHandle *cf, uint64_t id,
               rocksdb::PinnableSlice *buf, chain_version_t *v,
               const rocksdb::Snapshot *snap = nullptr) {
  buf->Reset();
  rocksdb::ReadOptions ro;
  ro.snapshot = snap;
  rocksdb::Status s = rdb->Get(ro, cf, old_key(id), buf);
  if (s.IsNotFound()) {
    return 1;
  }
  if (!s.ok()) {
    return set_status_error(s, "read an old version");
  }
  if (!chain_decode(*buf, v, true)) {
    return set_error(sm1::SM_ERR_CORRUPT, "malformed old version");
  }
  return 0;
}

/* get_old_in on the chained store st, now. */
int get_old(const store_t &st, uint64_t id, rocksdb::PinnableSlice *buf,
            chain_version_t *v) {
  return get_old_in(st.rdb, st.cf, id, buf, v);
}

/*
 * Get key's newest version into *v, its bytes kept in *buf: 0, 1 if
 * the key has none, or -1.
 */
int get_curr(const store_t &st, rocksdb::Slice key, rocksdb::PinnableSlice *buf,
             chain_version_t *v) {
  buf->Reset();
  rocksdb::Status s =
      st.rdb->Get(rocksdb::ReadOptions(), st.cf, curr_key(key), buf);
  if (s.IsNotFound()) {
    return 1;
  }
  if (!s.ok()) {
    return set_status_error(s, "read a version");
  }
  if (!chain_decode(*buf, v, false)) {
    return set_error(sm1::SM_ERR_CORRUPT, "malformed version");
  }
  return 0;
}

/*
 * The chained store storeid, the session's handle of it
 * (../DBMGR.md), or a store_t with no CF and the error set.
 */
const store_t &chained_store(sm1::session_t *s, uint64_t storeid) {
  static const store_t none;
  const store_t &st = session_store(s, storeid);
  if (!st.cf) {
    set_error(sm1::SM_ERR_CORRUPT, "store {} has no column family", storeid);
    return none;
  }
  if (!st.chained) {
    set_error(sm1::SM_ERR_INVALID, "store {} is not chained", storeid);
    return none;
  }
  return st;
}

/*
 * What a chained write checks against (../ROWSTORE.md §4 step 3): the key's
 * newest version not written by a dead transaction, in CURR or in OLD.
 */
struct checked_t {
  bool found = false;    /* a version decides: own, committed, or in flight */
  bool live = false;     /* it exists and is no tombstone */
  bool moved = false;    /* it is a move's tombstone */
  bool sealed = false;   /* it is committed, and a move of sm's own */
  bool moved_in = false; /* it is sealed, and a moved-in version */
  uint64_t sealed_prev = 0;   /* then the OLD id of the version under it */
  uint64_t commit_ts = 0;     /* its commit_ts; 0 for an own version or none */
  uint32_t own_seq = 0;       /* an own version's seq, else 0 */
  bool own_kept = false;      /* an own version flagged version_key_kept */
  uint64_t inflight = 0;      /* another's uncommitted writer, to wait for */
  bool inflight_kept = false; /* its version kept the key, no tombstone */
  bool head_dead = false;     /* CURR holds a dead transaction's version */
  uint64_t at = 0; /* the OLD id of the version found, 0 if in CURR */
  std::vector<uint64_t> passed; /* dead OLD entries passed on the way */
  chain_version_t head;         /* CURR's version, when there is one */
  rocksdb::PinnableSlice head_buf;
  chain_version_t version; /* the version found, when in OLD */
  rocksdb::PinnableSlice version_buf;
  bool have_head = false;
};

/*
 * Walk key's chain from CURR to the version a write checks against,
 * into *c (checked_t); with skip_inflight, past another's version in
 * flight to the newest committed one, as sm1::read_latest reads.
 * Returns 0 or -1.
 */
int chain_latest(sm1::session_t *s, const store_t &st, rocksdb::Slice key,
                 checked_t *c, bool skip_inflight = false) {
  // Hold a read epoch until the statuses are resolved: the CF:txn
  // sweep waits for it.
  uint64_t epoch = db_read_enter(s->db);
  defer { db_read_leave(s->db, epoch); };
  int r = get_curr(st, key, &c->head_buf, &c->head);
  if (r != 0) {
    return r < 0 ? -1 : 0;
  }
  c->have_head = true;
  const chain_version_t *v = &c->head;
  for (;;) {
    // Our own version decides: a rollback puts back what it undid.
    if (s->xid != 0 && !(v->flags & version_stamped) && v->xid == s->xid) {
      assert(v->seq <= s->seq_hwm);
      c->found = true;
      c->live = !(v->flags & version_tombstone);
      c->moved = v->flags & version_moved;
      c->own_seq = v->seq;
      c->own_kept = v->flags & version_key_kept;
      return 0;
    }
    uint64_t ts = v->commit_ts;
    xct_state_t state = XCT_COMMITTED;
    if (!(v->flags & version_stamped)) {
      state = xct_status(s->db, v->xid, &ts);
    }
    if (XCT_ERROR == state) {
      return -1;
    }
    // Another's uncommitted version is its lock: the caller waits.
    if (XCT_IN_FLIGHT == state && !skip_inflight) {
      c->found = true;
      c->inflight = v->xid;
      c->inflight_kept =
          (v->flags & version_key_kept) && !(v->flags & version_tombstone);
      return 0;
    }
    if (XCT_COMMITTED == state) {
      c->found = true;
      c->live = !(v->flags & version_tombstone);
      c->moved = v->flags & version_moved;
      c->sealed = v->flags & version_sealed;
      c->moved_in = v->flags & version_moved_in;
      c->sealed_prev = v->prev;
      c->commit_ts = ts;
      return 0;
    }
    // A dead transaction's version, or one in flight read past: pass
    // it, to the one before.
    if (XCT_DEAD == state && v == &c->head) {
      c->head_dead = true;
    } else if (XCT_DEAD == state) {
      c->passed.push_back(c->at);
    }
    if (0 == v->prev) {
      return 0;
    }
    c->at = v->prev;
    r = get_old(st, c->at, &c->version_buf, &c->version);
    if (r < 0) {
      return -1;
    }
    if (r == 1) {
      // Unlinked and dropped: nothing older is anyone's.
      c->at = 0;
      return 0;
    }
    v = &c->version;
  }
}

/*
 * The commit_ts first-committer-wins judges a sealed version by
 * (../COLSTORE.md §10.2): that of the newest committed version in
 * the chain from OLD id prev on, past other sealed ones, into *ts.
 * None, as GC dropped what every snapshot passes, is 0: no
 * snapshot is older than it. Returns 0 or -1.
 */
int chain_under_commit_ts(sm1::session_t *s, const store_t &st, uint64_t prev,
                          uint64_t *ts) {
  *ts = 0;
  // Hold a read epoch until the writers' statuses are resolved: the
  // CF:txn sweep waits for it.
  uint64_t epoch = db_read_enter(s->db);
  defer { db_read_leave(s->db, epoch); };
  while (prev != 0) {
    chain_version_t v;
    rocksdb::PinnableSlice buf;
    int r = get_old(st, prev, &buf, &v);
    if (r < 0) {
      return -1;
    }
    // Unlinked and dropped: nothing older is anyone's.
    if (r == 1) {
      return 0;
    }
    uint64_t at = v.commit_ts;
    xct_state_t state = XCT_COMMITTED;
    if (!(v.flags & version_stamped)) {
      state = xct_status(s->db, v.xid, &at);
    }
    if (XCT_ERROR == state) {
      return -1;
    }
    // A committed version that is no move's decides.
    if (XCT_COMMITTED == state && !(v.flags & version_sealed)) {
      *ts = at;
      return 0;
    }
    prev = v.prev;
  }
  return 0;
}

/* The row c found, in CURR or in OLD: what a write replaces. */
std::string_view chain_found_row(const checked_t &c) {
  const rocksdb::Slice row = c.at != 0 ? c.version.payload : c.head.payload;
  return std::string_view(row.data(), row.size());
}

/*
 * Hand the row c found, an update's or an erase's old image, to pin:
 * its buffer moves there, and the row's slice is made anew from its
 * place in it, as a buffer that copied its value moves the bytes.
 */
void pin_checked(checked_t &c, sm1::rawpin_t *pin) {
  const bool in_old = c.at != 0;
  rocksdb::PinnableSlice &buf = in_old ? c.version_buf : c.head_buf;
  const rocksdb::Slice row = in_old ? c.version.payload : c.head.payload;
  size_t offset = row.data() - buf.data();
  sm1::unpin(pin);
  pin->got = std::move(buf);
  pin->row = rocksdb::Slice(pin->got.data() + offset, row.size());
}

/*
 * Stamp v, a version a write or a rollback copies, with commit_ts, its own
 * writer's, or leave it as it is if that is 0: its writer has not
 * committed. The copy goes into the memtable now, and a CF:txn sweep may
 * have stamped the original already, to delete the writer's status record
 * next: unstamped, the copy would then read as aborted. So commit_ts must
 * come from a status found in the read epoch in which v was read. Asked
 * for again after it, the record may be gone (../GC.md §8.3).
 */
static void stamp_copy(chain_version_t *v, uint64_t commit_ts) {
  if (commit_ts != 0 && !(v->flags & version_stamped)) {
    v->flags |= version_stamped;
    v->commit_ts = commit_ts;
  }
}

/*
 * The checks of the entries a chained insert carries, as a write of
 * each would make them: 0, or -1. Each store must share the row's
 * RocksDB, so that one WriteBatch holds them all.
 */
int check_entries(sm1::session_t *s, const store_t &row,
                  const std::vector<sm1::put_t> &entries) {
  for (const sm1::put_t &e : entries) {
    if (e.value.size() > sm1::max_datalen) {
      return set_error(sm1::SM_ERR_INVALID, "value of {} bytes exceeds {}",
                       e.value.size(), sm1::max_datalen);
    }
    if (access_enter(s, xct_view(s), e.storeid, e.key.data(), e.key.size()) !=
        0) {
      return -1;
    }
    const store_t &st = session_store(s, e.storeid);
    if (!st.cf) {
      return set_error(sm1::SM_ERR_CORRUPT, "store {} has no column family",
                       e.storeid);
    }
    if (st.rdb != row.rdb || st.owner != row.owner) {
      return set_error(sm1::SM_ERR_INVALID,
                       "an entry's store is not beside its row's");
    }
    if (load_open_on(s, e.storeid)) {
      return set_error(sm1::SM_ERR_INVALID,
                       "a bulk load is open into the store");
    }
  }
  return 0;
}

/* The first entry another holder's lock keeps s from writing, or nullptr. */
const sm1::put_t *locked_entry(sm1::session_t *s,
                               const std::vector<sm1::put_t> *entries) {
  if (entries) {
    for (const sm1::put_t &e : *entries) {
      if (lock_write_check(s, e.storeid, e.key) != 0) {
        return &e;
      }
    }
  }
  return nullptr;
}

/*
 * Check existence, then put one new chained version (../ROWSTORE.md §4.2).
 * With pin, the row an update or erase replaces is pinned into it once
 * the write is made; on failure pin keeps what it held.
 */
int chain_write(sm1::session_t *s, uint64_t storeid, write_op_t op,
                rocksdb::Slice key, rocksdb::Slice data, sm1::rawpin_t *pin,
                sm1::key_kept_fn kept, void *ctx,
                const std::vector<sm1::put_t> *entries) {
  const store_t &st = chained_store(s, storeid);
  if (!st.cf) {
    return -1;
  }
  // Refuse writes in a read-only transaction, which may still
  // write a temporary store.
  if (!st.owner && xct_check_readonly(s) != 0) {
    return -1;
  }
  // A load open into the store has keys this write cannot be
  // checked against: they are not in the store yet.
  if (load_open_on(s, storeid)) {
    return set_error(sm1::SM_ERR_INVALID, "a bulk load is open into the store");
  }
  // Refuse a bad entry before anything is written.
  if (entries && 0 != check_entries(s, st, *entries)) {
    return -1;
  }
  const size_t nentry = entries ? entries->size() : 0;
  // Check the key and put the version under its latch, so no other
  // write of it comes between (../LOCKMGR.md §1.7). The entries need
  // no latch: only the writer of this row writes their keys, and no one
  // locks them (sm1::put_t).
  std::unique_lock<std::mutex> latch(lock_latch(s->db, storeid, key));
  const bool inserting = op == WRITE_INSERT || op == WRITE_INSERT_NEW ||
                         op == WRITE_INSERT_SEALED ||
                         op == WRITE_INSERT_MOVED_IN ||
                         op == WRITE_INSERT_TOMBSTONE;
  const bool erasing =
      op == WRITE_DELETE || op == WRITE_MOVE || op == WRITE_SEAL;
  std::unique_ptr<checked_t> cp;
  // The write's mode: X, or NKU for an update that keeps its key.
  sm1::lockmode_t mode = sm1::SM_LOCKMODE_EX;
  for (;;) {
    int waited = 0;
    mode = sm1::SM_LOCKMODE_EX;
    if (op == WRITE_INSERT_NEW) {
      // A key no version of was ever written has none to check: no
      // read. A debug build reads, to catch a caller wrong about it.
      cp = std::make_unique<checked_t>();
#ifndef NDEBUG
      if (0 != chain_latest(s, st, key, cp.get())) {
        return -1;
      }
      assert(!cp->have_head);
#endif
    } else {
      // Look from CURR, afresh each time round.
      cp = std::make_unique<checked_t>();
      if (0 != chain_latest(s, st, key, cp.get())) {
        return -1;
      }
      // Another transaction's uncommitted version is its lock: wait
      // for that transaction, without the latch.
      if (cp->inflight != 0) {
        latch.unlock();
        waited = lock_wait_xact(s, cp->inflight);
        if (waited != 0) {
          return lock_wait_error(s, waited);
        }
        latch.lock();
        continue;
      }
      // An update that keeps its key, against the version it replaces,
      // read under this latch, is NKU (../LOCKMGR.md §1.13). Over an
      // own version, that version must have kept it too: the flag says
      // the key is the last committed version's, and an earlier write
      // of this transaction that changed it, or inserted the row, is
      // not to be hidden.
      if (op == WRITE_UPDATE && kept && cp->live &&
          (cp->own_seq == 0 || cp->own_kept) &&
          kept(ctx, chain_found_row(*cp),
               std::string_view(data.data(), data.size()))) {
        mode = sm1::SM_LOCKMODE_NKU;
      }
    }
    // Another transaction's explicit lock that the write, of the row
    // or of an entry, conflicts with: wait for it, without the latch.
    // A temporary store is the session's alone. Done looking
    // otherwise: this write goes on with the latch held.
    if (st.owner) {
      break;
    }
    uint64_t locked_store = storeid;
    rocksdb::Slice locked_key = key;
    sm1::lockmode_t locked_mode = mode;
    if (lock_write_check(s, storeid, key, mode) == 0) {
      const sm1::put_t *e = locked_entry(s, entries);
      if (nullptr == e) {
        break;
      }
      locked_store = e->storeid;
      locked_key = e->key;
      locked_mode = sm1::SM_LOCKMODE_EX;
    }
    latch.unlock();
    waited = lock_wait(s, lock_row_id(locked_store, locked_key), locked_mode);
    if (waited != 0) {
      return lock_wait_error(s, waited);
    }
    // Look again from the start.
    latch.lock();
  }
  checked_t &c = *cp;
  // The running statement changed this row already (../XCTMGR.md §5).
  if (!inserting && s->stmt_marked && c.own_seq > s->stmt_seq) {
    return set_error(sm1::SM_ERR_SELFMODIFIED,
                     "the row was already changed by this statement");
  }
  // A move of sm's own changed no row: first-committer-wins judges
  // the version under it (../COLSTORE.md §10.2). A moved-in version
  // the snapshot does not see is told to the caller, once the write
  // is done. c.commit_ts stays the version's own: it stamps the copy.
  const bool over_moved_in = c.moved_in && c.commit_ts > s->snapshot_ts;
  uint64_t conflict_ts = c.commit_ts;
  if (c.sealed &&
      0 != chain_under_commit_ts(s, st, c.sealed_prev, &conflict_ts)) {
    return -1;
  }
  // Something committed after we began (../ROWSTORE.md §4.4).
  if (conflict_ts > s->snapshot_ts) {
    if (s->level == sm1::xctlevel_t::read_committed) {
      if (!inserting && !lock_has_latest(s, storeid, key)) {
        // Keep the key locked until the re-read and the repeated
        // write (../ROWSTORE.md §4.6, ../LOCKMGR.md §1.9).
        lock_try(s, lock_row_id(storeid, key), mode);
        return set_error(sm1::SM_ERR_UPDATED,
                         "key was changed by a transaction that committed "
                         "after this one began; sm1_read_latest it first");
      }
    } else {
      // First-committer-wins, aborting the loser. The latch goes
      // first: the abort drops stores, and the latch is held only
      // to check a key and put a version (../LOCKMGR.md §3.5).
      latch.unlock();
      return xct_fail_retryable(
          s, sm1::SM_ERR_CONFLICT,
          "key was changed by a transaction that committed after "
          "this one began");
    }
  }
  // Over a move's version the row is elsewhere, and the caller
  // follows it; only an insert goes in over a sealed tombstone. A
  // moved-in version is the row, here: a write goes on over it.
  if (c.sealed && !c.moved_in && (c.live || !inserting)) {
    return set_error(sm1::SM_ERR_SEALED, "a move took the row elsewhere");
  }
  if (inserting && c.live) {
    return set_error(sm1::SM_ERR_DUPKEY, "key already exists");
  }
  if (!inserting && !c.live) {
    return c.moved
               ? set_error(sm1::SM_ERR_MOVED, "the row moved to another key")
               : set_error(sm1::SM_ERR_NOTFOUND, "key does not exist");
  }
  // Refuse a transaction's 2^32nd write.
  if (nentry >= UINT32_MAX - s->seq) {
    return set_error(sm1::SM_ERR_INVALID, "too many writes in one transaction");
  }
  // Allocate the xid at the first write (../XCTMGR.md §2.1).
  if (s->xid == 0 && xct_alloc_xid(s) != 0) {
    return -1;
  }
  uint32_t seq = s->seq + 1;
  // No iterator opened before now serves the session's reads.
  s->write_gen++;
  uint64_t wts;
  if (db_alloc_ts(s->db, &wts) != 0) {
    return -1;
  }
  chain_version_t nv;
  nv.flags = op == WRITE_INSERT_SEALED      ? version_sealed
             : op == WRITE_INSERT_MOVED_IN  ? version_sealed | version_moved_in
             : op == WRITE_INSERT_TOMBSTONE ? version_tombstone
             : !erasing                     ? 0
             : op == WRITE_MOVE             ? version_tombstone | version_moved
             : op == WRITE_SEAL             ? version_tombstone | version_sealed
                                            : version_tombstone;
  // KS passes over it (../LOCKMGR.md §1.13).
  if (sm1::SM_LOCKMODE_NKU == mode) {
    nv.flags |= version_key_kept;
  }
  nv.xid = s->xid;
  nv.wts = wts;
  nv.seq = seq;
  nv.payload = erasing ? rocksdb::Slice() : data;
#ifndef NDEBUG
  // A test's stand-in for what may run between the read and the copy.
  if (copy_hook_fn hook = g_copy_hook) {
    hook(s->db);
  }
#endif
  rocksdb::WriteBatch batch;
  uint64_t bytes = 0;
  if (c.have_head && !c.head_dead) {
    // CURR's version moves to OLD, displaced by us, under this write's wts
    // as its id. A wts is never used again, not after a reopen either: a
    // prev can name an entry that compaction dropped, and the row reaper
    // deletes what it names (../ROWSTORE.md §3.5).
    const uint64_t id = wts;
    chain_version_t moved = c.head;
    stamp_copy(&moved, c.commit_ts);
    // No sweep's pass is sure to visit the copy: another's has its stamp.
    assert((moved.flags & version_stamped) || moved.xid == s->xid);
    moved.displaced = s->xid;
    batch_put(batch, st, old_key(id), chain_value(moved, true), bytes);
    nv.prev = id;
  } else if (c.have_head) {
    // A dead version in CURR is overwritten; the version it hid,
    // if any, is displaced by us now, and the dead ones it passed
    // are no chain's. The ts they leave at keeps them for readers
    // already on their way (../ROWSTORE.md §4.2).
    uint64_t now = 0;
    if (!c.passed.empty() && db_alloc_ts(s->db, &now) != 0) {
      return -1;
    }
    for (uint64_t id : c.passed) {
      chain_version_t gone;
      rocksdb::PinnableSlice buf;
      int r = get_old(st, id, &buf, &gone);
      if (r < 0) {
        return -1;
      }
      if (r == 0) {
        gone.flags |= chain_unlinked;
        gone.displaced = now;
        batch_put(batch, st, old_key(id), chain_value(gone, true), bytes);
      }
    }
    if (c.found && c.at != 0) {
      chain_version_t hid = c.version;
      stamp_copy(&hid, c.commit_ts);
      assert((hid.flags & version_stamped) || hid.xid == s->xid);
      hid.flags &= ~chain_displaced_stamped;
      hid.displaced = s->xid;
      batch_put(batch, st, old_key(c.at), chain_value(hid, true), bytes);
      nv.prev = c.at;
    } else {
      nv.prev = 0;
    }
  }
  batch_put(batch, st, curr_key(key), chain_value(nv, false), bytes);
  // The entries' versions, each with the next seq, the row's first:
  // a rollback, newest first, removes them before the row.
  std::vector<size_t> entry_bytes(nentry);
  for (size_t i = 0; i < nentry; i++) {
    const sm1::put_t &e = (*entries)[i];
    const store_t &est = session_store(s, e.storeid);
#ifndef NDEBUG
    if (0 != access_assert_free(s, e.storeid, e.key)) {
      return -1;
    }
#endif
    std::string vkey = version_key(e.key, wts, seq + 1 + i);
    std::string vval = version_value(0, s->xid, e.value);
    batch.Put(est.cf, vkey, vval);
    entry_bytes[i] = vkey.size() + vval.size();
  }
  // Put the versions eagerly; they are not synced (../ROWSTORE.md §4 step 5).
  rocksdb::Status status = st.rdb->Write(xct_write_options(s, st), &batch);
  if (!status.ok()) {
    return set_status_error(status, "write version");
  }
  // Every entry, OLD's too, counts under the row's key: OLD keys
  // carry no relid, and a table's size takes in its old rows.
  count_write(st, std::string_view(key.data(), key.size()), bytes);
  // Advance seq, and make the write visible to ourselves.
  // Kept until the caller asks (sm1::wrote_over_moved_in).
  s->over_moved_in = s->over_moved_in || over_moved_in;
  s->seq = seq + nentry;
  s->seq_hwm = s->seq;
  s->wts_hi = wts;
  // The write used the re-read; the next needs its own.
  lock_clear_latest(s, storeid, key);
  // So a rollback to a savepoint can put the chain back
  // (../ROWSTORE.md §4.7).
  access_undo_add(s, {storeid, key.ToString(), wts, seq, true});
  // Count and record each entry, as its own write would.
  for (size_t i = 0; i < nentry; i++) {
    const sm1::put_t &e = (*entries)[i];
    count_write(session_store(s, e.storeid), e.key, entry_bytes[i]);
    lock_clear_latest(s, e.storeid, e.key);
    access_undo_add(
        s, {e.storeid, e.key, wts, static_cast<uint32_t>(seq + 1 + i)});
  }
  // The row replaced, for the caller's old image.
  if (pin && !inserting) {
    pin_checked(c, pin);
  }
  // A temporary store has no other reader, and bars a prepare.
  if (st.owner) {
    s->temp_touched = true;
    return 0;
  }
  // After the put, look for readers the write invalidates (../ROWSTORE.md
  // §3.7).
  ssi_on_write(s, storeid, key);
  for (size_t i = 0; i < nentry; i++) {
    ssi_on_write(s, (*entries)[i].storeid, (*entries)[i].key);
  }
  return 0;
}

/*
 * The checks of a chained write's arguments, then the write; with
 * pin, the row replaced pinned into it and viewed by *old.
 */
int write_chained(sm1::session_t *s, write_op_t op, uint64_t storeid,
                  std::string_view key, std::string_view data,
                  sm1::rawpin_t *pin = nullptr, std::string_view *old = nullptr,
                  sm1::key_kept_fn kept = nullptr, void *ctx = nullptr,
                  const std::vector<sm1::put_t> *entries = nullptr) {
  if (old) {
    *old = std::string_view();
  }
  // Require an active, non-prepared transaction.
  if (xct_check_active(s) != 0) {
    return -1;
  }
  if (data.size() > sm1::max_datalen) {
    return set_error(sm1::SM_ERR_INVALID, "value of {} bytes exceeds {}",
                     data.size(), sm1::max_datalen);
  }
  // Validate the storeid and key at the current view.
  if (access_enter(s, xct_view(s), storeid, key.data(), key.size()) != 0) {
    return -1;
  }
  int r = chain_write(s, storeid, op, rocksdb::Slice(key.data(), key.size()),
                      rocksdb::Slice(data.data(), data.size()), pin, kept, ctx,
                      entries);
  if (0 == r && pin && old) {
    *old = std::string_view(pin->row.data(), pin->row.size());
  }
  return r;
}

/* sm1::chain_read_latest, minus the out-of-memory guard. */
int read_latest_chained(sm1::session_t *s, uint64_t storeid,
                        std::string_view key, sm1::rawpin_t *pin,
                        std::string_view &data) {
  data = std::string_view();
  sm1::unpin(pin);
  if (xct_check_active(s) != 0) {
    return -1;
  }
  if (access_enter(s, xct_view(s), storeid, key.data(), key.size()) != 0) {
    return -1;
  }
  const store_t &st = chained_store(s, storeid);
  if (!st.cf) {
    return -1;
  }
  rocksdb::Slice k(key.data(), key.size());
  checked_t c;
  if (0 != chain_latest(s, st, k, &c, true)) {
    return -1;
  }
  // Only read committed has a snapshot to look past; above it, the
  // transaction's own newest version alone (sm1::read_latest).
  if (s->level != sm1::xctlevel_t::read_committed && c.own_seq == 0) {
    return set_error(sm1::SM_ERR_INVALID,
                     "sm1_read_latest requires READ COMMITTED, or a "
                     "version of this transaction's own");
  }
  // Something must keep the newest version from changing: a lock on
  // the key, or a write of our own still in flight (../LOCKMGR.md §1.7).
  sm1::lockmode_t mode;
  bool held = lock_held(s, storeid, k, &mode);
  if (!held && c.own_seq == 0 && !st.owner) {
    return set_error(sm1::SM_ERR_INVALID,
                     "sm1_read_latest requires a lock held on the key, or "
                     "a write of it by this transaction");
  }
  // A holder no other writer passes, X or NKU, may now write: an
  // NKU holder's write that changes the key converts to X first.
  if (held && (mode == sm1::SM_LOCKMODE_EX || mode == sm1::SM_LOCKMODE_NKU)) {
    lock_set_latest(s, storeid, k);
  }
  if (c.moved) {
    return set_error(sm1::SM_ERR_MOVED, "the row moved to another key");
  }
  // A move of sm's own took it: the caller follows the row. A
  // moved-in version is the row, here.
  if (c.sealed && !c.moved_in) {
    return set_error(sm1::SM_ERR_SEALED, "a move took the row elsewhere");
  }
  if (!c.live) {
    return 1;
  }
  pin_checked(c, pin);
  data = std::string_view(pin->row.data(), pin->row.size());
  return 0;
}

/*
 * Whether key's row changed its key in a version committed after the
 * snapshot at ts (../LOCKMGR.md §1.13): a tombstone, or a version not
 * flagged version_key_kept. The walk goes from CURR through OLD by prev,
 * past versions in flight or dead, to the first committed at or before
 * ts. 1 if it changed, 0 if not, -1 on error.
 */
int key_changed_since(sm1::session_t *s, const store_t &st, rocksdb::Slice key,
                      uint64_t ts) {
  // Hold a read epoch until the statuses are resolved.
  uint64_t epoch = db_read_enter(s->db);
  defer { db_read_leave(s->db, epoch); };
  rocksdb::PinnableSlice buf;
  chain_version_t v;
  int r = get_curr(st, key, &buf, &v);
  for (;;) {
    if (r != 0) {
      return r < 0 ? -1 : 0;
    }
    uint64_t at = v.commit_ts;
    xct_state_t state = XCT_COMMITTED;
    if (!(v.flags & version_stamped)) {
      state = xct_status(s->db, v.xid, &at);
    }
    if (XCT_ERROR == state) {
      return -1;
    }
    if (XCT_COMMITTED == state) {
      if (at <= ts) {
        return 0;
      }
      if ((v.flags & version_tombstone) || !(v.flags & version_key_kept)) {
        return 1;
      }
    }
    if (0 == v.prev) {
      return 0;
    }
    // Only v's flags and stamps are read on: its payload may go.
    rocksdb::PinnableSlice older;
    r = get_old(st, v.prev, &older, &v);
  }
}

/* sm1::chain_lock_row and chain_trylock_row, minus the out-of-memory guard. */
int lock_chained(sm1::session_t *s, uint64_t storeid, std::string_view key,
                 sm1::lockmode_t mode, bool nowait, bool as_read,
                 uint16_t kind) {
  if (xct_check_active(s) != 0) {
    return -1;
  }
  if (static_cast<int>(mode) < 0 ||
      static_cast<int>(mode) > sm1::SM_LOCKMODE_NKU) {
    return set_error(sm1::SM_ERR_INVALID, "unknown lock mode {}", (int)mode);
  }
  if (access_enter(s, xct_view(s), storeid, key.data(), key.size()) != 0) {
    return -1;
  }
  const store_t &st = chained_store(s, storeid);
  if (!st.cf) {
    return -1;
  }
  rocksdb::Slice k(key.data(), key.size());
  // A temporary store is the session's alone: there is no one to
  // lock a row against (TEMPTABLE.md §3.4); only the transaction's
  // own later change of a row read refuses the lock.
  if (st.owner) {
    if (!as_read) {
      return 0;
    }
    checked_t c;
    if (chain_latest(s, st, k, &c) != 0) {
      return -1;
    }
    return lock_self_modified(s, c.own_seq);
  }
  uint64_t commit_ts = 0;
  for (;;) {
    uint64_t inflight;
    {
      // Under the key's latch, so no write of it comes between the
      // check and the lock (../LOCKMGR.md §1.5).
      std::lock_guard<std::mutex> latch(lock_latch(s->db, storeid, k));
      checked_t c;
      if (chain_latest(s, st, k, &c) != 0) {
        return -1;
      }
      // A row read, changed by a later write of this transaction:
      // not locked.
      if (as_read && lock_self_modified(s, c.own_seq) != 0) {
        return -1;
      }
      inflight = c.inflight;
      commit_ts = c.commit_ts;
      // A move's version changed no row: judge by the one under it.
      if (c.sealed &&
          chain_under_commit_ts(s, st, c.sealed_prev, &commit_ts) != 0) {
        return -1;
      }
      // KS passes over another's version in flight that kept the key,
      // and checks against the newest committed one under it
      // (../LOCKMGR.md §1.13).
      if (inflight != 0 && c.inflight_kept && sm1::SM_LOCKMODE_KS == mode) {
        checked_t under;
        if (chain_latest(s, st, k, &under, true) != 0) {
          return -1;
        }
        inflight = 0;
        commit_ts = under.commit_ts;
      }
      // Free of uncommitted writes: take the lock if no holder
      // conflicts.
      if (inflight == 0 &&
          lock_try(s, lock_row_id(storeid, k), mode, kind) == 0) {
        break;
      }
    }
    if (nowait) {
      return 1;
    }
    // Wait, without the latch, for the uncommitted writer, or for the
    // holders that conflict.
    int waited = inflight != 0
                     ? lock_wait_xact(s, inflight)
                     : lock_wait(s, lock_row_id(storeid, k), mode, kind);
    if (waited != 0) {
      return lock_wait_error(s, waited);
    }
  }
  // Read committed runs no check: the lock is held and the call
  // returns 0, never SM_ERR_CONFLICT, however newer the row's last
  // commit than the snapshot. The caller then reads the row with
  // sm1::chain_read_latest, which needs this lock (../LOCKMGR.md §1.6).
  if (s->level == sm1::xctlevel_t::read_committed) {
    return 0;
  }
  // The lock held, a version committed after the transaction began
  // fails it (../LOCKMGR.md §4.11); in KS, only one that changed the key
  // (§1.13).
  if (commit_ts > s->snapshot_ts && sm1::SM_LOCKMODE_KS == mode) {
    int changed = key_changed_since(s, st, k, s->snapshot_ts);
    if (changed < 0) {
      return -1;
    }
    commit_ts = changed ? commit_ts : 0;
  }
  if (commit_ts > s->snapshot_ts) {
    return xct_fail_retryable(s, sm1::SM_ERR_CONFLICT,
                              "key was changed by a transaction that "
                              "committed after this one began");
  }
  return 0;
}

int chain_resolve(sm1::session_t *s, const store_t &st, uint64_t storeid,
                  rocksdb::Slice key, const view_t &view, int r,
                  chain_version_t &v, sm1::rawpin_t *pin);

/*
 * The version of key a reader at view sees, into pin: 0, 1 if it
 * sees none, or -1 (../ROWSTORE.md §5.3).
 */
int chain_get(sm1::session_t *s, const store_t &st, uint64_t storeid,
              const view_t &view, rocksdb::Slice key, sm1::rawpin_t *pin) {
  // Under SERIALIZABLE, the SIREAD entry comes before the read. A
  // temporary store takes none.
  if (!st.owner) {
    ssi_on_read(s, storeid, key);
  }
  // Hold a read epoch until the statuses are resolved.
  uint64_t epoch = db_read_enter(s->db);
  defer { db_read_leave(s->db, epoch); };
  chain_version_t v;
  int r = get_curr(st, key, &pin->got, &v);
  return chain_resolve(s, st, storeid, key, view, r, v, pin);
}

/*
 * From v, a key's newest version as get_curr() read it with r, to
 * the version a reader at view sees, into pin, following the chain
 * through OLD: 0, 1 if it sees none, or -1 (../ROWSTORE.md §5.3). The
 * caller holds a read epoch. key is the userkey: when its newest
 * version is a dead writer's, the read queues the key for the worker
 * to put the version before it back (../GC.md §4.2).
 */
int chain_resolve(sm1::session_t *s, const store_t &st, uint64_t storeid,
                  rocksdb::Slice key, const view_t &view, int r,
                  chain_version_t &v, sm1::rawpin_t *pin) {
  // The first version is the newest, CURR's; the rest are OLD's.
  bool newest = true;
  for (;;) {
    if (r != 0) {
      return r;
    }
    bool dead = false;
    uint64_t commit_ts = 0;
    int seen = access_visible(s->db, v.as_version(), view,
                              newest ? &dead : nullptr, &commit_ts);
    if (seen < 0) {
      return -1;
    }
    // A temporary store's keys are not the worker's to repair.
    if (dead && nullptr == st.owner) {
      chain_report(s->db, storeid, key, v.xid);
    }
    // A CURR seen, with a chain behind it, for the row reaper to cut
    // once it is settled (../GC.md §13.5).
    if (newest && seen == 1 && nullptr == st.owner) {
      chain_note_reap(s->db, storeid, key, v, commit_ts);
    }
    newest = false;
    if (seen == 1) {
      if (v.flags & version_tombstone) {
        return 1;
      }
      pin->row = v.payload;
      return 0;
    }
    // Passed: under SSI, its writer is owed an edge.
    if (access_skip(s, v.as_version(), view) != 0) {
      return -1;
    }
    if (0 == v.prev) {
      return 1;
    }
    // The version before it, in OLD; gone means none is anyone's.
    r = get_old(st, v.prev, &pin->got, &v);
  }
}

/* sm1::chain_read into pin, minus the argument checks' details. */
int read_chained(sm1::session_t *s, uint64_t storeid, std::string_view key,
                 sm1::rawpin_t *pin, std::string_view &data) {
  data = std::string_view();
  if (xct_check_active(s) != 0) {
    return -1;
  }
  if (!pin) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_chain_read: pin is NULL");
  }
  // The pin lets go of what it held, as any read into it does.
  sm1::unpin(pin);
  view_t view = xct_read_view(s);
  if (access_enter(s, view, storeid, key.data(), key.size()) != 0) {
    return -1;
  }
  const store_t &st = chained_store(s, storeid);
  if (!st.cf) {
    return -1;
  }
  int r = chain_get(s, st, storeid, view,
                    rocksdb::Slice(key.data(), key.size()), pin);
  if (r != 0) {
    sm1::unpin(pin);
    return r;
  }
  data = std::string_view(pin->row.data(), pin->row.size());
  return 0;
}

/*
 * sm1::chain_read_batch, minus the argument checks' details
 * (../ROWSTORE.md §7.2).
 * 1. Make each key's checks and SIREAD entry, as a single read makes
 *    them.
 * 2. Enter a read epoch, held until every key is resolved.
 * 3. If the keys ascend, and neither bi's caller nor a batch of bi's
 *    found the store's keys scattered, read their newest versions by one
 * iterator: bi's, refreshed, or one made and kept in bi. Seek the first key,
 * then step at most four times to each next one; stop at the first key the
 * steps miss. If that is the second key, mark bi missed, and let its iterator
 * go.
 * 4. Read the newest versions of the keys left by one MultiGet.
 * 5. Resolve each key as chain_get() resolves one.
 */
int read_chained_batch(sm1::session_t *s, uint64_t storeid,
                       const std::string_view *keys, size_t n,
                       sm1::rawpin_t **pins, std::string_view *data, int *rc,
                       sm1::batch_iter_t *bi) {
  if (xct_check_active(s) != 0) {
    return -1;
  }
  if (n > 0 && (!keys || !pins || !data || !rc)) {
    return set_error(sm1::SM_ERR_INVALID,
                     "sm1_chain_read_batch: an argument is NULL");
  }
  for (size_t i = 0; i < n; i++) {
    if (!pins[i]) {
      return set_error(sm1::SM_ERR_INVALID,
                       "sm1_chain_read_batch: a pin is NULL");
    }
    // Each pin lets go of what it held, as any read into it does.
    sm1::unpin(pins[i]);
    data[i] = std::string_view();
    rc[i] = 1;
  }
  if (n == 0) {
    return 0;
  }
  view_t view = xct_read_view(s);
  for (size_t i = 0; i < n; i++) {
    if (access_enter(s, view, storeid, keys[i].data(), keys[i].size()) != 0) {
      return -1;
    }
  }
  const store_t &st = chained_store(s, storeid);
  if (!st.cf) {
    return -1;
  }
  // Under SERIALIZABLE, the SIREAD entries come before the reads.
  if (!st.owner) {
    for (size_t i = 0; i < n; i++) {
      ssi_on_read(s, storeid, rocksdb::Slice(keys[i].data(), keys[i].size()));
    }
  }
  // Hold a read epoch until the statuses are resolved.
  uint64_t epoch = db_read_enter(s->db);
  defer { db_read_leave(s->db, epoch); };
  // The keys' current-version keys, for steps 3 and 4, end to end in
  // buffers the thread keeps: a batch is read a few rows apart, and
  // no call this one makes reads another.
  thread_local std::string ckeys;
  thread_local std::vector<size_t> ends;
  thread_local std::vector<rocksdb::Slice> slices;
  thread_local std::vector<rocksdb::PinnableSlice> got;
  thread_local std::vector<rocksdb::Status> status;
  ckeys.clear();
  ends.resize(n);
  for (size_t i = 0; i < n; i++) {
    ckeys.push_back(key_class_current);
    ckeys.append(keys[i].data(), keys[i].size());
    ends[i] = ckeys.size();
  }
  slices.resize(n);
  for (size_t i = 0, at = 0; i < n; at = ends[i], i++) {
    slices[i] = rocksdb::Slice(ckeys.data() + at, ends[i] - at);
  }
  status.assign(n, rocksdb::Status());
  // A version MultiGet read and the call did not move to a pin goes
  // with the call, not with the thread.
  defer {
    for (rocksdb::PinnableSlice &g : got) {
      g.Reset();
    }
  };
  // Keys in ascending order, as a range of an index names its rows
  // in its key's order and close: one iterator seeks the first and
  // steps to each next, where MultiGet searches the index and a block
  // for every key (../ROWSTORE.md).
  bool ascending = n > 1;
  for (size_t i = 1; ascending && i < n; i++) {
    ascending = slices[i - 1].compare(slices[i]) < 0;
  }
  // Keys far apart, which the steps do not reach, go back to
  // MultiGet from the first the steps miss on; and every key, once a
  // batch of the store's found its keys that far apart.
  if (bi && (bi->scattered || (bi->missed && bi->storeid == storeid))) {
    ascending = false;
  }
  size_t done = 0;
  if (ascending) {
    std::unique_ptr<rocksdb::Iterator> own;
    rocksdb::Iterator *it = nullptr;
    if (bi && bi->it && bi->session == s && bi->storeid == storeid &&
        bi->cf == st.cf) {
      // The kept iterator, brought to the store as it is now, as a
      // new one would hold it: a cheap step while the store's files
      // and memtables are as they were.
      rocksdb::Status rs = bi->it->Refresh();
      if (!rs.ok()) {
        return set_status_error(rs, "refresh a batch iterator");
      }
      it = bi->it.get();
    } else {
      rocksdb::ReadOptions ro;
      // Across keys, past the CF's prefix extractor.
      ro.total_order_seek = true;
      own.reset(st.rdb->NewIterator(ro, st.cf));
      it = own.get();
      if (bi) {
        // Kept for the caller's next batch, on the session's list,
        // so the transaction's end lets go of it.
        batch_iter_release(bi);
        bi->it = std::move(own);
        bi->storeid = storeid;
        bi->cf = st.cf;
        bi->session = s;
        bi->missed = false;
        s->batch_iters.insert(bi);
      }
    }
    bool placed = false;
    int seeks = 0;
    for (; done < n; done++) {
      size_t i = done;
      // A few steps forward from the last key: a miss goes to MultiGet.
      for (int step = 0; placed && it->Valid() &&
                         it->key().compare(slices[i]) < 0 && step < 4;
           step++) {
        it->Next();
      }
      if (!placed || !it->Valid() || it->key().compare(slices[i]) < 0) {
        if (placed && ++seeks == 1) {
          // No key past the first reached: the keys are scattered,
          // as an uncorrelated index's rows are. A seek costs more
          // than a MultiGet's key, so the next batches skip it.
          if (bi && 1 == done) {
            batch_iter_release(bi);
            bi->missed = true;
          }
          break;
        }
        it->Seek(slices[i]);
        placed = true;
      }
      if (it->Valid() && it->key() == slices[i]) {
        // Copied into the key's pin, whose buffer a pin read again
        // keeps: the iterator goes with the call, the pin stays.
        pins[i]->got.PinSelf(it->value());
        status[i] = rocksdb::Status::OK();
      } else if (!it->status().ok()) {
        status[i] = it->status();
      } else {
        status[i] = rocksdb::Status::NotFound();
      }
    }
  }
  if (done < n) {
    // MultiGet fills an array of its own, moved to the pins below.
    if (got.size() < n - done) {
      got.resize(n - done);
    }
    st.rdb->MultiGet(rocksdb::ReadOptions(), st.cf, n - done,
                     slices.data() + done, got.data(), status.data() + done,
                     false);
  }
  for (size_t i = 0; i < n; i++) {
    sm1::rawpin_t *pin = pins[i];
    chain_version_t v;
    int r = 0;
    if (status[i].IsNotFound()) {
      r = 1;
    } else if (!status[i].ok()) {
      return set_status_error(status[i], "read a version");
    } else {
      // The version's bytes into the key's pin, where the iterator's
      // are already, then decoded there.
      if (i >= done) {
        pin->got = std::move(got[i - done]);
      }
      if (!chain_decode(pin->got, &v, false)) {
        return set_error(sm1::SM_ERR_CORRUPT, "malformed version");
      }
    }
    // The userkey is the slice less its class byte.
    r = chain_resolve(
        s, st, storeid,
        rocksdb::Slice(slices[i].data() + 1, slices[i].size() - 1), view, r, v,
        pin);
    if (r < 0) {
      return -1;
    }
    rc[i] = r;
    if (r == 0) {
      data[i] = std::string_view(pin->row.data(), pin->row.size());
    } else {
      sm1::unpin(pin);
    }
  }
  return 0;
}

/* sm1::chain_scan, minus the out-of-memory guard. */
sm1::scan_t *scan_chained(sm1::session_t *s, uint64_t storeid,
                          std::string_view skey, bool has_skey,
                          int skey_inclusive, std::string_view ekey,
                          bool has_ekey, int ekey_inclusive) {
  if (xct_check_active(s) != 0) {
    return nullptr;
  }
  // The view the cursor reads at, fixed from now on.
  view_t view = xct_read_view(s);
  if (access_enter(s, view, storeid, "", 0) != 0 ||
      (has_skey &&
       access_enter(s, view, storeid, skey.data(), skey.size()) != 0) ||
      (has_ekey &&
       access_enter(s, view, storeid, ekey.data(), ekey.size()) != 0)) {
    return nullptr;
  }
  const store_t &st = chained_store(s, storeid);
  if (!st.cf) {
    return nullptr;
  }
  std::unique_ptr<sm1::scan_t> c(new sm1::scan_t);
  c->session = s;
  c->id = ++s->next_scan_id;
  // Freeze the view: later writes stay invisible to it.
  c->snapshot_ts = view.snapshot_ts;
  c->xid = view.xid;
  c->seq_hwm = view.seq_hwm;
  c->chained = true;
  c->cf = st.cf;
  c->chain_storeid = storeid;
  // A temporary store's keys are not the worker's to repair.
  c->report_dead = nullptr == st.owner;
  // Under SERIALIZABLE, register the range before the snapshot, so a
  // write into it after the snapshot finds the SIREAD entry (../ROWSTORE.md
  // §5.6). A temporary store takes none.
  if (!st.owner) {
    ssi_range_open(c.get(), storeid, has_skey ? skey.data() : nullptr,
                   skey.size(), skey_inclusive,
                   has_ekey ? ekey.data() : nullptr, ekey.size(),
                   ekey_inclusive);
  }
  // Count the cursor as a reader for its whole life (../GC.md §1), then take
  // the RocksDB snapshot, at which CURR and OLD are both read.
  c->epoch = db_read_enter(s->db);
  c->rdb = st.rdb;
  c->snap = st.rdb->GetSnapshot();
  rocksdb::ReadOptions ro;
  ro.snapshot = c->snap;
  // A scan crosses keys: in prefix mode, a current key being its own
  // prefix, it would stop at the first (../ROWSTORE.md §3.2).
  ro.auto_prefix_mode = true;
  // The current keys are plain: past ekey, inclusive, is ekey and a
  // 0 byte; with no ekey, the end of the current keys.
  if (has_ekey) {
    c->upper = curr_key(rocksdb::Slice(ekey.data(), ekey.size()));
    if (ekey_inclusive) {
      c->upper.push_back('\0');
    }
  } else {
    c->upper.assign(1, key_class_old);
  }
  c->upper_slice = rocksdb::Slice(c->upper);
  ro.iterate_upper_bound = &c->upper_slice;
  c->it.reset(st.rdb->NewIterator(ro, st.cf));
  if (has_skey) {
    c->lower.assign(skey.data(), skey.size());
    c->lower_open = !skey_inclusive;
  }
  // From skey, or from the first current key.
  chain_scan_seek(c.get(), rocksdb::Slice(c->lower),
                  !has_skey || skey_inclusive);
  s->scans.insert(c.get());
  return c.release();
}

/*
 * Whether view sees v, as access_visible: a stamped version here,
 * the common case, by its stamps alone (../XCTMGR.md §3.3, access.cc
 * visible()). *dead and *commit_ts are set as access_visible sets them.
 */
int chain_visible(sm1_internal::db_t *db,
                  const sm1_internal::chain_version_t &v,
                  const sm1_internal::view_t &view, bool *dead,
                  uint64_t *commit_ts) {
  if (v.flags & version_stamped) {
    *commit_ts = v.commit_ts;
    return v.wts <= view.snapshot_ts && v.commit_ts <= view.snapshot_ts;
  }
  return sm1_internal::access_visible(db, v.as_version(), view, dead,
                                      commit_ts);
}

} // namespace

namespace sm1_internal {

/* A chained key's newest version, past the snapshot; see session.h. */
int chain_read_newest(sm1::session_t *s, const store_t &st, rocksdb::Slice key,
                      sm1::rawpin_t *pin, std::string_view &data,
                      uint64_t &writer) {
  checked_t c;
  if (0 != chain_latest(s, st, key, &c)) {
    return -1;
  }
  if (0 != c.inflight) {
    writer = c.inflight;
    return 2;
  }
  if (!c.found || !c.live) {
    return 1;
  }
  pin_checked(c, pin);
  data = std::string_view(pin->row.data(), pin->row.size());
  return 0;
}

/* A chained key's newest version, if settled; see session.h. */
int chain_read_settled(sm1::session_t *s, const store_t &st, rocksdb::Slice key,
                       sm1::rawpin_t *pin, std::string_view &data) {
  checked_t c;
  if (0 != chain_latest(s, st, key, &c)) {
    return -1;
  }
  if (0 != c.inflight || 0 != c.own_seq || c.commit_ts > db_watermark(s->db)) {
    return 2;
  }
  if (!c.found || !c.live) {
    return 1;
  }
  pin_checked(c, pin);
  data = std::string_view(pin->row.data(), pin->row.size());
  return 0;
}

/* Put key's chain back as a rollback leaves it; see session.h. */
int chain_restore(db_t *db, const store_t &st, rocksdb::Slice key, uint64_t xid,
                  uint32_t seq_above) {
  // Whether v is one of the versions to undo.
  auto undone = [&](const chain_version_t &v) {
    return !(v.flags & version_stamped) && v.xid == xid && v.seq > seq_above;
  };
  // Hold a read epoch until the kept version's status is resolved: the
  // CF:txn sweep waits for it.
  uint64_t epoch = db_read_enter(db);
  defer { db_read_leave(db, epoch); };
  chain_version_t v;
  rocksdb::PinnableSlice buf;
  int r = get_curr(st, key, &buf, &v);
  if (r != 0) {
    return r < 0 ? -1 : 0;
  }
  // Repaired already, or overwritten: nothing to put back.
  if (!undone(v)) {
    return 0;
  }
  // Walk past the versions to undo; their OLD entries are passed.
  std::vector<uint64_t> passed;
  bool found = false;
  chain_version_t keep;
  rocksdb::PinnableSlice keep_buf;
  for (uint64_t id = v.prev; id != 0;) {
    r = get_old(st, id, &keep_buf, &keep);
    if (r < 0) {
      return -1;
    }
    if (r == 1) {
      break;
    }
    passed.push_back(id);
    if (!undone(keep)) {
      found = true;
      break;
    }
    id = keep.prev;
  }
  // The kept version's commit_ts, for its copies; 0 if it has its stamp, or
  // its writer has not committed. In doubt, put nothing back.
  uint64_t keep_ts = 0;
  if (found && !(keep.flags & version_stamped)) {
#ifndef NDEBUG
    // Let a test start a sweep after the OLD read but before the lookup.
    if (copy_hook_fn hook = g_copy_hook) {
      hook(db);
    }
#endif
    uint64_t ts;
    xct_state_t state = xct_status(db, keep.xid, &ts);
    if (XCT_ERROR == state) {
      return -1;
    }
    if (XCT_COMMITTED == state) {
      keep_ts = ts;
    }
  }
  rocksdb::WriteBatch batch;
  uint64_t bytes = 0;
  if (found) {
    // The version kept goes back to CURR, its own prev unchanged, as
    // CURR holds it: none of OLD's flags.
    chain_version_t back = keep;
    stamp_copy(&back, keep_ts);
    back.flags &= ~(chain_unlinked | chain_displaced_stamped);
    back.displaced = 0;
    batch_put(batch, st, curr_key(key), chain_value(back, false), bytes);
  } else {
    // Nothing older: the key had no version before.
    std::string k = curr_key(key);
    batch.Delete(st.cf, k);
    bytes += k.size();
  }
  // The entries passed are no chain's now; the ts they leave at keeps
  // them for readers already on their way (../ROWSTORE.md §3.5).
  if (!passed.empty()) {
    uint64_t now;
    if (db_alloc_ts(db, &now) != 0) {
      return -1;
    }
    for (uint64_t id : passed) {
      chain_version_t gone;
      rocksdb::PinnableSlice gone_buf;
      r = get_old(st, id, &gone_buf, &gone);
      if (r < 0) {
        return -1;
      }
      if (r == 0) {
        // The last one passed is the kept version's: a reader on its way
        // to it needs the stamp too.
        if (found && id == passed.back()) {
          stamp_copy(&gone, keep_ts);
        }
        gone.flags |= chain_unlinked;
        gone.displaced = now;
        batch_put(batch, st, old_key(id), chain_value(gone, true), bytes);
      }
    }
  }
  rocksdb::Status status = st.rdb->Write(store_write_options(st), &batch);
  if (!status.ok()) {
    return set_status_error(status, "put a chained version back");
  }
  // Counted under the row's key, as a write's are.
  count_write(st, std::string_view(key.data(), key.size()), bytes);
  return 0;
}

/* Queue a chained key whose newest version is dead; see db.h. */
void chain_report(db_t *db, uint64_t storeid, rocksdb::Slice key,
                  uint64_t xid) {
  // A full queue or a key already queued drops this one: a hint.
  db->repairs.push(storeid, xid, std::string_view(key.data(), key.size()));
}

/* Put back each queued chained key; see db.h. */
void chain_repair(db_t *db, const hint_queue_t::batch_t &repairs) {
  repairs.for_each([&](const hint_queue_t::record_t &r) {
    // A store whose drop or create holds X keeps its key for the next
    // run; one dropped since has nothing to repair.
    int ok = gc_store_try(db, r.storeid);
    if (1 == ok) {
      db->repairs.push(r.storeid, r.xid,
                       std::string_view(r.key.data(), r.key.size()));
      return;
    }
    store_t st = db_store(db, r.storeid);
    if (0 != ok || !st.chained) {
      return;
    }
    rocksdb::Slice key(r.key.data(), r.key.size());
    // Under the key's latch, so no write of it comes between.
    std::lock_guard<std::mutex> latch(lock_latch(db, r.storeid, key));
    if (chain_restore(db, st, key, r.xid, 0) != 0) {
      log_msg(sm1::loglevel_t::warn,
              "database {}: a chained key could not be put back: {}",
              db->name.c_str(), sm1::errmsg());
    }
  });
}

#ifndef NDEBUG
/* The row reaper's test hook; see chain.h. */
std::atomic<reap_hook_fn> g_reap_hook{nullptr};
#endif

/*
 * Cut the chain behind key's CURR version if it is settled at w
 * (../GC.md §13.5): 1 if reaped, 0 if skipped, -1 on an error.
 * 1. Under the key's latch, so no write of it comes between, read
 *    CURR again. Skip a key gone, or with no prev.
 * 2. Skip it unless CURR committed at or below w: every snapshot then
 *    sees it and stops there, so nothing behind it is read
 *    (../GC.md §13.3).
 * 3. Walk the chain from prev, and collect the ids, until prev is 0
 *    or an id is missing.
 * 4. In one batch, Delete each id, and write CURR again with no prev,
 *    stamped with its writer's commit_ts, as stamp_copy() stamps a
 *    copy: a CF:txn sweep may have stamped the stored CURR, to delete
 *    the writer's status record next, and an unstamped copy would then
 *    read as aborted. A Delete, not a SingleDelete: an OLD key can be
 *    written more than once (../GC.md §4.5).
 */
int reap_one(db_t *db, const store_t &st, uint64_t storeid, rocksdb::Slice key,
             uint64_t w) {
  std::lock_guard<std::mutex> latch(lock_latch(db, storeid, key));
  // Hold a read epoch until the statuses are resolved.
  uint64_t epoch = db_read_enter(db);
  defer { db_read_leave(db, epoch); };
  rocksdb::PinnableSlice buf;
  chain_version_t head;
  int r = get_curr(st, key, &buf, &head);
  if (0 != r || 0 == head.prev) {
    return r < 0 ? -1 : 0;
  }
  uint64_t ts = head.commit_ts;
  if (!(head.flags & version_stamped)) {
    xct_state_t state = xct_status(db, head.xid, &ts);
    if (XCT_ERROR == state) {
      return -1;
    }
    if (XCT_COMMITTED != state) {
      return 0;
    }
  }
  if (ts > w) {
    return 0;
  }
#ifndef NDEBUG
  // A test's stand-in for what may run between the read and the write.
  if (reap_hook_fn hook = g_reap_hook.load()) {
    hook(db);
  }
#endif
  rocksdb::WriteBatch batch;
  for (uint64_t id = head.prev; 0 != id;) {
    rocksdb::PinnableSlice older;
    chain_version_t v;
    r = get_old(st, id, &older, &v);
    if (r < 0) {
      return -1;
    }
    if (1 == r) {
      break;
    }
    batch.Delete(st.cf, old_key(id));
    id = v.prev;
  }
  head.prev = 0;
  head.flags |= version_stamped;
  head.commit_ts = ts;
  batch.Put(st.cf, curr_key(key), chain_value(head, false));
  // The caller holds IX on the store, so it is not dropped meanwhile:
  // a write to a dropped CF would stop RocksDB taking any write.
  rocksdb::Status status = st.rdb->Write(store_write_options(st), &batch);
  if (!status.ok()) {
    return set_status_error(status, "reap a chain");
  }
  return 1;
}

/* Position a chained cursor at target, past it if not inclusive. */
void chain_scan_seek(sm1::scan_t *c, rocksdb::Slice target, int inclusive) {
  c->on_row = false;
  std::string k = curr_key(target);
  c->it->Seek(k);
  if (!inclusive && c->it->Valid() && c->it->key() == rocksdb::Slice(k)) {
    c->it->Next();
  }
}

/* The next key a chained cursor sees, its newest version or an older one. */
int chain_scan_next(sm1::scan_t *c, std::string_view &key,
                    std::string_view &data) {
  db_t *db = c->session->db;
  view_t view = {c->snapshot_ts, c->xid, c->seq_hwm};
  rocksdb::Iterator *it = c->it.get();
  // The key handed out last is done with: step off it.
  if (c->on_row) {
    c->on_row = false;
    it->Next();
  }
  for (; it->Valid(); it->Next()) {
    // How far the scan has read, for SIREAD narrowing; also the key
    // handed out.
    c->examined = true;
    rocksdb::Slice k = it->key();
    // Keys of one length, the usual scan's, need no reallocation.
    c->last_examined.resize(k.size() - 1);
    std::memcpy(c->last_examined.data(), k.data() + 1, k.size() - 1);
    chain_version_t v;
    if (!chain_decode(it->value(), &v, false)) {
      c->state = -1;
      return set_error(sm1::SM_ERR_CORRUPT, "malformed version");
    }
    // Walk the key's chain to the version the cursor sees. The first
    // version is the newest, CURR's.
    bool newest = true;
    for (;;) {
      bool dead = false;
      uint64_t commit_ts = 0;
      int r = chain_visible(db, v, view, newest ? &dead : nullptr, &commit_ts);
      if (r < 0) {
        c->state = -1;
        return -1;
      }
      // Queue a dead newest version for the worker (../GC.md §4.2).
      if (dead && c->report_dead) {
        chain_report(db, c->chain_storeid, rocksdb::Slice(c->last_examined),
                     v.xid);
      }
      // A CURR seen, with a chain behind it, for the row reaper
      // (../GC.md §13.5).
      if (newest && 1 == r && c->report_dead) {
        chain_note_reap(db, c->chain_storeid, rocksdb::Slice(c->last_examined),
                        v, commit_ts);
      }
      newest = false;
      if (1 == r) {
        // A tombstone hides the key; a row is handed out, lent by the
        // iterator or by got until the next call.
        if (v.flags & version_tombstone) {
          break;
        }
        c->on_row = true;
        key = c->last_examined;
        data = std::string_view(v.payload.data(), v.payload.size());
        return 0;
      }
      if (0 != access_skip(c->session, v.as_version(), view)) {
        c->state = -1;
        return -1;
      }
      if (0 == v.prev) {
        break;
      }
      // The version before it, as the snapshot has it.
      r = get_old_in(c->rdb, c->cf, v.prev, &c->got, &v, c->snap);
      if (r < 0) {
        c->state = -1;
        return -1;
      }
      if (1 == r) {
        break;
      }
    }
  }
  if (!it->status().ok()) {
    c->state = -1;
    return set_status_error(it->status(), "scan");
  }
  c->state = 1;
  return 1;
}

} // namespace sm1_internal

/* Open a cursor over a chained store's keys; see sm1.h. */
int sm1::chain_scan(sm1::session_t *session, uint64_t storeid, const char *skey,
                    size_t sklen, int skey_inclusive, const char *ekey,
                    size_t eklen, int ekey_inclusive, sm1::scan_t *&out) {
  sm1::scan_t *c = scan_chained(
      session, storeid, std::string_view(skey ? skey : "", sklen), skey,
      skey_inclusive, std::string_view(ekey ? ekey : "", eklen), ekey,
      ekey_inclusive);
  if (!c) {
    return -1;
  }
  out = c;
  return 0;
}

/* Whether a store is chained; see sm1.h. */
int sm1::store_chained(sm1::session_t *session, uint64_t storeid, bool &out) {
  out = false;
  if (!session) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_store_chained: session is NULL");
  }
  // A store's layout is fixed when it is made: no snapshot is needed.
  // Read in place under store_mu shared, copying none of its handles.
  db_t *db = session->db;
  std::shared_lock<std::shared_mutex> guard(db->store_mu);
  auto it = db->stores.find(storeid);
  if (it == db->stores.end() || !it->second.cf ||
      (it->second.owner && it->second.owner != session)) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  out = it->second.chained;
  return 0;
}

/* Insert a key into a chained store; see sm1.h. */
int sm1::chain_insert(sm1::session_t *session, uint64_t storeid,
                      std::string_view key, std::string_view data,
                      const std::vector<sm1::put_t> *entries) {
  return write_chained(session, WRITE_INSERT, storeid, key, data, nullptr,
                       nullptr, nullptr, nullptr, entries);
}

/* Insert a chained key never written before; see sm1.h. */
int sm1::chain_insert_new(sm1::session_t *session, uint64_t storeid,
                          std::string_view key, std::string_view data,
                          const std::vector<sm1::put_t> *entries) {
  return write_chained(session, WRITE_INSERT_NEW, storeid, key, data, nullptr,
                       nullptr, nullptr, nullptr, entries);
}

/* Replace a chained key's value; see sm1.h. */
int sm1::chain_update(sm1::session_t *session, uint64_t storeid,
                      std::string_view key, std::string_view data,
                      sm1::key_kept_fn kept, void *ctx) {
  return write_chained(session, WRITE_UPDATE, storeid, key, data, nullptr,
                       nullptr, kept, ctx);
}

/* Replace a chained key's value, pinning the row replaced; see sm1.h. */
int sm1::chain_update(sm1::session_t *session, uint64_t storeid,
                      std::string_view key, std::string_view data,
                      sm1::rawpin_t *pin, std::string_view &old,
                      sm1::key_kept_fn kept, void *ctx) {
  return write_chained(session, WRITE_UPDATE, storeid, key, data, pin, &old,
                       kept, ctx);
}

/* Delete a chained key; see sm1.h. */
int sm1::chain_erase(sm1::session_t *session, uint64_t storeid,
                     std::string_view key) {
  return write_chained(session, WRITE_DELETE, storeid, key, {});
}

/* Delete a chained key, pinning the row deleted; see sm1.h. */
int sm1::chain_erase(sm1::session_t *session, uint64_t storeid,
                     std::string_view key, sm1::rawpin_t *pin,
                     std::string_view &old) {
  return write_chained(session, WRITE_DELETE, storeid, key, {}, pin, &old);
}

/* Delete a chained key whose row moved to another; see sm1.h. */
int sm1::chain_erase_moved(sm1::session_t *session, uint64_t storeid,
                           std::string_view key, sm1::rawpin_t *pin,
                           std::string_view &old) {
  return write_chained(session, WRITE_MOVE, storeid, key, {}, pin, &old);
}

/* Delete a chained key a move of sm's own takes; see sm1.h. */
int sm1::chain_erase_sealed(sm1::session_t *session, uint64_t storeid,
                            std::string_view key, sm1::rawpin_t *pin,
                            std::string_view &old) {
  return write_chained(session, WRITE_SEAL, storeid, key, {}, pin, &old);
}

/* Insert a chained version a move of sm's own writes; see sm1.h. */
int sm1::chain_insert_sealed(sm1::session_t *session, uint64_t storeid,
                             std::string_view key, std::string_view data) {
  return write_chained(session, WRITE_INSERT_SEALED, storeid, key, data);
}

/* Insert a chained version a move of sm's own moves in; see sm1.h. */
int sm1::chain_insert_moved_in(sm1::session_t *session, uint64_t storeid,
                               std::string_view key, std::string_view data) {
  return write_chained(session, WRITE_INSERT_MOVED_IN, storeid, key, data);
}

/* Insert a chained tombstone where no row is live; see sm1.h. */
int sm1::chain_insert_tombstone(sm1::session_t *session, uint64_t storeid,
                                std::string_view key) {
  return write_chained(session, WRITE_INSERT_TOMBSTONE, storeid, key, "");
}

/* Read a chained key's newest committed version; see sm1.h. */
int sm1::chain_read_latest(sm1::session_t *session, uint64_t storeid,
                           std::string_view key, sm1::rawpin_t *pin,
                           std::string_view &data) {
  return read_latest_chained(session, storeid, key, pin, data);
}

/* The same, into the session's own pin; see sm1.h. */
int sm1::chain_read_latest(sm1::session_t *session, uint64_t storeid,
                           std::string_view key, std::string_view &data) {
  if (!session) {
    data = std::string_view();
    return xct_check_active(session);
  }
  return read_latest_chained(session, storeid, key, &session->readpin, data);
}

/* Estimate the bytes of a chained store's keys in [lo, hi); see sm1.h. */
int sm1::chain_approxsize(sm1::session_t *session, uint64_t storeid,
                          const char *lo, size_t lolen, const char *hi,
                          size_t hilen, uint64_t &disk, uint64_t &mem, bool old,
                          uint64_t *raw) {
  disk = mem = 0;
  if (!session) {
    return xct_check_active(session);
  }
  store_t st = db_store(session->db, storeid);
  if (!st.cf || (st.owner && st.owner != session)) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  if (!st.chained) {
    return set_error(sm1::SM_ERR_INVALID, "store {} is not chained", storeid);
  }
  // The current keys in [lo, hi), with no bound the class's ends; then
  // with old, every old key.
  std::string start = lo ? curr_key(rocksdb::Slice(lo, lolen))
                         : std::string(1, key_class_current);
  std::string limit =
      hi ? curr_key(rocksdb::Slice(hi, hilen)) : std::string(1, key_class_old);
  std::string old_start(1, key_class_old);
  std::string old_limit(1, static_cast<char>(key_class_old + 1));
  rocksdb::Range ranges[2] = {{start, limit}, {old_start, old_limit}};
  int n = old ? 2 : 1;
  rocksdb::SizeApproximationOptions so;
  so.include_memtables = false;
  so.include_files = true;
  uint64_t sizes[2] = {0, 0};
  rocksdb::Status s = st.rdb->GetApproximateSizes(so, st.cf, ranges, n, sizes);
  if (!s.ok()) {
    return set_status_error(s, "approximate store size");
  }
  for (int i = 0; i < n; i++) {
    uint64_t count = 0, bytes = 0;
    disk += sizes[i];
    st.rdb->GetApproximateMemTableStats(st.cf, ranges[i], &count, &bytes);
    mem += bytes;
  }
  if (raw) {
    *raw = files_raw(st.rdb, st.cf, ranges, n, disk);
  }
  return 0;
}

/* Lock a chained key without writing it; see sm1.h. */
int sm1::chain_lock_row(sm1::session_t *session, uint64_t storeid,
                        std::string_view key, sm1::lockmode_t mode,
                        bool as_read, uint16_t kind) {
  return lock_chained(session, storeid, key, mode, false, as_read, kind);
}

/* Lock a chained key if it can be had at once; see sm1.h. */
int sm1::chain_trylock_row(sm1::session_t *session, uint64_t storeid,
                           std::string_view key, sm1::lockmode_t mode,
                           bool as_read, uint16_t kind) {
  return lock_chained(session, storeid, key, mode, true, as_read, kind);
}

/* Read a chained key into pin; see sm1.h. */
int sm1::chain_read(sm1::session_t *session, uint64_t storeid,
                    std::string_view key, sm1::rawpin_t *pin,
                    std::string_view &data) {
  return read_chained(session, storeid, key, pin, data);
}

/* Read many chained keys into their pins in one call; see sm1.h. */
int sm1::chain_read_batch(sm1::session_t *session, uint64_t storeid,
                          const std::string_view *keys, size_t n,
                          sm1::rawpin_t **pins, std::string_view *data, int *rc,
                          sm1::batch_iter_t *iter) {
  return read_chained_batch(session, storeid, keys, n, pins, data, rc, iter);
}

/* Make a batch read's iterator; see sm1.h. */
sm1::batch_iter_t *sm1::batch_iter_new(bool scattered) {
  // Allocated as a handle, so sm1.h shows no RocksDB type.
  sm1::batch_iter_t *iter = new sm1::batch_iter_t;
  iter->scattered = scattered;
  return iter;
}

/* Let go of a batch read's iterator, then free it; see sm1.h. */
void sm1::batch_iter_free(sm1::batch_iter_t *iter) {
  if (!iter) {
    return;
  }
  batch_iter_release(iter);
  delete iter;
}

/* Whether a batch read's iterator holds one; see sm1.h. */
bool sm1::batch_iter_held(const sm1::batch_iter_t *iter) {
  return iter && iter->it;
}

namespace sm1_internal {

/* Let go of a batch iterator's iterator; see session.h. */
void batch_iter_release(sm1::batch_iter_t *iter) {
  if (iter->session) {
    iter->session->batch_iters.erase(iter);
  }
  iter->it.reset();
  iter->session = nullptr;
  iter->cf = nullptr;
}

/* Let go of every batch iterator's iterator; see session.h. */
void batch_iters_release(sm1::session_t *s) {
  while (!s->batch_iters.empty()) {
    batch_iter_release(*s->batch_iters.begin());
  }
}

} // namespace sm1_internal

/* Read a chained key into the session's own pin; see sm1.h. */
int sm1::chain_read(sm1::session_t *session, uint64_t storeid,
                    std::string_view key, std::string_view &data) {
  if (!session) {
    data = std::string_view();
    return xct_check_active(session);
  }
  return read_chained(session, storeid, key, &session->readpin, data);
}

/* One pass of the row reaper over the session's database; see sm1.h. */
int64_t sm1::row_reap_pass(sm1::session_t *session,
                           const std::atomic<bool> *stop) {
  if (nullptr == session) {
    return set_error(sm1::SM_ERR_INVALID, "sm1_row_reap_pass: no session");
  }
  db_t *db = session->db;
  hint_queue_t::batch_t keys = db->reaps.take();
  if (0 == keys.count()) {
    return 0;
  }
  // W once for the batch: a key settled at it stays settled.
  uint64_t w = db_watermark(db);
  // A transaction for the stores' IX, to the pass's end, unless one is
  // active: a drop of a store waits for the pass (sm1::store_work_begin).
  const bool own = !session->active;
  if (own && sm1::begin(session, sm1::xctlevel_t::read_committed, true) != 0) {
    return -1;
  }
  defer {
    if (own) {
      sm1::abort(session);
    }
  };
  // Whether each store met is reaped: IX held on it, and it is live.
  std::unordered_map<uint64_t, bool> held;
  int64_t reaped = 0;
  bool failed = false;
  keys.for_each([&](const hint_queue_t::record_t &rec) {
    if (failed || (nullptr != stop && stop->load())) {
      return;
    }
    auto [it, fresh] = held.try_emplace(rec.storeid, false);
    if (fresh) {
      int r = sm1::store_work_begin(session, rec.storeid);
      failed = r < 0;
      it->second = 0 == r;
    }
    // A store dropped, or being dropped, has nothing to reap.
    if (!it->second) {
      return;
    }
    store_t st = db_store(db, rec.storeid);
    if (!st.chained) {
      return;
    }
    int r = reap_one(db, st, rec.storeid,
                     rocksdb::Slice(rec.key.data(), rec.key.size()), w);
    failed = r < 0;
    reaped += r > 0 ? 1 : 0;
  });
  return failed ? -1 : reaped;
}
