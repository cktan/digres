/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * page.cc -- pages (../BTREEINDEX.md §2, ../BUFMGR.md): keys of
 * class 0x04 in a store, whose values the level above lays out as
 * B+tree pages. They are not versioned: a page is written outside
 * every transaction, in one RocksDB write batch, and read as it is.
 *
 * A read goes through the environment's buffer pool (bufpool.h),
 * whose frames are never dirty: a page's writer pins it exclusive,
 * writes the batch to RocksDB, then copies the page in. A miss holds
 * its frame exclusive through its read, so no write passes it.
 *
 * sm1::keys_drop is here too: it removes versioned keys by a prefix, with
 * the range delete that sm1::page_drop removes pages by.
 */

#include "bufpool.h"
#include "error.h"
#include "session.h"
#include "version.h"

#include "sm0_codec.h"
#include "sm0_defer.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <rocksdb/write_batch.h>

static_assert(sm1::page_size == sm1_internal::bufpool_frame_bytes);
static_assert(sm1::page_key_max == sm1_internal::bufpool_key_max);

using namespace sm1_internal;

namespace {

/* A page's RocksDB key: its class, then the caller's key. */
std::string page_key(std::string_view key) {
  std::string k;
  k.reserve(1 + key.size());
  k.push_back(key_class_page);
  k.append(key);
  return k;
}

/*
 * Check a call on pages of storeid: an active transaction, unless
 * the session works with none, a key the size of one, a live store
 * other than the catalog. 0 with its handle in st, or -1 with the
 * error set.
 */
int enter_pages(sm1::session_t *s, uint64_t storeid, const store_t *&st) {
  if (xct_check_btree_reaper(s) != 0) {
    return -1;
  }
  if (storeid == 0) {
    return set_error(sm1::SM_ERR_INVALID, "store 0 holds no pages");
  }
  int r = catalog_lookup(s, xct_view(s), storeid);
  if (r == 1) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  if (r < 0) {
    return -1;
  }
  st = &session_store(s, storeid);
  if (!st->cf) {
    return set_error(sm1::SM_ERR_CORRUPT, "column family store.{} is missing",
                     storeid);
  }
  return 0;
}

/* Check a page's key: at most sm1::max_keylen less its class byte. */
int check_page_key(std::string_view key) {
  if (key.size() + 1 > sm1::max_keylen) {
    return set_error(sm1::SM_ERR_INVALID, "a page's key is too long");
  }
  return 0;
}

/* What a miss reads: a page of a store. */
struct page_read_t {
  const store_t *st;
  std::string_view key;
};

/*
 * Read a page into a frame, for a miss (bufpool_load_fn). The frame is
 * its copy, so RocksDB's block cache keeps none (../BUFMGR.md §1.11).
 */
int load_page(void *arg, char *buf, size_t &len) {
  const auto *r = static_cast<const page_read_t *>(arg);
  rocksdb::ReadOptions ro;
  ro.fill_cache = false;
  rocksdb::PinnableSlice value;
  rocksdb::Status rs = r->st->rdb->Get(ro, r->st->cf, page_key(r->key), &value);
  if (rs.IsNotFound()) {
    return 1;
  }
  if (!rs.ok()) {
    return set_status_error(rs, "read a page");
  }
  if (value.size() > sm1::page_size) {
    return set_error(sm1::SM_ERR_CORRUPT, "a page of {} bytes", value.size());
  }
  memcpy(buf, value.data(), value.size());
  len = value.size();
  return 0;
}

} // namespace

/* Check a store once, for many pins; see sm1.h. */
int sm1::page_enter(sm1::session_t *session, uint64_t storeid,
                    const sm1::page_store_t *&out) {
  const store_t *st = nullptr;
  if (enter_pages(session, storeid, st) != 0) {
    return -1;
  }
  // A store's handle lasts its transaction (session_store), and only
  // this session's next call could move it.
  out = reinterpret_cast<const sm1::page_store_t *>(st);
  return 0;
}

/* Pin a page of a store by its id; see sm1.h. */
int sm1::pin_page(sm1::session_t *session, uint64_t storeid,
                  std::string_view key, sm1::page_mode_t mode, unsigned flags,
                  sm1::page_t *&out, std::string_view &bytes) {
  bytes = std::string_view();
  const sm1::page_store_t *store = nullptr;
  if (sm1::page_enter(session, storeid, store) != 0) {
    return -1;
  }
  return sm1::pin_page(session, storeid, store, key, mode, flags, out, bytes);
}

/* Pin a page through the buffer pool; see sm1.h. */
int sm1::pin_page(sm1::session_t *session, uint64_t storeid,
                  const sm1::page_store_t *store, std::string_view key,
                  sm1::page_mode_t mode, unsigned flags, sm1::page_t *&out,
                  std::string_view &bytes) {
  bytes = std::string_view();
  const auto *st = reinterpret_cast<const store_t *>(store);
  bool ex = sm1::page_mode_t::ex == mode;
  unsigned pool_flags =
      (0 != (flags & sm1::page_inner) ? bufpool_inner : 0) |
      (0 != (flags & sm1::page_no_read) ? bufpool_no_read : 0);
  page_read_t read{st, key};
  bufpool_t::frame_t *f = nullptr;
  int rc = session->db->bufpool->pin({session->db->dbid, storeid, key}, ex,
                                     pool_flags, load_page, &read, f, bytes);
  if (0 == rc) {
    out = reinterpret_cast<sm1::page_t *>(f);
  }
  return rc;
}

/* Unpin a page pin_page pinned; see sm1.h. */
void sm1::unpin_page(sm1::session_t *session, sm1::page_t *page) {
  if (nullptr != page) {
    session->db->bufpool->unpin(reinterpret_cast<bufpool_t::frame_t *>(page));
  }
}

/* The session's copy of a page, if it is still the page; see sm1.h. */
bool sm1::page_copy(sm1::session_t *session, uint64_t storeid,
                    std::string_view key, std::string_view &bytes) {
  for (const sm1::session_t::page_copy_t &c : session->page_copies) {
    if (storeid != c.storeid || key != c.key) {
      continue;
    }
    // The frame's version is read with no pin: frames last the
    // pool's life, and a change of the page moves it.
    auto *f = reinterpret_cast<bufpool_t::frame_t *>(c.frame);
    if (c.copy->version != session->db->bufpool->version(f)) {
      return false;
    }
    // Used as a pin would use it, so the page read most is not the one
    // the hand takes, and every session's copy with it.
    session->db->bufpool->touch(f);
    bytes = c.copy->bytes;
    return true;
  }
  return false;
}

/* Keep a copy of a page pinned; see sm1.h. */
void sm1::keep_page_copy(sm1::session_t *session, uint64_t storeid,
                         std::string_view key, sm1::page_t *page,
                         std::string_view bytes) {
  auto *f = reinterpret_cast<bufpool_t::frame_t *>(page);
  sm1::session_t::page_copy_t *c = nullptr;
  for (sm1::session_t::page_copy_t &e : session->page_copies) {
    if (storeid == e.storeid && key == e.key) {
      c = &e;
      break;
    }
  }
  if (nullptr == c) {
    if (sm1::page_copies_max == session->page_copies.size()) {
      session->page_copies.clear();
    }
    c = &session->page_copies.emplace_back();
    c->storeid = storeid;
    c->key = key;
  }
  // Under the caller's pin: the frame's version and bytes hold still.
  c->frame = page;
  c->copy = session->db->bufpool->share(f, bytes);
}

/* Whether a page is in the buffer pool; see sm1.h. */
bool sm1::page_cached(sm1::session_t *session, uint64_t storeid,
                      std::string_view key) {
  return session->db->bufpool->cached({session->db->dbid, storeid, key});
}

/* The pages pinned exclusive; see sm1.h. */
size_t sm1::pages_exclusive(sm1::session_t *session) {
  return session->db->bufpool->exclusive();
}

/* Write pages, outside every transaction; see sm1.h. */
int sm1::page_write(sm1::session_t *session, uint64_t storeid,
                    const std::vector<sm1::page_put_t> &puts) {
  const store_t *st = nullptr;
  if (enter_pages(session, storeid, st) != 0) {
    return -1;
  }
  rocksdb::WriteBatch batch;
  for (const sm1::page_put_t &p : puts) {
    if (p.bytes.size() > sm1::page_size) {
      return set_error(sm1::SM_ERR_INVALID, "a page of {} bytes",
                       p.bytes.size());
    }
    if (p.erase) {
      batch.Delete(st->cf, page_key(p.key));
    } else {
      batch.Put(st->cf, page_key(p.key), p.bytes);
    }
  }
  // The temporary instance is never logged; any other write is in
  // RocksDB's WAL, unsynced: a later commit's sync covers it, the WAL
  // being one sequence.
  rocksdb::WriteOptions wo;
  wo.sync = false;
  wo.disableWAL = st->rdb == session->db->tmp;
  // The store is not dropped meanwhile: a write to a dropped CF would
  // stop RocksDB taking any write. A btree reaper holds the store's IX
  // (../LOCKMGR.md §2.3); any other caller, its table's lock.
  rocksdb::Status rs = st->rdb->Write(wo, &batch);
  if (!rs.ok()) {
    return set_status_error(rs, "write pages");
  }
  // RocksDB has them: nothing past here can fail, so a frame is never
  // half changed, and never ahead of RocksDB.
  bufpool_t *pool = session->db->bufpool;
  for (const sm1::page_put_t &p : puts) {
    auto *f = reinterpret_cast<bufpool_t::frame_t *>(p.page);
    if (p.erase) {
      pool->discard(f);
    } else {
      pool->install(f, p.bytes);
    }
  }
  return 0;
}

/* The bytes of the pages under a prefix; see sm1.h. */
int sm1::page_approxsize(sm1::session_t *session, uint64_t storeid,
                         std::string_view prefix, uint64_t &disk,
                         uint64_t &mem) {
  disk = mem = 0;
  const store_t *st = nullptr;
  if (enter_pages(session, storeid, st) != 0 || check_page_key(prefix) != 0) {
    return -1;
  }
  std::string lo = page_key(prefix);
  std::string hi = lo;
  while (!hi.empty() && static_cast<unsigned char>(hi.back()) == 0xFF) {
    hi.pop_back();
  }
  hi.back() = static_cast<char>(static_cast<unsigned char>(hi.back()) + 1);
  rocksdb::Range range(lo, hi);
  for (bool files : {true, false}) {
    rocksdb::SizeApproximationOptions so;
    so.include_files = files;
    so.include_memtables = !files;
    uint64_t n = 0;
    rocksdb::Status rs =
        st->rdb->GetApproximateSizes(so, st->cf, &range, 1, &n);
    if (!rs.ok()) {
      return set_status_error(rs, "approximate pages' size");
    }
    (files ? disk : mem) = n;
  }
  return 0;
}

/*
 * Whether st holds a key in [lo, hi): 1 or 0, or -1 with the error set,
 * whose message says it looked for what.
 */
static int any_key(const store_t &st, const std::string &lo,
                   const std::string &hi, const char *what) {
  rocksdb::ReadOptions ro;
  // The store's prefix extractor is a row key's: a seek by it could miss.
  ro.total_order_seek = true;
  rocksdb::Slice end(hi);
  ro.iterate_upper_bound = &end;
  std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
  it->Seek(lo);
  if (!it->status().ok()) {
    return set_status_error(it->status(), what);
  }
  return it->Valid() ? 1 : 0;
}

/*
 * Delete every key of st that starts with prefix, its class byte
 * included, by one range delete: 1, or 0 with nothing written if there is
 * none, or -1 with the error set, whose message says what was done.
 */
static int drop_range(sm1::session_t *s, const store_t &st,
                      const std::string &prefix, const char *what) {
  // The least key past every key that starts with prefix; no class's byte
  // is 0xFF, so there is one.
  std::string hi = prefix;
  while (!hi.empty() && static_cast<unsigned char>(hi.back()) == 0xFF) {
    hi.pop_back();
  }
  hi.back() = static_cast<char>(static_cast<unsigned char>(hi.back()) + 1);
  std::string lo = prefix;
  // The comparator takes a version key's last 12 bytes for its tail: give
  // each bound one, the least, so that none of the prefix is taken for it.
  if (has_version_tail(prefix[0])) {
    lo.append(version_tail_size, '\0');
    // A bound of the next class alone is before all of that class's keys.
    if (hi.size() > 1) {
      hi.append(version_tail_size, '\0');
    }
  }
  int any = any_key(st, lo, hi, what);
  if (any <= 0) {
    return any;
  }
  if (s->db->test_before_drop_range) {
    s->db->test_before_drop_range();
  }
  rocksdb::WriteBatch batch;
  batch.DeleteRange(st.cf, lo, hi);
  // Unsynced, as sm1::page_write: a later commit's sync covers it.
  rocksdb::WriteOptions wo;
  wo.sync = false;
  wo.disableWAL = st.rdb == s->db->tmp;
  rocksdb::Status rs = st.rdb->Write(wo, &batch);
  if (!rs.ok()) {
    return set_status_error(rs, what);
  }
  return 1;
}

/* Remove every page under a prefix; see sm1.h. */
int sm1::page_drop(sm1::session_t *session, uint64_t storeid,
                   std::string_view prefix) {
  // Outside a transaction, as sm1::on_commit runs, the store as the
  // database has it now: none, if it went with the transaction.
  store_t outside;
  const store_t *st = nullptr;
  bool work = false;
  defer {
    if (work) {
      sm1::store_work_end(session);
    }
  };
  if (session && !session->active) {
    if (storeid == 0) {
      return set_error(sm1::SM_ERR_INVALID, "store 0 holds no pages");
    }
    if (check_page_key(prefix) != 0) {
      return -1;
    }
    // IX on the store from the look to the write: a write to a dropped
    // column family fails every later one (../LOCKMGR.md §2.3).
    int r = sm1::store_work_begin(session, storeid);
    if (r != 0) {
      return r < 0 ? -1 : 0;
    }
    work = true;
    outside = db_store(session->db, storeid);
    st = &outside;
  } else if (enter_pages(session, storeid, st) != 0 ||
             check_page_key(prefix) != 0) {
    return -1;
  }
  // A new tree finds none, most often: then there is no range to delete,
  // and no frame to look for through the whole pool, as a frame holds only
  // a page that RocksDB has.
  int dropped = drop_range(session, *st, page_key(prefix), "drop pages");
  if (dropped <= 0) {
    return dropped;
  }
  // Empty their frames, a read that misses now finding no page: a page
  // key may be made again, under the same prefix, by a later tree.
  session->db->bufpool->purge(session->db->dbid, storeid, prefix);
  return 0;
}

/* Remove every version of the keys under a prefix; see sm1.h. */
int sm1::keys_drop(sm1::session_t *session, uint64_t storeid,
                   std::string_view prefix) {
  if (!session || storeid == 0 || prefix.empty()) {
    return set_error(sm1::SM_ERR_INVALID,
                     "a drop of keys needs a session, a store other than 0 "
                     "and a prefix");
  }
  if (session->active) {
    return set_error(sm1::SM_ERR_INTRANS,
                     "keys cannot be dropped in a transaction");
  }
  // IX on the store from the look to the write, as in sm1::page_drop. The
  // store is gone if it went with the transaction whose commit calls this.
  int r = sm1::store_work_begin(session, storeid);
  if (r != 0) {
    return r < 0 ? -1 : 0;
  }
  // Ends the transaction that holds the IX.
  defer { sm1::store_work_end(session); };
  store_t st = db_store(session->db, storeid);
  std::string lo(1, key_class_versioned);
  lo.append(prefix);
  return drop_range(session, st, lo, "drop keys") < 0 ? -1 : 0;
}
