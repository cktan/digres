/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_gc.cc -- garbage collection: the watermark, the
 * compaction filter, tombstone purge, and dropped stores
 * (../GC.md §1, ../DBMGR.md §17.2 "GC").
 */

#include "doctest.h"
#include "util.h"

#include "db.h"
#include "session.h"
#include "sm0_defer.h"
#include "sm1.h"
#include "sm_sys.h"
#include "version.h"

#include <stdio.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>

#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace sm1_internal;

namespace {

/* One raw version as stored in a store CF. */
struct raw_t {
  std::string key;
  uint64_t xid;
  uint8_t flags;
  uint64_t wts;
};

/* The fixture's store, set when the fixture is created. */
uint64_t g_store = 0;

/* A database "db" with one store, and GC helpers. */
class gc_fixture_t {
public:
  /* Create "db" and the store; the first session opens "db" with opt. */
  explicit gc_fixture_t(const sm1::options_t *opt = nullptr) {
    REQUIRE(sm1::mkdb(m_home.env(), "db", nullptr) == 0);
    m_s = opendb(m_home.env(), "db", opt);
    REQUIRE(m_s);
    REQUIRE(sm1::begin(m_s, sm1::xctlevel_t::repeatable_read) == 0);
    m_storeid = g_store = mkstore(m_s);
    REQUIRE(sm1::commit(m_s) == 0);
  }

  /* The fixture's own session. */
  sm1::session_t *s() const { return m_s; }

  /* A new session on "db". */
  sm1::session_t *open() const {
    sm1::session_t *s = opendb(m_home.env(), "db", nullptr);
    REQUIRE(s);
    return s;
  }

  /* The shared database object. */
  db_t *db() const { return m_s->db; }

  /* The store's storeid. */
  uint64_t storeid() const { return m_storeid; }

  /* Force a full compaction of storeid's CF, through the filter. */
  void compact(uint64_t storeid) {
    rocksdb::CompactRangeOptions opt;
    opt.bottommost_level_compaction =
        rocksdb::BottommostLevelCompaction::kForce;
    REQUIRE(
        db()->rdb
            ->CompactRange(opt, db_store(db(), storeid).cf, nullptr, nullptr)
            .ok());
  }

  /* The number of records in CF:txn. */
  size_t txn_records() {
    std::unique_ptr<rocksdb::Iterator> it(
        db()->rdb->NewIterator(rocksdb::ReadOptions(), db()->cf_txn));
    size_t n = 0;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      n++;
    }
    REQUIRE(it->status().ok());
    return n;
  }

  /* Close the session, reattach, and reopen "db" with opt. */
  void reopen(const sm1::options_t *opt) {
    REQUIRE(sm1::closedb(m_s) == 0);
    m_home.reattach();
    m_s = opendb(m_home.env(), "db", opt);
    REQUIRE(m_s);
  }

  /* Every version stored in storeid's CF, in order. */
  std::vector<raw_t> raw(uint64_t storeid) {
    rocksdb::ReadOptions ro;
    ro.total_order_seek = true;
    std::unique_ptr<rocksdb::Iterator> it(
        db()->rdb->NewIterator(ro, db_store(db(), storeid).cf));
    std::vector<raw_t> out;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      version_t v;
      version_decode_key(it->key(), &v);
      REQUIRE(version_decode_value(it->value(), &v));
      out.push_back({v.userkey.ToString(), v.xid, v.flags, v.wts});
    }
    REQUIRE(it->status().ok());
    return out;
  }

private:
  home_t m_home;
  sm1::session_t *m_s = nullptr;
  uint64_t m_storeid = 0;
};

/* Set key in store 1 to val in one committed transaction. */
void commit_set(sm1::session_t *s, const std::string &key,
                const std::string &val) {
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::update(s, g_store, key, val) == 0);
  REQUIRE(sm1::commit(s) == 0);
}

/* Insert key -> val into store 1 in one committed transaction. */
void commit_put(sm1::session_t *s, const std::string &key,
                const std::string &val) {
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  put(s, g_store, key, val);
  REQUIRE(sm1::commit(s) == 0);
}

/* Delete key from store 1 in one committed transaction. */
void commit_del(sm1::session_t *s, const std::string &key) {
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::erase(s, g_store, key) == 0);
  REQUIRE(sm1::commit(s) == 0);
}

} // namespace

TEST_CASE("a key's versions are stored in commit order, by write timestamp") {
  // Verify each version's wts is taken after its writer's xid, and that
  // versions of one key sort newest commit first, even when a writer's xid
  // predates the commits of the writers before it.
  // 1. Commit "k" = v0 and "j" = x.
  // 2. Session L begins and writes "j", so its xid is early.
  // 3. Commit "k" = v1 and "k" = v2, then commit L.
  // 4. Confirm "k" has three versions whose wts strictly descend.
  // 5. Confirm every unstamped version's wts is above its xid.
  gc_fixture_t f;
  sm1::session_t *w = f.open();
  sm1::session_t *l = f.open();
  commit_put(w, "k", "v0");
  commit_put(w, "j", "x");
  REQUIRE(sm1::begin(l, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::update(l, g_store, "j", "y") == 0);
  commit_set(w, "k", "v1");
  commit_set(w, "k", "v2");
  REQUIRE(sm1::commit(l) == 0);
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(w, g_store, "k") == "v2");
  REQUIRE(sm1::commit(w) == 0);

  std::vector<raw_t> raw = f.raw(g_store);
  std::vector<uint64_t> k_wts;
  for (const raw_t &v : raw) {
    if (v.key == "k") {
      k_wts.push_back(v.wts);
    }
    if ((v.flags & version_stamped) == 0) {
      CHECK(v.wts > v.xid);
    }
  }
  REQUIRE(k_wts.size() == 3);
  CHECK(k_wts[0] > k_wts[1]);
  CHECK(k_wts[1] > k_wts[2]);
  sm1::closedb(w);
}

TEST_CASE("a read committed write past a newer commit survives compaction") {
  // Verify the newer commit is not dropped as superseded (../XCTMGR.md §5,
  // f07).
  // 1. Commit "k" = v0 and "j" = x.
  // 2. L (read committed) begins and writes "j", so its xid is early.
  // 3. Commit "k" = v1 from another session.
  // 4. L's write of "k" fails with SM_ERR_UPDATED; it reads the
  //    latest, writes v2 and commits.
  // 5. Compact; "k" reads v2 and only v2 is left.
  gc_fixture_t f;
  sm1::session_t *w = f.open();
  sm1::session_t *l = f.open();
  commit_put(w, "k", "v0");
  commit_put(w, "j", "x");
  REQUIRE(sm1::begin(l, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::update(l, g_store, "j", "y") == 0);
  commit_set(w, "k", "v1");
  CHECK(sm1::update(l, g_store, "k", "v2") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_UPDATED);
  std::string_view data;
  REQUIRE(sm1::read_latest(l, g_store, "k", data) == 0);
  CHECK(std::string(data) == "v1");
  REQUIRE(sm1::update(l, g_store, "k", "v2") == 0);
  REQUIRE(sm1::commit(l) == 0);

  f.compact(g_store);
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(w, g_store, "k") == "v2");
  REQUIRE(sm1::commit(w) == 0);
  size_t k_versions = 0;
  for (const raw_t &v : f.raw(g_store)) {
    if (v.key == "k") {
      k_versions++;
    }
  }
  CHECK(k_versions == 1);
  sm1::closedb(w);
}

TEST_CASE(
    "read_unseen: a version committed after the snapshot, though erased") {
  // Verify that sm1::read_unseen reads a key that another transaction
  // wrote after the reader's snapshot and a later one erased, and that
  // GC keeps the version while the reader runs: a chunk of a value out
  // of line is read so (../TOAST.md §2.9).
  // For a reader R at each level:
  // 1. Commit "old". R begins and reads it. For it and for a key never
  //    written, read_unseen finds none.
  // 2. W inserts "k": none while W runs, its value once W commits.
  // 3. X erases "k", and commits. Compact. R still finds the value, and
  //    sm1::read finds none.
  // 4. R inserts "own": a version of its own is not found.
  // 5. R's next transaction, whose snapshot is past the erase, finds
  //    none of "k".
  gc_fixture_t f;
  sm1::session_t *w = f.open(), *r = f.open();
  auto unseen = [&](const char *key) {
    std::string v;
    int rc = sm1::read_unseen(r, g_store, key, v);
    REQUIRE_MESSAGE(rc >= 0, sm1::errmsg());
    return rc == 0 ? v : std::string("<none>");
  };
  commit_put(w, "old", "v0");
  for (sm1::xctlevel_t level :
       {sm1::xctlevel_t::read_committed, sm1::xctlevel_t::repeatable_read}) {
    CAPTURE(static_cast<int>(level));
    REQUIRE(sm1::begin(r, level) == 0);
    REQUIRE(sm1::stmt_begin(r) == 0);
    CHECK(get(r, g_store, "old") == "v0");
    CHECK(unseen("old") == "<none>");
    CHECK(unseen("never") == "<none>");

    REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::insert(w, g_store, "k", "v1") == 0);
    CHECK(unseen("k") == "<none>");
    REQUIRE(sm1::commit(w) == 0);
    CHECK(unseen("k") == "v1");

    REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::erase(w, g_store, "k") == 0);
    REQUIRE(sm1::commit(w) == 0);
    f.compact(g_store);
    CHECK(unseen("k") == "v1");
    std::string_view seen;
    CHECK(sm1::read(r, g_store, "k", seen) == 1);

    REQUIRE(sm1::insert(r, g_store, "own", "v") == 0);
    CHECK(unseen("own") == "<none>");
    REQUIRE(sm1::abort(r) == 0);

    REQUIRE(sm1::begin(r, level) == 0);
    CHECK(unseen("k") == "<none>");
    REQUIRE(sm1::commit(r) == 0);
  }
  sm1::closedb(r);
  sm1::closedb(w);
}

TEST_CASE("view_snapshot: GC keeps what its snapshot sees") {
  // Verify that a compaction takes away no version that sm1::view_snapshot
  // sees, though only the transaction's own, older, snapshot is registered
  // (../XCTMGR.md §5.5).
  // For a reader R at each level:
  // 1. R begins and reads "j". Another commits "k" = v1 and "m" = w1.
  // 2. R turns the snapshot on. Another commits "k" = v2 and erases "m".
  //    Compact.
  // 3. R still reads v1 and w1.
  gc_fixture_t f;
  sm1::session_t *w = f.open(), *r = f.open();
  commit_put(w, "j", "x");
  commit_put(w, "k", "v0");
  for (sm1::xctlevel_t level :
       {sm1::xctlevel_t::read_committed, sm1::xctlevel_t::repeatable_read}) {
    CAPTURE(static_cast<int>(level));
    REQUIRE(sm1::begin(r, level) == 0);
    REQUIRE(sm1::stmt_begin(r) == 0);
    CHECK(get(r, g_store, "j") == "x");
    commit_set(w, "k", "v1");
    commit_put(w, "m", "w1");
    REQUIRE(sm1::view_snapshot(r, true) == 0);
    commit_set(w, "k", "v2");
    REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::erase(w, g_store, "m") == 0);
    REQUIRE(sm1::commit(w) == 0);
    f.compact(g_store);
    CHECK(get(r, g_store, "k") == "v1");
    CHECK(get(r, g_store, "m") == "w1");
    REQUIRE(sm1::commit(r) == 0);
  }
  sm1::closedb(r);
  sm1::closedb(w);
}

TEST_CASE("a long-running reader keeps the versions it can see") {
  // Verify the watermark protects a live snapshot, then lets go.
  // 1. Commit "k" = v0; reader R begins and reads v0.
  // 2. Commit five more values of "k"; compact.
  // 3. R still reads v0, and all six versions are stored; the
  //    one R sees (v0) is stamped, the newer five are not.
  // 4. R ends; compact again: only v5 remains, stamped.
  gc_fixture_t f;
  sm1::session_t *w = f.open();
  sm1::session_t *r = f.open();
  commit_put(w, "k", "v0");
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(r, g_store, "k") == "v0");
  for (int i = 1; i <= 5; i++) {
    commit_set(w, "k", "v" + std::to_string(i));
  }

  f.compact(g_store);
  CHECK(get(r, g_store, "k") == "v0");
  std::vector<raw_t> raw = f.raw(g_store);
  REQUIRE(raw.size() == 6);
  for (size_t i = 0; i < 5; i++) {
    CHECK((raw[i].flags & version_stamped) == 0);
  }
  CHECK((raw[5].flags & version_stamped) != 0);
  REQUIRE(sm1::commit(r) == 0);

  f.compact(g_store);
  raw = f.raw(g_store);
  REQUIRE(raw.size() == 1);
  CHECK((raw[0].flags & version_stamped) != 0);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(r, g_store, "k") == "v5");
  REQUIRE(sm1::commit(r) == 0);
  sm1::closedb(w);
  sm1::closedb(r);
}

TEST_CASE("a running transaction's versions survive compaction unstamped") {
  // Verify the in-flight rule comes before every other (../GC.md §1).
  // 1. T inserts "k" and stays open; compact.
  // 2. T's version is stored and unstamped; another session
  //    does not see it; T still reads it.
  // 3. T aborts; compact again: the version is gone.
  gc_fixture_t f;
  sm1::session_t *t = f.open();
  sm1::session_t *u = f.open();
  REQUIRE(sm1::begin(t, sm1::xctlevel_t::repeatable_read) == 0);
  put(t, g_store, "k", "v");
  f.compact(g_store);

  std::vector<raw_t> raw = f.raw(g_store);
  REQUIRE(raw.size() == 1);
  CHECK((raw[0].flags & version_stamped) == 0);
  REQUIRE(sm1::begin(u, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(u, g_store, "k") == "<none>");
  REQUIRE(sm1::commit(u) == 0);
  CHECK(get(t, g_store, "k") == "v");

  REQUIRE(sm1::abort(t) == 0);
  f.compact(g_store);
  CHECK(f.raw(g_store).empty());
  sm1::closedb(t);
  sm1::closedb(u);
}

TEST_CASE("tombstones are purged per key, sparing neighbors and re-inserts") {
  // Verify the purge deletes only the purged key's old versions.
  // 1. Commit keys k00..k19, each updated once (two versions).
  // 2. Delete every even key and commit; compact, which stamps
  //    and queues the tombstones.
  // 3. Before GC runs, re-insert k04 and commit.
  // 4. Run GC and compact again.
  // 5. Every odd key and the new k04 remain; the other even
  //    keys are gone from reads and from storage entirely.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  char key[8];
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 20; i++) {
    snprintf(key, sizeof(key), "k%02d", i);
    put(s, g_store, key, "a");
  }
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 20; i++) {
    snprintf(key, sizeof(key), "k%02d", i);
    REQUIRE(sm1::update(s, g_store, std::string_view(key, 3), "b") == 0);
  }
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 20; i += 2) {
    snprintf(key, sizeof(key), "k%02d", i);
    REQUIRE(sm1::erase(s, g_store, std::string_view(key, 3)) == 0);
  }
  REQUIRE(sm1::commit(s) == 0);

  f.compact(g_store);
  commit_put(s, "k04", "c");
  gc_run_once(f.db());
  f.compact(g_store);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 20; i++) {
    CAPTURE(i);
    snprintf(key, sizeof(key), "k%02d", i);
    std::string want = i == 4 ? "c" : i % 2 ? "b" : "<none>";
    CHECK(get(s, g_store, key) == want);
  }
  REQUIRE(sm1::commit(s) == 0);

  std::vector<raw_t> raw = f.raw(g_store);
  CHECK(raw.size() == 11); // ten odd keys and the new k04
  for (const raw_t &v : raw) {
    CHECK((v.flags & version_tombstone) == 0);
  }
  sm1::closedb(s);
}

namespace {

/*
 * Commit n keys, delete them all, and compact: the compaction
 * queues n tombstones for the purge.
 */
void queue_purges(gc_fixture_t &f, int n) {
  sm1::session_t *s = f.s();
  char key[16];
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < n; i++) {
    snprintf(key, sizeof(key), "k%06d", i);
    put(s, g_store, key, "v");
  }
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < n; i++) {
    snprintf(key, sizeof(key), "k%06d", i);
    REQUIRE(sm1::erase(s, g_store, key) == 0);
  }
  REQUIRE(sm1::commit(s) == 0);
  f.compact(g_store);
}

/* The number of level-0 SST files in the store's CF. */
uint64_t l0_files(gc_fixture_t &f) {
  std::string v;
  REQUIRE(f.db()->rdb->GetProperty(db_store(f.db(), g_store).cf,
                                   "rocksdb.num-files-at-level0", &v));
  return std::stoull(v);
}

} // namespace

TEST_CASE("the purge erases by SingleDelete, and forces no flush") {
  // Verify the purge writes no range tombstone (../PURGE_PLAN.md §3).
  // 1. Queue more purges than store_max_range_deletions and run GC.
  // 2. Level 0 stays empty: no range tombstone forced a flush.
  // 3. The keys read as gone, and after a full compaction no version
  //    of them is left: each SingleDelete met its Put.
  gc_fixture_t f;
  queue_purges(f, store_max_range_deletions + 10);
  gc_run_once(f.db());
  CHECK(l0_files(f) == 0);

  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(f.s(), g_store, "k000000") == "<none>");
  REQUIRE(sm1::commit(f.s()) == 0);
  f.compact(g_store);
  CHECK(f.raw(g_store).empty());
}

TEST_CASE("a compaction queues a tombstone for the purge once") {
  // Verify the purge queue holds a key once (../PURGE_PLAN.md §2.4).
  // 1. Hold gc_run_mu, which a GC run takes first, so the database's
  //    own GC thread takes nothing from the queue meanwhile.
  // 2. Queue n purges by a compaction, then compact again: the second
  //    compaction meets the same tombstones.
  // 3. The queue holds n, not 2n.
  // 4. Let GC run: the keys are gone after a compaction.
  gc_fixture_t f;
  {
    std::lock_guard<std::mutex> run(f.db()->gc_run_mu);
    queue_purges(f, 50);
    f.compact(g_store);
    std::lock_guard<std::mutex> guard(f.db()->gc_mu);
    CHECK(f.db()->purges.size() == 50);
  }
  gc_run_once(f.db());
  f.compact(g_store);
  CHECK(f.raw(g_store).empty());
}

namespace {

/* The version keys of the store's CF, in order. */
std::vector<std::string> version_keys(gc_fixture_t &f) {
  rocksdb::ReadOptions ro;
  ro.total_order_seek = true;
  std::unique_ptr<rocksdb::Iterator> it(
      f.db()->rdb->NewIterator(ro, db_store(f.db(), g_store).cf));
  std::vector<std::string> out;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    out.push_back(it->key().ToString());
  }
  REQUIRE(it->status().ok());
  return out;
}

/* Flush the store's memtable to a level-0 file. */
void flush(gc_fixture_t &f) {
  REQUIRE(
      f.db()
          ->rdb->Flush(rocksdb::FlushOptions(), db_store(f.db(), g_store).cf)
          .ok());
}

} // namespace

TEST_CASE("a version erased by the purge and by the filter compacts cleanly") {
  // Verify a SingleDelete over the filter's SingleDelete is no breach
  // of RocksDB's contract (../PURGE_PLAN.md §2.3), as a SingleDelete
  // over a Delete would be: the filter erases a version key by kPurge.
  // 1. Commit a and z, and compact to the bottom level: a file there
  //    spans k's keys, so a tombstone above it is kept, not dropped.
  //    Automatic compactions are off: the test alone compacts.
  // 2. Commit k twice, and flush: file F1 holds both versions.
  // 3. SingleDelete the older version, as a purge that read it would,
  //    and flush: file F2 holds the SingleDelete.
  // 4. Compact F1 alone into level 1: the filter erases the older
  //    version, a SingleDelete of its own, which stays.
  // 5. Compact F2 with that level-1 file, so the two SingleDeletes meet
  //    in one compaction: it succeeds. A Delete under the SingleDelete,
  //    as kRemove would leave, fails it with RocksDB's Corruption.
  // 6. A full compaction leaves k's newer version.
  gc_fixture_t f;
  REQUIRE(f.db()
              ->rdb
              ->SetOptions(db_store(f.db(), g_store).cf,
                           {{"disable_auto_compactions", "true"}})
              .ok());
  commit_put(f.s(), "a", "a");
  commit_put(f.s(), "z", "z");
  f.compact(g_store);
  commit_put(f.s(), "k", "a");
  commit_set(f.s(), "k", "b");
  flush(f);
  std::vector<std::string> keys = version_keys(f);
  REQUIRE(keys.size() == 4);
  // a's, k's two newest first, and z's.
  keys = {keys[1], keys[2]};
  rocksdb::ColumnFamilyHandle *cf = db_store(f.db(), g_store).cf;
  REQUIRE(f.db()->rdb->SingleDelete(rocksdb::WriteOptions(), cf, keys[1]).ok());
  flush(f);

  rocksdb::ColumnFamilyMetaData meta;
  f.db()->rdb->GetColumnFamilyMetaData(cf, &meta);
  REQUIRE(meta.levels[0].files.size() == 2);
  // Level 0 lists the newest file first: F1 is the last.
  std::vector<std::string> f1 = {meta.levels[0].files.back().name};
  std::string f2 = meta.levels[0].files.front().name;
  REQUIRE_MESSAGE(
      f.db()->rdb->CompactFiles(rocksdb::CompactionOptions(), cf, f1, 1).ok(),
      "the filter's compaction of F1");
  f.db()->rdb->GetColumnFamilyMetaData(cf, &meta);
  REQUIRE(meta.levels[1].files.size() == 1);
  std::vector<std::string> both = {f2, meta.levels[1].files.front().name};
  rocksdb::Status met =
      f.db()->rdb->CompactFiles(rocksdb::CompactionOptions(), cf, both, 1);
  CHECK_MESSAGE(met.ok(), met.ToString());
  f.compact(g_store);
  std::vector<raw_t> raw = f.raw(g_store);
  REQUIRE(raw.size() == 3);
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(f.s(), g_store, "k") == "b");
  REQUIRE(sm1::commit(f.s()) == 0);
}

TEST_CASE("a savepoint's rolled-back version compacts away cleanly") {
  // Verify a rollback erases its version by a SingleDelete that a
  // compaction pairs with its Put (../PURGE_PLAN.md §3).
  // 1. Put k, take a savepoint, update k, roll back to it, commit.
  // 2. A full compaction succeeds, and k's one version is "a".
  gc_fixture_t f;
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  put(f.s(), g_store, "k", "a");
  REQUIRE(sm1::savepoint(f.s()) == 1);
  REQUIRE(sm1::update(f.s(), g_store, "k", "b") == 0);
  REQUIRE(sm1::rollback(f.s(), 1) == 0);
  REQUIRE(sm1::commit(f.s()) == 0);
  f.compact(g_store);
  CHECK(f.raw(g_store).size() == 1);
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(f.s(), g_store, "k") == "a");
  REQUIRE(sm1::commit(f.s()) == 0);
}

TEST_CASE("an idle read-committed transaction holds back the tombstone purge") {
  // Verify RC counts in the watermark at its begin snapshot (../GC.md §1,
  // ../DBMGR.md §17.2).
  // 1. T begins at read committed and stays idle.
  // 2. U deletes "k" and commits.
  // 3. Compact and run GC: the tombstone must survive.
  // 4. The tombstone is still stored, and T's insert of "k",
  //    judged against the newest committed version, goes ahead.
  gc_fixture_t f;
  sm1::session_t *t = f.open();
  sm1::session_t *u = f.open();
  commit_put(u, "k", "v");
  REQUIRE(sm1::begin(t, sm1::xctlevel_t::read_committed) == 0);
  commit_del(u, "k");

  f.compact(g_store);
  gc_run_once(f.db());
  f.compact(g_store);
  bool tombstone = false;
  for (const raw_t &v : f.raw(g_store)) {
    tombstone |= v.key == "k" && (v.flags & version_tombstone) != 0;
  }
  CHECK(tombstone);
  CHECK(sm1::insert(t, g_store, "k", "t") == 0);
  REQUIRE(sm1::commit(t) == 0);
  sm1::closedb(t);
  sm1::closedb(u);
}

TEST_CASE("a dropped store's column family goes once no snapshot sees it") {
  // Verify dropped-store removal waits for the watermark.
  // 1. Reader R begins and reads store 1.
  // 2. S drops store 1 and commits; run GC: the CF stays, and R
  //    still reads store 1.
  // 3. R ends; run GC: the CF is gone.
  // 4. A drop undone by rollback to a savepoint is never
  //    queued: the second store survives GC.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  sm1::session_t *r = f.open();
  commit_put(s, "k", "v");
  uint64_t storeid = g_store;
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(r, g_store, "k") == "v");

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmstore(s, g_store) == 0);
  REQUIRE(sm1::commit(s) == 0);
  gc_run_once(f.db());
  CHECK(db_store(f.db(), storeid).cf != nullptr);
  CHECK(get(r, g_store, "k") == "v");
  REQUIRE(sm1::commit(r) == 0);
  gc_run_once(f.db());
  CHECK(db_store(f.db(), storeid).cf == nullptr);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t ustoreid = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::savepoint(s) == 1);
  REQUIRE(sm1::rmstore(s, ustoreid) == 0);
  REQUIRE(sm1::rollback(s, 1) == 0);
  REQUIRE(sm1::commit(s) == 0);
  gc_run_once(f.db());
  CHECK(db_store(f.db(), ustoreid).cf != nullptr);
  sm1::closedb(s);
  sm1::closedb(r);
}

namespace {

/* Restart db's worker with a tick of an hour: only a kick runs it. */
void idle_worker(db_t *db) {
  // Stop the worker, so the new tick applies to its first sleep.
  gc_stop(db);
  db->gc_stopping = false;
  db->gc_tick = std::chrono::hours(1);
  // Start it again.
  gc_start(db);
}

/* Whether storeid's CF goes within five seconds. */
bool goes_soon(db_t *db, uint64_t storeid) {
  for (int i = 0; i < 1000; i++) {
    if (!db_store(db, storeid).cf) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

} // namespace

TEST_CASE("a GC run drops a store before its other work") {
  // Verify a run's drops come first (../GC.md §7).
  // 1. Stop the worker, so that only the test runs GC.
  // 2. Make store U and commit; queue a purge of a key in U.
  // 3. Drop U and commit.
  // 4. Run GC: at the hook after the drops, U's CF is gone, and the
  //    purge of U is passed over.
  gc_fixture_t f;
  gc_stop(f.db());
  sm1::session_t *s = f.open();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t ustoreid = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  f.db()->purges.push(ustoreid, 0, "k");

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmstore(s, ustoreid) == 0);
  REQUIRE(sm1::commit(s) == 0);
  bool gone_first = false;
  f.db()->test_gc_after_drops = [&] {
    gone_first = !db_store(f.db(), ustoreid).cf;
  };
  gc_run_once(f.db());
  f.db()->test_gc_after_drops = nullptr;
  CHECK(gone_first);
  sm1::closedb(s);
}

TEST_CASE("the worker drops a store once the last snapshot that sees it ends") {
  // Verify the end of the oldest snapshot kicks the worker
  // (../GC.md §7).
  // 1. Restart the worker with an hour's tick.
  // 2. Make store U and commit. Reader R begins and reads store 1.
  // 3. S drops U and commits: R holds the CF.
  // 4. R commits: U's CF goes at once, with no tick.
  gc_fixture_t f;
  idle_worker(f.db());
  sm1::session_t *s = f.open();
  sm1::session_t *r = f.open();
  commit_put(s, "k", "v");
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t ustoreid = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(r, g_store, "k") == "v");

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmstore(s, ustoreid) == 0);
  REQUIRE(sm1::commit(s) == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(db_store(f.db(), ustoreid).cf != nullptr);

  REQUIRE(sm1::commit(r) == 0);
  CHECK(goes_soon(f.db(), ustoreid));
  sm1::closedb(s);
  sm1::closedb(r);
}

TEST_CASE("a drop committed during a GC run goes in a run right after") {
  // Verify a kick during a run is not lost (../GC.md §7).
  // 1. Restart the worker with an hour's tick.
  // 2. Make store U and commit.
  // 3. At the hook after a run's drops, S drops U and commits: the
  //    run has taken its drops already.
  // 4. Kick the worker: U's CF goes in the run after, with no tick.
  gc_fixture_t f;
  idle_worker(f.db());
  sm1::session_t *s = f.open();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t ustoreid = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);

  bool fired = false;
  bool dropped = false;
  f.db()->test_gc_after_drops = [&] {
    if (fired) {
      return;
    }
    fired = true;
    dropped = sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0 &&
              sm1::rmstore(s, ustoreid) == 0 && sm1::commit(s) == 0;
  };
  gc_kick(f.db());
  CHECK(goes_soon(f.db(), ustoreid));
  // Stop the worker before the hook goes.
  gc_stop(f.db());
  f.db()->test_gc_after_drops = nullptr;
  CHECK(dropped);
  sm1::closedb(s);
}

namespace {

/* The paths of storeid's sorted files. */
std::vector<std::string> sst_files(db_t *db, uint64_t storeid) {
  std::string name = db_store(db, storeid).cf->GetName();
  std::vector<rocksdb::LiveFileMetaData> live;
  db->rdb->GetLiveFilesMetaData(&live);
  std::vector<std::string> out;
  for (const rocksdb::LiveFileMetaData &m : live) {
    if (m.column_family_name == name) {
      out.push_back(m.db_path + m.name);
    }
  }
  return out;
}

/* Whether any of paths is still on disk. */
bool any_exists(const std::vector<std::string> &paths) {
  for (const std::string &p : paths) {
    if (std::filesystem::exists(p)) {
      return true;
    }
  }
  return false;
}

/* Make a store of 100 rows, committed and flushed into sorted files. */
uint64_t flushed_store(gc_fixture_t &f, sm1::session_t *s) {
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t storeid = mkstore(s);
  for (int i = 0; i < 100; i++) {
    put(s, storeid, "k" + std::to_string(i), std::string(100, 'v'));
  }
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(
      f.db()
          ->rdb->Flush(rocksdb::FlushOptions(), db_store(f.db(), storeid).cf)
          .ok());
  REQUIRE_FALSE(sst_files(f.db(), storeid).empty());
  return storeid;
}

/* Drop storeid under the caller's lock, in a transaction of s's. */
void drop_locked(sm1::session_t *s, uint64_t storeid) {
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmstore(s, storeid, true) == 0);
  REQUIRE(sm1::commit(s) == 0);
}

} // namespace

TEST_CASE("a drop under the caller's lock deletes its files before "
          "finish_drops returns") {
  // Verify finish_drops waits for the last copy of the handle
  // (../GC.md §6).
  // 1. Make store U with rows in sorted files.
  // 2. A thread holds a copy of U's handle for 200 ms, then lets it go.
  // 3. Drop U with locked and commit; finish_drops returns after the
  //    copy is let go, and U's files are gone.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  uint64_t ustoreid = flushed_store(f, s);
  std::vector<std::string> files = sst_files(f.db(), ustoreid);

  store_t copy = db_store(f.db(), ustoreid);
  std::atomic<bool> let_go{false};
  std::thread holder([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    let_go = true;
    copy = store_t{};
  });

  drop_locked(s, ustoreid);
  CHECK(sm1::finish_drops(s) == 0);
  CHECK(let_go);
  CHECK_FALSE(any_exists(files));
  CHECK(db_store(f.db(), ustoreid).cf == nullptr);
  holder.join();
  sm1::closedb(s);
}

TEST_CASE("a store's drop holds up no other store") {
  // Verify that while RocksDB drops a column family, sessions look up
  // and make other stores (ISSUE.md 2.36).
  // 1. Make store U. Stall the next column family's drop.
  // 2. Drop U, and wait until its drop is in RocksDB's hands.
  // 3. On a thread, a new session reads store 1, makes a store, writes
  //    it, and finds no store U. All of it ends, U's drop stalled.
  // 4. Let the drop go: U's files are gone.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  commit_put(s, "k", "v");
  const uint64_t u = flushed_store(f, s);
  const std::vector<std::string> files = sst_files(f.db(), u);
  // 1.
  std::promise<void> begun, go;
  std::shared_future<void> gone = go.get_future().share();
  std::atomic<int> drops{0};
  f.db()->test_before_cf_drop = [&, gone] {
    if (0 == drops.fetch_add(1)) {
      begun.set_value();
      gone.wait();
    }
    return rocksdb::Status::OK();
  };
  // 2. finish_drops drops it, or the GC worker, if it is first.
  drop_locked(s, u);
  std::future<int> dropped =
      std::async(std::launch::async, [&] { return sm1::finish_drops(s); });
  begun.get_future().wait();
  // 3.
  std::future<bool> others = std::async(std::launch::async, [&] {
    sm1::session_t *o = f.open();
    bool ok = sm1::begin(o, sm1::xctlevel_t::read_committed) == 0;
    std::string_view data;
    ok = ok && sm1::read(o, g_store, "k", data) == 0 && data == "v";
    uint64_t made = 0;
    ok =
        ok && sm1::mkstore(o, made) == 0 && sm1::insert(o, made, "a", "1") == 0;
    ok = ok && sm1::commit(o) == 0 && !db_store(f.db(), u).cf;
    return sm1::closedb(o) == 0 && ok;
  });
  CHECK(std::future_status::ready == others.wait_for(std::chrono::seconds(5)));
  CHECK(any_exists(files));
  // 4.
  go.set_value();
  CHECK(others.get());
  CHECK(dropped.get() == 0);
  CHECK_FALSE(any_exists(files));
  f.db()->test_before_cf_drop = nullptr;
  sm1::closedb(s);
}

TEST_CASE("finish_drops waits for a drop the GC has begun") {
  // Verify finish_drops returns only once the files are gone, though the
  // GC took the store out of the map first, and is not done with it
  // (../GC.md §6).
  // 1. Make store U, stall the next column family's drop, and drop U.
  // 2. A GC run begins U's drop, and stalls.
  // 3. S calls finish_drops, which waits.
  // 4. Let the GC go: finish_drops returns, and U's files are gone.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  const uint64_t u = flushed_store(f, s);
  const std::vector<std::string> files = sst_files(f.db(), u);
  // 1.
  std::promise<void> begun, go;
  std::shared_future<void> gone = go.get_future().share();
  std::atomic<int> drops{0};
  f.db()->test_before_cf_drop = [&, gone] {
    if (0 == drops.fetch_add(1)) {
      begun.set_value();
      gone.wait();
    }
    return rocksdb::Status::OK();
  };
  drop_locked(s, u);
  // 2. This run, or the worker's, if it is first.
  std::future<void> gc =
      std::async(std::launch::async, [&] { gc_run_once(f.db()); });
  begun.get_future().wait();
  // 3.
  std::future<int> done =
      std::async(std::launch::async, [&] { return sm1::finish_drops(s); });
  CHECK(std::future_status::timeout ==
        done.wait_for(std::chrono::milliseconds(300)));
  CHECK(any_exists(files));
  // 4.
  go.set_value();
  CHECK(done.get() == 0);
  CHECK_FALSE(any_exists(files));
  gc.get();
  CHECK(drops.load() == 1);
  f.db()->test_before_cf_drop = nullptr;
  sm1::closedb(s);
}

TEST_CASE("a drop that fails takes the store out of the map") {
  // Verify a column family RocksDB does not drop is reported, and is no
  // store of the database's any more; the next open drops it.
  // 1. Make store U. Fail its drop: db_drop_store_cf() says so.
  // 2. U is not found, and another store is read and written.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  const uint64_t u = flushed_store(f, s);
  // 1.
  f.db()->test_before_cf_drop = [] {
    return rocksdb::Status::IOError("injected");
  };
  CHECK(db_drop_store_cf(f.db(), u) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_IO);
  f.db()->test_before_cf_drop = nullptr;
  // 2.
  CHECK(nullptr == db_store(f.db(), u).cf);
  commit_put(s, "k", "v");
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(get(s, g_store, "k") == "v");
  REQUIRE(sm1::commit(s) == 0);
  sm1::closedb(s);
}

TEST_CASE("an idle session and an old snapshot keep no dropped store's "
          "files") {
  // Verify that only a lock keeps out a drop under one (../GC.md §6).
  // 1. Make store U with rows in sorted files. Session I reads U and
  //    commits: its cache keeps U's handle.
  // 2. Reader R begins and reads store 1: its snapshot is older than
  //    the drop.
  // 3. S drops U with locked and commits; finish_drops returns within
  //    5 s, and U's files are gone.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  sm1::session_t *i = f.open();
  sm1::session_t *r = f.open();
  commit_put(s, "k", "v");
  uint64_t ustoreid = flushed_store(f, s);
  std::vector<std::string> files = sst_files(f.db(), ustoreid);
  REQUIRE(sm1::begin(i, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(i, ustoreid, "k0") == std::string(100, 'v'));
  REQUIRE(sm1::commit(i) == 0);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(r, g_store, "k") == "v");

  drop_locked(s, ustoreid);
  std::future<int> done =
      std::async(std::launch::async, [&] { return sm1::finish_drops(s); });
  bool returned =
      done.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  CHECK(returned);
  if (!returned) {
    // Let it go, so the test ends.
    sm1::closedb(i);
    i = nullptr;
  }
  CHECK(done.get() == 0);
  CHECK_FALSE(any_exists(files));
  REQUIRE(sm1::commit(r) == 0);
  if (i) {
    sm1::closedb(i);
  }
  sm1::closedb(r);
  sm1::closedb(s);
}

TEST_CASE("a rollback to a savepoint keeps no dropped store's files") {
  // Verify that a session which gave back its locks of a store by a
  // rollback to a savepoint holds up no drop of it (../GC.md §6).
  // 1. Make store U with rows in sorted files. Session I reads store 1,
  //    sets a savepoint, reads U, rolls back to it, and stays in its
  //    transaction.
  // 2. S drops U with locked and commits; finish_drops returns within
  //    5 s, and U's files are gone.
  // 3. I's transaction goes on: it reads store 1 as before, and commits.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  sm1::session_t *i = f.open();
  // 1. Session I reads U inside a savepoint, and rolls back to it.
  commit_put(s, "k", "v");
  uint64_t ustoreid = flushed_store(f, s);
  std::vector<std::string> files = sst_files(f.db(), ustoreid);
  REQUIRE(sm1::begin(i, sm1::xctlevel_t::read_committed) == 0);
  CHECK(get(i, g_store, "k") == "v");
  REQUIRE(sm1::savepoint(i) == 1);
  CHECK(get(i, ustoreid, "k0") == std::string(100, 'v'));
  REQUIRE(sm1::rollback(i, 1) == 0);

  // 2. The drop goes at once.
  drop_locked(s, ustoreid);
  std::future<int> done =
      std::async(std::launch::async, [&] { return sm1::finish_drops(s); });
  bool returned =
      done.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  CHECK(returned);
  CHECK_FALSE(any_exists(files));
  if (!returned) {
    // Let it go, so the test ends.
    sm1::closedb(i);
    i = nullptr;
  }
  CHECK(done.get() == 0);

  // 3. I's transaction goes on.
  if (i) {
    CHECK(get(i, g_store, "k") == "v");
    REQUIRE(sm1::commit(i) == 0);
    sm1::closedb(i);
  }
  sm1::closedb(s);
}

TEST_CASE("a drop leaves its files to a copy of the handle that stays") {
  // Verify that finish_drops does not wait for ever (../GC.md §6): an
  // interrupt ends its wait, and so does its limit. The drop stands, and
  // the files go with the last copy.
  // 1. Make store U with rows in sorted files, and keep a copy of its
  //    handle. Drop U with locked, and commit.
  // 2. A thread calls finish_drops, and waits. An interrupt ends the
  //    call, which returns 0. U is gone, and its files are there.
  // 3. The copy goes, and U's files with it.
  // 4. The same with no interrupt, and a limit of 100 ms.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  for (bool interrupt : {true, false}) {
    CAPTURE(interrupt);
    // 1. Make store U, keep a copy of its handle, and drop it.
    uint64_t ustoreid = flushed_store(f, s);
    std::vector<std::string> files = sst_files(f.db(), ustoreid);
    store_t copy = db_store(f.db(), ustoreid);
    drop_locked(s, ustoreid);
    f.db()->drop_wait_us = interrupt ? 60'000'000 : 100'000;

    // 2. and 4. The wait ends, and the drop stands.
    std::promise<sm_thread_ref_t> self;
    std::future<int> done = std::async(std::launch::async, [&] {
      self.set_value(sm_thread_self());
      return sm1::finish_drops(s);
    });
    sm_thread_ref_t waiter = self.get_future().get();
    if (interrupt) {
      CHECK(done.wait_for(std::chrono::milliseconds(300)) ==
            std::future_status::timeout);
      sm_interrupt(waiter, 1);
    }
    CHECK(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(any_exists(files));

    // 3. The last copy's end deletes the files.
    copy = store_t{};
    CHECK(done.get() == 0);
    CHECK_FALSE(any_exists(files));
    CHECK(db_store(f.db(), ustoreid).cf == nullptr);
  }
  sm1::closedb(s);
}

TEST_CASE("a drop under the caller's lock waits for the GC's work on the "
          "store") {
  // Verify finish_drops drops a store only under X, so a GC run's write
  // to it never meets a dropped column family. After the commit the
  // store is still registered until finish_drops drops it; a GC repair or
  // purge that took IX in that gap wrote to a dropped column family, and
  // RocksDB failed the whole write group, a commit record's with it.
  // 1. Make store U; drop it with locked, and commit.
  // 2. The GC takes IX on U, as a run does before it writes to a store.
  // 3. finish_drops waits while the GC holds IX: U's CF is still there.
  // 4. The GC's run ends and lets go; finish_drops then drops U.
  // 5. A GC try on U now finds it gone.
  gc_fixture_t f;
  sm1::session_t *s = f.open();

  // 1. Make store U; drop it with locked, and commit. The test is the GC's
  //    run from here: it holds the run's mutex, so the GC worker, whose
  //    locker it borrows, neither drops U from its queue first nor lets
  //    go of the IX below.
  uint64_t ustoreid = flushed_store(f, s);
  std::unique_lock<std::mutex> run(f.db()->gc_run_mu);
  drop_locked(s, ustoreid);

  // 2. The GC takes IX on U, as a run does before it writes to a store.
  REQUIRE(nullptr != f.db()->gc_locker);
  REQUIRE(0 == gc_store_try(f.db(), ustoreid));

  // 3. finish_drops waits while the GC holds IX: U's CF is still there.
  std::future<int> done =
      std::async(std::launch::async, [&] { return sm1::finish_drops(s); });
  CHECK(done.wait_for(std::chrono::milliseconds(300)) ==
        std::future_status::timeout);
  CHECK(db_store(f.db(), ustoreid).cf != nullptr);

  // 4. The GC's run ends and lets go; finish_drops then drops U.
  lock_release_all(f.db()->gc_locker);
  run.unlock();
  CHECK(done.get() == 0);
  CHECK(db_store(f.db(), ustoreid).cf == nullptr);

  // 5. A GC try on U now finds it gone.
  run.lock();
  CHECK(2 == gc_store_try(f.db(), ustoreid));
  lock_release_all(f.db()->gc_locker);
  run.unlock();
  sm1::closedb(s);
}

TEST_CASE("a drop whose wait for the store's lock ends early is the GC's") {
  // Verify finish_drops drops no store without its X (../GC.md §6): an
  // interrupt that ended the wait for X let it drop the column family
  // under a GC run's IX, and the run's write then failed RocksDB's whole
  // write group.
  // 1. Make stores U and W; drop both with locked, and commit. The test is
  //    the GC's run from here, as in the case above, and takes IX on U.
  // 2. A thread calls finish_drops, which waits for X on U. An interrupt
  //    ends the wait, and the call returns 0.
  // 3. U's CF is still there, and takes the run's write. W is gone.
  // 4. The run ends. The GC worker's next run drops U, and its files go.
  //    The CF leaves the map before they do, so wait for both.
  gc_fixture_t f;
  sm1::session_t *s = f.open();

  // 1. Two stores, dropped and committed, and the GC's IX on U.
  uint64_t ustoreid = flushed_store(f, s);
  uint64_t wstoreid = flushed_store(f, s);
  std::vector<std::string> files = sst_files(f.db(), ustoreid);
  std::unique_lock<std::mutex> run(f.db()->gc_run_mu);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmstore(s, ustoreid, true) == 0);
  REQUIRE(sm1::rmstore(s, wstoreid, true) == 0);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(nullptr != f.db()->gc_locker);
  REQUIRE(0 == gc_store_try(f.db(), ustoreid));

  // 2. The interrupt ends the wait for X.
  std::promise<sm_thread_ref_t> self;
  std::future<int> done = std::async(std::launch::async, [&] {
    self.set_value(sm_thread_self());
    return sm1::finish_drops(s);
  });
  sm_thread_ref_t waiter = self.get_future().get();
  CHECK(done.wait_for(std::chrono::milliseconds(300)) ==
        std::future_status::timeout);
  sm_interrupt(waiter, 1);
  CHECK(done.get() == 0);

  // 3. U is there for the run's write; W, which no one held, is gone.
  {
    store_t u = db_store(f.db(), ustoreid);
    CHECK(u.cf != nullptr);
    if (u.cf) {
      CHECK(u.rdb->Delete(rocksdb::WriteOptions(), u.cf, "k").ok());
    }
  }
  CHECK(db_store(f.db(), wstoreid).cf == nullptr);

  // 4. The GC worker drops U in its next run.
  lock_release_all(f.db()->gc_locker);
  run.unlock();
  for (int i = 0;
       i < 1000 && (db_store(f.db(), ustoreid).cf || any_exists(files)); i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(db_store(f.db(), ustoreid).cf == nullptr);
  CHECK_FALSE(any_exists(files));
  // The database still takes writes.
  commit_put(s, "k", "v");
  sm1::closedb(s);
}

TEST_CASE("a drop waits for no CF:txn sweep") {
  // Verify a GC run lets go of its stores' IX before its sweep, which
  // compacts every store and can take long (../GC.md §7).
  // 1. Stop the worker. Make store U with rows in sorted files, and queue
  //    a purge of a key in U, so the run takes IX on U.
  // 2. Start the worker with a sweep due: its run purges, and stops in
  //    the sweep.
  // 3. S drops U and calls finish_drops: both return, and U and its
  //    files are gone, while the sweep is still open.
  // 4. The sweep goes on and passes over U: its pass completes, and
  //    flips the read epoch. Only then is the worker stopped, as a stop
  //    cancels a sweep. A failed step lets the worker go too, and waits
  //    for it, as its hook uses this test's variables.
  gc_fixture_t f;
  gc_stop(f.db());
  sm1::session_t *s = f.open();
  uint64_t ustoreid = flushed_store(f, s);
  std::vector<std::string> files = sst_files(f.db(), ustoreid);
  f.db()->purges.push(ustoreid, 0, "k");

  const uint64_t epoch = f.db()->read_epoch.load();
  std::promise<void> in_sweep, go_on;
  bool fired = false;
  std::future<bool> drop;
  {
    // However this block ends, let the worker go and wait for it.
    defer {
      go_on.set_value();
      for (int i = 0; i < 1000 && f.db()->read_epoch.load() == epoch; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      gc_stop(f.db());
      f.db()->test_gc_in_sweep = nullptr;
    };

    // 2. The run stops in the sweep.
    f.db()->test_gc_in_sweep = [&] {
      if (!fired) {
        fired = true;
        in_sweep.set_value();
        go_on.get_future().wait();
      }
    };
    f.db()->txn_sweep_records = 0;
    idle_worker(f.db());
    gc_kick(f.db());
    REQUIRE(in_sweep.get_future().wait_for(std::chrono::seconds(10)) ==
            std::future_status::ready);

    // 3. The drop ends while the sweep is open.
    drop = std::async(std::launch::async, [&] {
      return sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0 &&
             sm1::rmstore(s, ustoreid, true) == 0 && sm1::commit(s) == 0 &&
             sm1::finish_drops(s) == 0;
    });
    CHECK(drop.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(db_store(f.db(), ustoreid).cf == nullptr);
    CHECK_FALSE(any_exists(files));
  }

  // 4. The sweep went on to its end.
  CHECK(drop.get());
  CHECK(f.db()->read_epoch.load() > epoch);
  sm1::closedb(s);
}

TEST_CASE("the worker's stop ends a CF:txn sweep's compaction") {
  // Verify a close does not wait out a sweep, which compacts every store
  // and can take long (../GC.md §8.2), and that a later sweep runs.
  // 1. Commit 30 rows, each with a record in CF:txn. Hold RocksDB's
  //    compactions.
  // 2. Kick the worker with a sweep due: its compaction waits.
  // 3. Stop the worker: it ends while the compactions are held, and every
  //    record is kept.
  // 4. End the hold, and sweep again: the records go, and a row reads.
  gc_fixture_t f;
  for (int i = 0; i < 30; i++) {
    commit_put(f.s(), "k" + std::to_string(i), "v");
  }
  size_t before = f.txn_records();
  REQUIRE(before >= 30);
  idle_worker(f.db());
  std::promise<void> in_sweep;
  f.db()->test_gc_in_sweep = [&] { in_sweep.set_value(); };
  {
    std::future<void> stopped;
    compaction_hold_t hold(f.db()->rdb->GetEnv());

    // 2. The sweep's compaction waits.
    f.db()->txn_sweep_records = 0;
    gc_kick(f.db());
    CHECK(in_sweep.get_future().wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // 3. The worker ends.
    stopped = std::async(std::launch::async, [&] { gc_stop(f.db()); });
    CHECK(stopped.wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
  }
  CHECK_FALSE(f.db()->sweep_pending);
  CHECK(f.txn_records() == before);

  // 4. A later sweep completes.
  f.db()->test_gc_in_sweep = nullptr;
  f.db()->gc_stopping = false;
  CHECK(gc_sweep_txn(f.db(), true) >= 30);
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(f.s(), g_store, "k7") == "v");
  REQUIRE(sm1::commit(f.s()) == 0);
}

TEST_CASE("a drop under the caller's lock rolled back to a savepoint stays") {
  // Verify finish_drops drops only what the commit dropped.
  // 1. Make store U.
  // 2. In a savepoint, drop U with locked; roll back to the savepoint;
  //    commit.
  // 3. finish_drops leaves U's CF, and U reads as before.
  gc_fixture_t f;
  sm1::session_t *s = f.open();
  uint64_t ustoreid = flushed_store(f, s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::savepoint(s) == 1);
  REQUIRE(sm1::rmstore(s, ustoreid, true) == 0);
  REQUIRE(sm1::rollback(s, 1) == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(sm1::finish_drops(s) == 0);
  CHECK(db_store(f.db(), ustoreid).cf != nullptr);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(s, ustoreid, "k0") == std::string(100, 'v'));
  REQUIRE(sm1::commit(s) == 0);
  sm1::closedb(s);
}

namespace {

/* Options with a one-entry commit cache, so CF:txn answers lookups. */
sm1::options_t tiny_cache() {
  sm1::options_t opt;
  opt.commit_cache_entries = 1;
  return opt;
}

/* The keys a full scan of store 1 returns, through s. */
std::vector<std::string> scan_keys(sm1::session_t *s) {
  sm1::scan_t *c = scan(s, g_store, nullptr, 0, 0, nullptr, 0, 0);
  REQUIRE_MESSAGE(c, sm1::errmsg());
  std::vector<std::string> out;
  std::string_view k, d;
  while (sm1::scannxt(c, k, d) == 0) {
    out.emplace_back(k);
  }
  sm1::scanend(c);
  return out;
}

} // namespace

TEST_CASE(
    "the CF:txn sweep deletes records only once every version is stamped") {
  // Verify committed rows stay committed after their records go (../GC.md §1).
  // 1. Commit 30 transactions, one key each; CF:txn holds a
  //    record per writing commit.
  // 2. Sweep: the pass stamps every version, then the records
  //    at or below the watermark are deleted.
  // 3. Every key reads back, by point read and scan, now and
  //    after reopening (no commit cache to help).
  sm1::options_t opt = tiny_cache();
  gc_fixture_t f(&opt);
  sm1::session_t *s = f.s();
  for (int i = 0; i < 30; i++) {
    commit_put(s, "k" + std::to_string(100 + i), "v");
  }
  size_t before = f.txn_records();
  CHECK(before >= 30);

  CHECK(gc_sweep_txn(f.db(), true) == (int64_t)before);
  CHECK(f.txn_records() == 0);
  for (const raw_t &v : f.raw(g_store)) {
    CHECK((v.flags & version_stamped) != 0);
  }

  for (int pass = 0; pass < 2; pass++) {
    CAPTURE(pass);
    if (pass == 1) {
      f.reopen(&opt);
      s = f.s();
    }
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
    for (int i = 0; i < 30; i++) {
      CHECK(get(s, g_store, "k" + std::to_string(100 + i)) == "v");
    }
    CHECK(scan_keys(s).size() == 30);
    REQUIRE(sm1::commit(s) == 0);
  }
}

TEST_CASE(
    "a cursor opened before the sweep's pass holds back record deletion") {
  // Verify the sweep waits out pre-pass readers (../GC.md §1 step 3).
  // 1. Commit 10 keys; open cursor C, which pins the unstamped,
  //    pre-pass versions.
  // 2. Start the sweep: the pass runs, but deletion waits on C,
  //    so the call reports it pending and the records remain.
  // 3. C still returns all 10 rows.
  // 4. Close C; the next step of the sweep deletes the records.
  sm1::options_t opt = tiny_cache();
  gc_fixture_t f(&opt);
  sm1::session_t *s = f.s();
  sm1::session_t *r = f.open();
  for (int i = 0; i < 10; i++) {
    commit_put(s, "k" + std::to_string(i), "v");
  }
  size_t before = f.txn_records();
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  sm1::scan_t *c = scan(r, g_store, nullptr, 0, 0, nullptr, 0, 0);
  REQUIRE(c);

  CHECK(gc_sweep_txn(f.db(), true) == 0);
  CHECK(f.txn_records() == before);
  CHECK(gc_sweep_txn(f.db(), false) == 0); // still waiting on C

  int n = 0;
  std::string_view k, d;
  while (sm1::scannxt(c, k, d) == 0) {
    n++;
  }
  CHECK(n == 10);
  sm1::scanend(c);
  REQUIRE(sm1::commit(r) == 0);

  // The worker may finish the sweep first; either way it is done.
  int64_t done = gc_sweep_txn(f.db(), false);
  CHECK((done == (int64_t)before || done == 0));
  CHECK(f.txn_records() == 0);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(scan_keys(r).size() == 10);
  REQUIRE(sm1::commit(r) == 0);
  sm1::closedb(r);
}

TEST_CASE("a pin's iterator from before the sweep's pass is not sought "
          "again") {
  // Verify a read into a pin opens a new iterator once the read
  // epoch has moved on (../GC.md §1 step 3, ../ROWSTORE.md §5.2).
  // 1. Commit "k", then "j", so the one-entry commit cache no
  //    longer holds "k"'s writer.
  // 2. R reads "k" into a pin, whose iterator holds "k"'s
  //    unstamped, pre-pass version; between reads R is no reader.
  // 3. The sweep runs its pass, flips the epoch and deletes the
  //    records, "k"'s writer's among them.
  // 4. R reads "k" into the pin again: "v", from a new iterator.
  //    The old one would find the writer's record gone and take
  //    the version for aborted.
  sm1::options_t opt = tiny_cache();
  gc_fixture_t f(&opt);
  sm1::session_t *s = f.s();
  sm1::session_t *r = f.open();
  commit_put(s, "k", "v");
  commit_put(s, "j", "x");
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  sm1::rawpin_t *p = sm1::rawpin_new();
  REQUIRE(p);
  std::string_view d;
  REQUIRE(sm1::read(r, g_store, "k", p, d) == 0);
  CHECK(d == "v");

  CHECK(gc_sweep_txn(f.db(), true) > 0);
  CHECK(f.txn_records() == 0);

  REQUIRE(sm1::read(r, g_store, "k", p, d) == 0);
  CHECK(d == "v");
  sm1::rawpin_free(p);
  REQUIRE(sm1::commit(r) == 0);
  sm1::closedb(r);
}

TEST_CASE("the sweep keeps records a live snapshot may still need") {
  // Verify only records at or below the watermark are deleted.
  // 1. Commit "a"; reader R begins; commit "b" and "c".
  // 2. Sweep: the watermark is R's snapshot, so the records of
  //    "b" and "c" (committed after it) stay; older ones go.
  // 3. R sees only "a"; a new transaction sees all three.
  sm1::options_t opt = tiny_cache();
  gc_fixture_t f(&opt);
  sm1::session_t *s = f.s();
  sm1::session_t *r = f.open();
  commit_put(s, "a", "v");
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  commit_put(s, "b", "v");
  commit_put(s, "c", "v");

  CHECK(gc_sweep_txn(f.db(), true) > 0);
  CHECK(f.txn_records() == 2);
  CHECK(scan_keys(r) == std::vector<std::string>{"a"});
  REQUIRE(sm1::commit(r) == 0);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(scan_keys(r) == std::vector<std::string>{"a", "b", "c"});
  REQUIRE(sm1::commit(r) == 0);
  sm1::closedb(r);
}

TEST_CASE("the GC run sweeps CF:txn once it grows past its threshold") {
  // Verify the size trigger (../GC.md §1: by CF:txn size, not by timer).
  // 1. Lower the threshold to 5 records; commit 20 keys.
  // 2. Run GC: CF:txn is swept down to nothing.
  // 3. All 20 keys still read back.
  sm1::options_t opt = tiny_cache();
  gc_fixture_t f(&opt);
  sm1::session_t *s = f.s();
  f.db()->txn_sweep_records = 5;
  for (int i = 0; i < 20; i++) {
    commit_put(s, "k" + std::to_string(100 + i), "v");
  }
  CHECK(f.txn_records() >= 20);
  gc_run_once(f.db());
  CHECK(f.txn_records() == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(scan_keys(s).size() == 20);
  REQUIRE(sm1::commit(s) == 0);
}

TEST_CASE("a sweep that frees nothing backs off until CF:txn grows") {
  // Verify an old snapshot, which keeps W0 low, does not make every
  // GC run start another pass (ISSUE.md: no back-off).
  // 1. Lower the threshold to 5; hold a snapshot; commit 20 keys.
  // 2. Run GC: a pass runs (the read epoch flips), few records go.
  // 3. Run GC again: no pass runs.
  // 4. Commit 10 more keys and run GC: a pass runs again.
  sm1::options_t opt = tiny_cache();
  gc_fixture_t f(&opt);
  sm1::session_t *s = f.s();
  sm1::session_t *r = f.open();
  f.db()->txn_sweep_records = 5;
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 20; i++) {
    commit_put(s, "k" + std::to_string(100 + i), "v");
  }
  uint64_t e0 = f.db()->read_epoch.load();
  gc_run_once(f.db());
  uint64_t e1 = f.db()->read_epoch.load();
  CHECK(e1 == e0 + 1);
  CHECK(f.txn_records() >= 20);
  gc_run_once(f.db());
  CHECK(f.db()->read_epoch.load() == e1);
  for (int i = 0; i < 10; i++) {
    commit_put(s, "m" + std::to_string(100 + i), "v");
  }
  gc_run_once(f.db());
  CHECK(f.db()->read_epoch.load() == e1 + 1);
  REQUIRE(sm1::commit(r) == 0);
}

TEST_CASE("a moved marker keeps its sealed flag when compaction stamps it") {
  // Verify GC stamps a sealed version without losing the flag, so a
  // later write still meets the move (../COLSTORE.md §11).
  // 1. Commit a moved marker at "m" with sm1::insert_sealed.
  // 2. Compact: the marker is stamped, and still sealed.
  // 3. An insert, an update and a delete of "m" fail with
  //    SM_ERR_SEALED; a reader sees the marker's value.
  gc_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The marker.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::insert_sealed(s, g_store, "m", "rg9") == 0);
  REQUIRE(sm1::commit(s) == 0);
  // 2. Stamped, still sealed.
  f.compact(g_store);
  bool seen = false;
  for (const raw_t &v : f.raw(g_store)) {
    if (v.key == "m") {
      seen = true;
      CHECK((v.flags & version_stamped) != 0);
      CHECK((v.flags & version_sealed) != 0);
    }
  }
  CHECK(seen);
  // 3. Every write meets the move; a read sees the value.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(sm1::insert(s, g_store, "m", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_SEALED);
  CHECK(sm1::update(s, g_store, "m", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_SEALED);
  CHECK(sm1::erase(s, g_store, "m") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_SEALED);
  CHECK(get(s, g_store, "m") == "rg9");
  REQUIRE(sm1::commit(s) == 0);
}

TEST_CASE("a row lock judges a sealed tombstone by the version under it") {
  // Verify a REPEATABLE READ row lock over a seal of an unchanged row
  // is no conflict, and over a seal of a changed row is one
  // (../COLSTORE.md §10.2).
  // 1. Commit "a" and "b"; R begins, its snapshot older than what
  //    follows.
  // 2. Seal "a"; update "b", then seal it.
  // 3. R locks "a": granted. R locks "b": SM_ERR_CONFLICT.
  gc_fixture_t f;
  sm1::session_t *w = f.open();
  sm1::session_t *r = f.open();
  // 1. The rows, and the reader.
  commit_put(w, "a", "1");
  commit_put(w, "b", "1");
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(r, g_store, "a") == "1");
  // 2. The seals, one over a change.
  sm1::rawpin_t *pin = sm1::rawpin_new();
  std::string_view old;
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::erase_sealed(w, g_store, "a", pin, old) == 0);
  CHECK(old == "1");
  REQUIRE(sm1::commit(w) == 0);
  commit_set(w, "b", "2");
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::erase_sealed(w, g_store, "b", pin, old) == 0);
  REQUIRE(sm1::commit(w) == 0);
  sm1::rawpin_free(pin);
  // 3. The locks.
  CHECK(sm1::lock_row(r, g_store, "a", sm1::SM_LOCKMODE_EX) == 0);
  CHECK(sm1::lock_row(r, g_store, "b", sm1::SM_LOCKMODE_EX) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm1::closedb(w);
  sm1::closedb(r);
}
