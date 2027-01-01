/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_fileset.cc -- file sets (src/fileset.cc, ../COLSTORE.md §4.5,
 * §13): files written durably, named by a versioned key, unlinked
 * by an abort, deleted by GC, and settled at open by their pending
 * keys.
 */

#include "doctest.h"

#include "db.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm0_defer.h"
#include "util.h"
#include "version.h"

#include <rocksdb/perf_context.h>
#include <rocksdb/perf_level.h>

#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>

using namespace sm1_internal;

namespace fs = std::filesystem;

namespace {

/*
 * The entries readdir() still reads under colstore/ before it fails with
 * EIO, on any thread, the GC's too; below 0, it does not fail.
 */
std::atomic<int> g_readdir_left{-1};
/* Whether it has failed so since the test cleared this. */
std::atomic<bool> g_readdir_failed{false};

/* Whether d is colstore/, or a directory under it. */
bool in_colstore(DIR *d) {
  std::error_code ec;
  const fs::path path =
      fs::read_symlink("/proc/self/fd/" + std::to_string(dirfd(d)), ec);
  return !ec && path.string().find("/colstore") != std::string::npos;
}

} // namespace

/*
 * readdir() in place of libc's, for libstdc++'s directory iterators too:
 * a disk error while a directory is listed, where a test asks for one.
 */
extern "C" struct dirent *readdir(DIR *d) {
  using readdir_fn = struct dirent *(*)(DIR *);
  static const readdir_fn libc_readdir =
      reinterpret_cast<readdir_fn>(dlsym(RTLD_NEXT, "readdir"));
  if (g_readdir_left >= 0 && in_colstore(d)) {
    if (0 == g_readdir_left) {
      g_readdir_failed = true;
      errno = EIO;
      return nullptr;
    }
    g_readdir_left--;
  }
  return libc_readdir(d);
}

namespace {

/* Run fn with readdir() failing after n entries; whether it failed. */
template <typename F> bool with_readdir_error(int n, F fn) {
  g_readdir_failed = false;
  g_readdir_left = n;
  defer { g_readdir_left = -1; };
  fn();
  return g_readdir_failed;
}

/* A database "db" with one store, for file sets. */
class fs_fixture_t {
public:
  /* Create "db" and its store. */
  fs_fixture_t() {
    REQUIRE(sm1::mkdb(m_home.env(), "db", nullptr) == 0);
    m_s = opendb(m_home.env(), "db", nullptr);
    REQUIRE(m_s);
    REQUIRE(sm1::begin(m_s, sm1::xctlevel_t::repeatable_read) == 0);
    m_store = mkstore(m_s);
    REQUIRE(sm1::commit(m_s) == 0);
  }

  /* The fixture's session. */
  sm1::session_t *s() const { return m_s; }

  /* A new session on "db". */
  sm1::session_t *open() const {
    sm1::session_t *s = opendb(m_home.env(), "db", nullptr);
    REQUIRE(s);
    return s;
  }

  /* The store. */
  uint64_t store() const { return m_store; }

  /* The path of file name of file set (rg_id, ver). */
  fs::path path(uint64_t rg_id, uint32_t ver, const std::string &name) const {
    return path_of(m_store, rg_id, ver, name);
  }

  /* The path of file name of file set (rg_id, ver) of store, which may be
   * a temporary store, in its own instance. */
  fs::path path_of(uint64_t store, uint64_t rg_id, uint32_t ver,
                   const std::string &name) const {
    return fs::path(session_store(m_s, store).rdb->GetName()) / "colstore" /
           std::to_string(store) / std::to_string(rg_id % 64) /
           std::to_string(rg_id / 16384) /
           (std::to_string(rg_id) + "." + std::to_string(ver) + "." + name);
  }

  /* Force a full compaction of the store, through the filter. */
  void compact() {
    rocksdb::CompactRangeOptions opt;
    opt.bottommost_level_compaction =
        rocksdb::BottommostLevelCompaction::kForce;
    REQUIRE(
        m_s->db->rdb
            ->CompactRange(opt, db_store(m_s->db, m_store).cf, nullptr, nullptr)
            .ok());
  }

  /* The pending file sets of the store, as (rg_id, ver). */
  std::vector<std::pair<uint64_t, uint32_t>> pending() const {
    std::vector<std::pair<uint64_t, uint32_t>> out;
    store_t st = db_store(m_s->db, m_store);
    rocksdb::ReadOptions ro;
    ro.total_order_seek = true;
    std::string lo(1, key_class_pending), hi(1, key_class_pending + 1);
    rocksdb::Slice upper(hi);
    ro.iterate_upper_bound = &upper;
    std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
    for (it->Seek(lo); it->Valid(); it->Next()) {
      uint64_t rg_id;
      uint32_t ver;
      REQUIRE(fileset_userkey_decode(
          {it->key().data() + 1, it->key().size() - 1}, rg_id, ver));
      out.emplace_back(rg_id, ver);
    }
    REQUIRE(it->status().ok());
    return out;
  }

  /* Close the session, reattach as a new process, and reopen "db". */
  void reopen() {
    REQUIRE(sm1::closedb(m_s) == 0);
    m_home.reattach();
    m_s = opendb(m_home.env(), "db", nullptr);
    REQUIRE(m_s);
  }

private:
  home_t m_home;
  sm1::session_t *m_s = nullptr;
  uint64_t m_store = 0;
};

/* Write file set (rg_id, ver)'s files "1" and "2", and put its key. */
void make_set(sm1::session_t *s, uint64_t store, uint64_t rg_id, uint32_t ver,
              const std::string &payload) {
  REQUIRE(sm1::fileset_write(s, store, rg_id, ver, "1", "one") == 0);
  REQUIRE(sm1::fileset_write(s, store, rg_id, ver, "2", "two") == 0);
  REQUIRE(sm1::fileset_put(s, store, rg_id, ver, payload) == 0);
}

/* The userkey of file set (rg_id, ver): be64(rg_id), then ver's byte. */
std::string fs_userkey_of(uint64_t rg_id, uint32_t ver) {
  std::string k;
  sm0::put_be64(k, rg_id);
  k.push_back(static_cast<char>(ver));
  return k;
}

/*
 * End w's transaction as a crash would, and close w: empty its lists
 * of files and of pending keys, so the abort of its close unlinks no
 * file and erases no key.
 */
void crash(sm1::session_t *w) {
  w->fs_files.clear();
  w->fs_pending.clear();
  REQUIRE(sm1::closedb(w) == 0);
}

/* The file sets the session's transaction sees. */
std::vector<sm1::fileset_t> listed(sm1::session_t *s, uint64_t store) {
  std::vector<sm1::fileset_t> out;
  REQUIRE(sm1::fileset_list(s, store, out) == 0);
  return out;
}

/* How many file sets a new transaction on f's store sees. */
size_t listed_now(const fs_fixture_t &f) {
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::read_committed) == 0);
  const size_t n = listed(f.s(), f.store()).size();
  REQUIRE(sm1::commit(f.s()) == 0);
  return n;
}

} // namespace

// Verify committed file sets are listed with their payloads, in
// (rg_id, ver) order, and read back.
// 1. Write two files of file sets (7, 1) and (7, 0), put their keys,
//    commit.
// 2. A new transaction lists (7, 0) then (7, 1), and reads each file
//    of (7, 1) whole and in part.
// 3. A file name with a '/' is refused, and a version past 3.
TEST_CASE("a committed file set is listed and its files read") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. Write and commit.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 7, 1, "rg7v1");
  make_set(s, f.store(), 7, 0, "rg7v0");
  REQUIRE(sm1::commit(s) == 0);
  // 2. List and read.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  auto sets = listed(s, f.store());
  REQUIRE(sets.size() == 2);
  CHECK(sets[0].rg_id == 7);
  CHECK(sets[0].ver == 0);
  CHECK(sets[0].payload == "rg7v0");
  CHECK(sets[1].rg_id == 7);
  CHECK(sets[1].ver == 1);
  CHECK(sets[1].payload == "rg7v1");
  std::string out;
  REQUIRE(sm1::fileset_read(s, f.store(), 7, 1, "1", 0, UINT64_MAX, out) == 0);
  CHECK(out == "one");
  REQUIRE(sm1::fileset_read(s, f.store(), 7, 1, "2", 1, 2, out) == 0);
  CHECK(out == "wo");
  // 3. A bad name; a bad version.
  CHECK(sm1::fileset_write(s, f.store(), 8, 0, "a/b", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm1::fileset_write(s, f.store(), 8, 4, "1", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm1::fileset_put(s, f.store(), 8, 4, "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE(sm1::commit(s) == 0);
}

// Verify an abort and a rollback to a savepoint unlink the files and
// erase their pending keys, and a commit erases its pending keys.
// 1. Write file set (1, 0) and put its key: it is pending; abort: its
//    files and its pending key are gone, and no transaction lists it.
// 2. Write file set (2, 0), set a savepoint, write (2, 1); roll
//    back: (2, 1)'s files and pending key are gone, (2, 0)'s stay;
//    commit: only (2, 0) is listed, and nothing is pending.
TEST_CASE("an abort and a rollback to a savepoint unlink a file set") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. Abort.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(f.pending().size() == 1);
  REQUIRE(sm1::abort(s) == 0);
  CHECK_FALSE(fs::exists(f.path(1, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(1, 0, "2")));
  CHECK(f.pending().empty());
  // 2. Roll back past a savepoint.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 2, 0, "b");
  int depth = sm1::savepoint(s);
  REQUIRE(depth == 1);
  make_set(s, f.store(), 2, 1, "c");
  CHECK(f.pending().size() == 2);
  REQUIRE(sm1::rollback(s, depth) == 0);
  CHECK_FALSE(fs::exists(f.path(2, 1, "1")));
  CHECK(fs::exists(f.path(2, 0, "1")));
  REQUIRE(f.pending().size() == 1);
  CHECK(f.pending()[0] == std::make_pair<uint64_t, uint32_t>(2, 0));
  REQUIRE(sm1::commit(s) == 0);
  CHECK(f.pending().empty());
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  auto sets = listed(s, f.store());
  REQUIRE(sets.size() == 1);
  CHECK(sets[0].rg_id == 2);
  CHECK(sets[0].ver == 0);
  REQUIRE(sm1::commit(s) == 0);
}

// Verify the open unlinks the files of a crashed transaction's pending
// file sets, and only those: another version of the same row group
// stays.
// 1. Commit file set (1, 0).
// 2. Write file set (1, 1) and put its key, and end the transaction as
//    a crash does: the files and the pending key stay.
// 3. After the open, (1, 1)'s files and pending key are gone, and
//    (1, 0)'s files stay.
TEST_CASE("the open unlinks a crashed transaction's files") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. A committed file set.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(s) == 0);
  // 2. One in flight, through a session the reopen does not close.
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 1, 1, "b");
  crash(w);
  CHECK(f.pending().size() == 1);
  f.reopen();
  // 3. The open has settled it.
  CHECK(f.pending().empty());
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(fs::exists(f.path(1, 0, "2")));
  CHECK_FALSE(fs::exists(f.path(1, 1, "1")));
  CHECK_FALSE(fs::exists(f.path(1, 1, "2")));
}

// Verify a prepared file set's files and pending key survive a
// restart, and its fate then settles them.
// 1. Prepare file set (1, 0) as "g1" and (2, 0) as "g2"; reopen.
// 2. Both sets' files and pending keys are there.
// 3. Commit g1: (1, 0) is listed, its files stay, its pending key is
//    gone.
// 4. Abort g2: (2, 0)'s files and pending key are gone at once.
TEST_CASE("a prepared file set survives a restart until its fate") {
  fs_fixture_t f;
  sm1::session_t *a = f.open();
  sm1::session_t *b = f.open();
  // 1. Two prepared transactions.
  REQUIRE(sm1::begin(a, sm1::xctlevel_t::read_committed) == 0);
  make_set(a, f.store(), 1, 0, "a");
  REQUIRE(sm1::prepare(a, "g1") == 0);
  REQUIRE(sm1::begin(b, sm1::xctlevel_t::read_committed) == 0);
  make_set(b, f.store(), 2, 0, "b");
  REQUIRE(sm1::prepare(b, "g2") == 0);
  // Closing the sessions leaves both in doubt, for the restart.
  REQUIRE(sm1::closedb(a) == 0);
  REQUIRE(sm1::closedb(b) == 0);
  f.reopen();
  // 2. Kept by the open.
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(fs::exists(f.path(2, 0, "1")));
  CHECK(f.pending().size() == 2);
  // 3. g1 commits.
  sm1::session_t *s = f.s();
  REQUIRE(sm1::commit_prepared(s, "g1") == 0);
  REQUIRE(f.pending().size() == 1);
  CHECK(f.pending()[0] == std::make_pair<uint64_t, uint32_t>(2, 0));
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  auto sets = listed(s, f.store());
  REQUIRE(sets.size() == 1);
  CHECK(sets[0].rg_id == 1);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(fs::exists(f.path(1, 0, "1")));
  // 4. g2 aborts.
  REQUIRE(sm1::abort_prepared(s, "g2") == 0);
  CHECK_FALSE(fs::exists(f.path(2, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(2, 0, "2")));
  CHECK(f.pending().empty());
}

// Verify an erased file set stays readable to an older snapshot, and
// GC deletes its files once no snapshot sees it, and not another
// version's of the same row group.
// 1. Commit file sets (1, 0) and (1, 1); R begins and lists them.
// 2. Erase (1, 0) and commit.
// 3. R still lists both and reads (1, 0)'s files; a new transaction
//    lists (1, 1) alone.
// 4. R ends; compaction and GC purge the key, and (1, 0)'s files go;
//    (1, 1)'s stay.
TEST_CASE("an erased file set's files go once no snapshot sees it") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  sm1::session_t *r = f.open();
  // 1. Committed, and seen by R.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  make_set(s, f.store(), 1, 1, "b");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(listed(r, f.store()).size() == 2);
  // 2. Erased.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_erase(s, f.store(), 1, 0) == 0);
  REQUIRE(sm1::commit(s) == 0);
  // 3. R sees it still; a new transaction does not.
  CHECK(listed(r, f.store()).size() == 2);
  f.compact();
  gc_run_once(s->db);
  std::string out;
  REQUIRE(sm1::fileset_read(r, f.store(), 1, 0, "1", 0, UINT64_MAX, out) == 0);
  CHECK(out == "one");
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  auto sets = listed(s, f.store());
  REQUIRE(sets.size() == 1);
  CHECK(sets[0].ver == 1);
  REQUIRE(sm1::commit(s) == 0);
  // 4. R ends: the files go, the other version's stay.
  REQUIRE(sm1::commit(r) == 0);
  f.compact();
  gc_run_once(s->db);
  CHECK_FALSE(fs::exists(f.path(1, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(1, 0, "2")));
  CHECK(fs::exists(f.path(1, 1, "1")));
  sm1::closedb(r);
}

// Verify an erase of a file set judges a newer commit and a missing set.
// 1. A REPEATABLE READ transaction R begins; S erases file set
//    (1, 0).
// 2. R's erase of (1, 0) fails with SM_ERR_CONFLICT.
// 3. An erase of a set never put fails with SM_ERR_NOTFOUND.
TEST_CASE("an erase of a file set judges newer commits") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  sm1::session_t *r = f.open();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(s) == 0);
  // 1. R, then S's erase.
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(listed(r, f.store()).size() == 1);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_erase(s, f.store(), 1, 0) == 0);
  REQUIRE(sm1::commit(s) == 0);
  // 2. R's erase.
  CHECK(sm1::fileset_erase(r, f.store(), 1, 0) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  // 3. A set never put.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(sm1::fileset_erase(s, f.store(), 99, 0) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  REQUIRE(sm1::abort(s) == 0);
  sm1::closedb(r);
}

// Verify a file a visible key names that is missing is corruption.
// 1. Commit file set (1, 0), then remove its file "1" behind sm1's
//    back.
// 2. Reading it fails with SM_ERR_CORRUPT.
TEST_CASE("a missing file of a file set is corruption") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(s) == 0);
  // 1. Gone behind sm1's back.
  fs::remove(f.path(1, 0, "1"));
  // 2. Corruption.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  std::string out;
  CHECK(sm1::fileset_read(s, f.store(), 1, 0, "1", 0, UINT64_MAX, out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  REQUIRE(sm1::commit(s) == 0);
}

// Verify a dropped store's file sets go with it.
// 1. Commit file set (1, 0) in a second store.
// 2. Drop the store; once GC drops its column family, its directory
//    is gone.
TEST_CASE("a dropped store's file sets go with it") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. A second store, with a file set.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t other = mkstore(s);
  REQUIRE(sm1::fileset_write(s, other, 1, 0, "1", "x") == 0);
  REQUIRE(sm1::fileset_put(s, other, 1, 0, "a") == 0);
  REQUIRE(sm1::commit(s) == 0);
  fs::path dir =
      fs::path(s->db->rdb->GetName()) / "colstore" / std::to_string(other);
  CHECK(fs::exists(dir));
  // 2. Drop it.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::rmstore(s, other) == 0);
  REQUIRE(sm1::commit(s) == 0);
  gc_run_once(s->db);
  CHECK_FALSE(fs::exists(dir));
}

// Verify a dropped store leaves nothing in the directory cache
// (ISSUE.md 2.7).
// 1. Commit file set (1, 0) in the fixture's store, which stays.
// 2. Record the cache.
// 3. Three times: commit a file set in a new store, check that the
//    cache grew by its three directories, drop the store, run GC,
//    and check that the cache is as recorded.
// 4. Check that a write in the store that stays syncs no parent.
TEST_CASE("a dropped store leaves nothing in the directory cache") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The store that stays.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(s) == 0);
  // 2. Its directories, and the common one.
  const std::unordered_set<std::string> before = s->db->fs_dirs;
  CHECK(before.size() == 4);
  // 3. Stores that go.
  for (int i = 0; i < 3; i++) {
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    uint64_t other = mkstore(s);
    make_set(s, other, 1, 0, "b");
    REQUIRE(sm1::commit(s) == 0);
    CHECK(s->db->fs_dirs.size() == before.size() + 3);
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::rmstore(s, other) == 0);
    REQUIRE(sm1::commit(s) == 0);
    gc_run_once(s->db);
    CHECK(s->db->fs_dirs == before);
  }
  // 4. The cache still serves the store that stays.
  std::vector<std::string> synced;
  s->db->test_on_dir_sync = [&](const std::string &dir) {
    synced.push_back(dir);
  };
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_write(s, f.store(), 1, 1, "1", "one") == 0);
  CHECK(synced.empty());
  s->db->test_on_dir_sync = nullptr;
  REQUIRE(sm1::commit(s) == 0);
}

// Verify file sets of one top directory, in two ranges of rg_id, are
// kept apart by the open and by GC (../COLSTORE.md §4.1).
// 1. Commit (5, 0) and (16389, 0): both in top directory 5, in its
//    subdirectories 0 and 1.
// 2. Write (16389, 1) and end it as a crash does; reopen: its files
//    are gone, the two committed sets' stay.
// 3. Erase (16389, 0); compaction and GC delete its files, and not
//    (5, 0)'s.
TEST_CASE("file sets in two ranges of one directory are kept apart") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. Two committed sets, one top directory.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 5, 0, "a");
  make_set(s, f.store(), 16389, 0, "b");
  REQUIRE(sm1::commit(s) == 0);
  CHECK(f.path(5, 0, "1").parent_path().parent_path() ==
        f.path(16389, 0, "1").parent_path().parent_path());
  CHECK(f.path(5, 0, "1").parent_path() != f.path(16389, 0, "1").parent_path());
  CHECK(fs::exists(f.path(16389, 0, "1")));
  // 2. One in flight at a crash.
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 16389, 1, "c");
  crash(w);
  f.reopen();
  s = f.s();
  CHECK_FALSE(fs::exists(f.path(16389, 1, "1")));
  CHECK(fs::exists(f.path(16389, 0, "1")));
  CHECK(fs::exists(f.path(5, 0, "1")));
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(listed(s, f.store()).size() == 2);
  // 3. The erase of one.
  REQUIRE(sm1::fileset_erase(s, f.store(), 16389, 0) == 0);
  REQUIRE(sm1::commit(s) == 0);
  f.compact();
  gc_run_once(s->db);
  CHECK_FALSE(fs::exists(f.path(16389, 0, "1")));
  CHECK(fs::exists(f.path(5, 0, "1")));
}

// Verify the open settles a pending key whose files were never made,
// and one a crash left beside its committed key.
// 1. W writes file "1" of file set (3, 0); the file is removed, as a
//    crash before it was made would leave none; W crashes.
// 2. Commit file set (4, 0), then put its pending key again, as a crash
//    after the commit and before the key's erase leaves it.
// 3. Reopen: no key is pending, (4, 0) is listed and its files stay,
//    and (3, 0) has no file.
TEST_CASE("the open settles pending keys with no files or a committed key") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. A pending key with no file.
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_write(w, f.store(), 3, 0, "1", "one") == 0);
  REQUIRE(fs::remove(f.path(3, 0, "1")));
  crash(w);
  // 2. A pending key beside a committed key.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 4, 0, "d");
  uint64_t xid = s->xid;
  REQUIRE(sm1::commit(s) == 0);
  {
    store_t st = db_store(s->db, f.store());
    std::string k = std::string(1, key_class_pending) + fs_userkey_of(4, 0);
    std::string v;
    sm0::put_be64(v, xid);
    REQUIRE(st.rdb->Put(rocksdb::WriteOptions(), st.cf, k, v).ok());
  }
  CHECK(f.pending().size() == 2);
  // 3. Settled.
  f.reopen();
  s = f.s();
  CHECK(f.pending().empty());
  CHECK(fs::exists(f.path(4, 0, "1")));
  CHECK(fs::exists(f.path(4, 0, "2")));
  CHECK_FALSE(fs::exists(f.path(3, 0, "1")));
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  auto sets = listed(s, f.store());
  REQUIRE(sets.size() == 1);
  CHECK(sets[0].rg_id == 4);
  REQUIRE(sm1::commit(s) == 0);
}

// Verify the open removes the directory of a store whose drop a crash
// cut short, between the drop of its column family and the removal of
// its directory.
// 1. Commit file set (1, 0) in a second store; drop the store; GC
//    drops its column family and its directory.
// 2. Make the directory again, with a file, as the crash left it.
// 3. Reopen: the directory is gone.
TEST_CASE("the open removes a dropped store's directory") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. A dropped store.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t other = mkstore(s);
  REQUIRE(sm1::fileset_write(s, other, 1, 0, "1", "x") == 0);
  REQUIRE(sm1::fileset_put(s, other, 1, 0, "a") == 0);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::rmstore(s, other) == 0);
  REQUIRE(sm1::commit(s) == 0);
  gc_run_once(s->db);
  fs::path dir =
      fs::path(s->db->rdb->GetName()) / "colstore" / std::to_string(other);
  REQUIRE_FALSE(fs::exists(dir));
  // 2. Left by a crash.
  fs::create_directories(dir / "1" / "0");
  {
    std::ofstream(dir / "1" / "0" / "1.0.1") << "x";
  }
  REQUIRE(fs::exists(dir / "1" / "0" / "1.0.1"));
  // 3. Removed.
  f.reopen();
  CHECK_FALSE(fs::exists(dir));
}

// Verify the open reads the pending keys alone, and lists no file
// set's directory: its time grows with the keys, not the files.
// 1. Commit file set (1, 0), and put a file no key names beside it.
// 2. Reopen: that file is still there, as no pending key names it.
TEST_CASE("the open lists no file set directory") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. A committed set, and a file no key names.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(s) == 0);
  fs::path stray = f.path(1, 1, "1");
  {
    std::ofstream(stray) << "x";
  }
  // 2. Not listed, so not unlinked.
  f.reopen();
  CHECK(fs::exists(stray));
  CHECK(fs::exists(f.path(1, 0, "1")));
}

// Verify a file that cannot be unlinked keeps what names it: GC keeps
// the erased key, and an abort keeps the pending key, for a later try.
// 1. Commit file sets (1, 0) and (2, 0); erase (1, 0) and commit.
// 2. Make (1, 0)'s directory read-only; compaction and GC leave its
//    files and its key's versions.
// 3. W writes file set (1, 1) into that directory and puts its key;
//    the directory is made read-only; W aborts: its files and its
//    pending key stay.
// 4. Make the directory writable; compaction and GC delete (1, 0)'s
//    files and key, and a reopen unlinks (1, 1)'s and erases its key.
TEST_CASE("a file that cannot be unlinked keeps its key") {
  // Root may unlink from a read-only directory.
  if (0 == geteuid()) {
    return;
  }
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  fs::path dir = f.path(1, 0, "1").parent_path();
  auto keys = [&] {
    store_t st = db_store(s->db, f.store());
    rocksdb::ReadOptions ro;
    ro.total_order_seek = true;
    std::string lo(1, key_class_fileset), hi(1, key_class_fileset + 1);
    rocksdb::Slice upper(hi);
    ro.iterate_upper_bound = &upper;
    std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
    size_t n = 0;
    for (it->Seek(lo); it->Valid(); it->Next()) {
      version_t v;
      version_decode_key(it->key(), &v);
      n += v.userkey == fs_userkey_of(1, 0);
    }
    return n;
  };
  // 1. An erased set.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  make_set(s, f.store(), 2, 0, "b");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_erase(s, f.store(), 1, 0) == 0);
  REQUIRE(sm1::commit(s) == 0);
  // 2. GC cannot unlink.
  fs::permissions(dir, fs::perms::owner_write, fs::perm_options::remove);
  f.compact();
  gc_run_once(s->db);
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(keys() > 0);
  // 3. Nor can an abort.
  fs::permissions(dir, fs::perms::owner_write, fs::perm_options::add);
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 1, 1, "c");
  fs::permissions(dir, fs::perms::owner_write, fs::perm_options::remove);
  REQUIRE(sm1::abort(w) == 0);
  CHECK(fs::exists(f.path(1, 1, "1")));
  CHECK(f.pending().size() == 1);
  REQUIRE(sm1::closedb(w) == 0);
  // 4. Writable again.
  fs::permissions(dir, fs::perms::owner_write, fs::perm_options::add);
  f.compact();
  gc_run_once(s->db);
  CHECK_FALSE(fs::exists(f.path(1, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(1, 0, "2")));
  CHECK(keys() == 0);
  f.reopen();
  CHECK_FALSE(fs::exists(f.path(1, 1, "1")));
  CHECK_FALSE(fs::exists(f.path(1, 1, "2")));
  CHECK(f.pending().empty());
  CHECK(fs::exists(f.path(2, 0, "1")));
}

// Verify a commit unlinks the files of each pending set whose key it
// did not put, and keeps those it put: no file is left that no key
// names.
// 1. Write files of (1, 0) and put its key; write files of (2, 0) and
//    put none.
// 2. Write files of (3, 0), set a savepoint, put its key, and roll
//    back: the put is undone, the files stay.
// 3. Commit: (1, 0)'s files stay; (2, 0)'s and (3, 0)'s are gone;
//    nothing is pending.
TEST_CASE("a commit unlinks the files of a file set it did not put") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  // 1. One put, one not.
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::fileset_write(s, f.store(), 2, 0, "1", "one") == 0);
  // 2. A put rolled back.
  REQUIRE(sm1::fileset_write(s, f.store(), 3, 0, "1", "one") == 0);
  int depth = sm1::savepoint(s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::fileset_put(s, f.store(), 3, 0, "c") == 0);
  REQUIRE(sm1::rollback(s, depth) == 0);
  CHECK(fs::exists(f.path(3, 0, "1")));
  // 3. The commit.
  REQUIRE(sm1::commit(s) == 0);
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(fs::exists(f.path(1, 0, "2")));
  CHECK_FALSE(fs::exists(f.path(2, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(3, 0, "1")));
  CHECK(f.pending().empty());
}

// Verify a rollback to a savepoint keeps the pending key of a file set
// that has a file from before the savepoint, though the set had files
// after it too, between another set's (ISSUE.md 1.10).
// 1. Write file "1" of (1, 0); set a savepoint; write file "1" of
//    (2, 0), then file "2" of (1, 0).
// 2. Roll back to the savepoint: (1, 0)'s file "1" stays, and so does
//    its pending key; its file "2" and (2, 0)'s file are gone, and so
//    is (2, 0)'s key.
// 3. Commit: no key names (1, 0), so its file goes, and with it its
//    pending key.
TEST_CASE("a rollback keeps the pending key of a set written before it") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  using set_t = std::pair<uint64_t, uint32_t>;
  // 1. Interleaved sets.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_write(s, f.store(), 1, 0, "1", "one") == 0);
  int depth = sm1::savepoint(s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::fileset_write(s, f.store(), 2, 0, "1", "one") == 0);
  REQUIRE(sm1::fileset_write(s, f.store(), 1, 0, "2", "two") == 0);
  // 2. The rollback.
  REQUIRE(sm1::rollback(s, depth) == 0);
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(1, 0, "2")));
  CHECK_FALSE(fs::exists(f.path(2, 0, "1")));
  CHECK(f.pending() == std::vector<set_t>{{1, 0}});
  // 3. The commit.
  REQUIRE(sm1::commit(s) == 0);
  CHECK_FALSE(fs::exists(f.path(1, 0, "1")));
  CHECK(f.pending().empty());
}

// Verify a commit unlinks the files of a temporary store's file set it
// did not put, as a permanent store's (ISSUE.md 1.9).
// 1. Make a temporary store. Append to a file of (1, 0), write files
//    of it, and put its key; append to a file of (2, 0), and put none.
// 2. Commit: (1, 0)'s files stay; (2, 0)'s file is gone.
// 3. In a new transaction, append to a file of (3, 0), and roll back
//    to a savepoint set before it: its file is gone.
TEST_CASE("a commit unlinks a temporary store's file set it did not put") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. One set put, one not.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t temp = 0;
  REQUIRE(sm1::mkstore(s, temp, true) == 0);
  REQUIRE(sm1::fileset_append(s, temp, 1, 0, "annex.0", "ab") == 0);
  make_set(s, temp, 1, 0, "a");
  REQUIRE(sm1::fileset_append(s, temp, 2, 0, "annex.0", "cd") == 0);
  CHECK(fs::exists(f.path_of(temp, 2, 0, "annex.0")));
  // 2. The commit.
  REQUIRE(sm1::commit(s) == 0);
  CHECK(fs::exists(f.path_of(temp, 1, 0, "annex.0")));
  CHECK(fs::exists(f.path_of(temp, 1, 0, "1")));
  CHECK_FALSE(fs::exists(f.path_of(temp, 2, 0, "annex.0")));
  // 3. A rollback to a savepoint.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  int depth = sm1::savepoint(s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::fileset_append(s, temp, 3, 0, "annex.0", "ef") == 0);
  REQUIRE(sm1::rollback(s, depth) == 0);
  CHECK_FALSE(fs::exists(f.path_of(temp, 3, 0, "annex.0")));
  REQUIRE(sm1::commit(s) == 0);
}

// Verify a commit of a transaction that wrote nothing but the files of a
// temporary store's file sets, and so has no xid, unlinks them
// (ISSUE.md 1.130).
// 1. Make a temporary store, and commit.
// 2. At each level, append to a file of one set and write a file of
//    another, one of them before a savepoint that stays; put neither.
//    The transaction has no xid.
// 3. Commit: both files are gone, with the session still open.
// 4. Write a file of a set, drop the store, and commit: the directory of
//    its file sets is gone.
TEST_CASE("a commit with no xid unlinks a temporary store's files") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The store.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t temp = 0;
  REQUIRE(sm1::mkstore(s, temp, true) == 0);
  REQUIRE(sm1::commit(s) == 0);
  uint64_t rg = 1;
  for (const sm1::xctlevel_t level :
       {sm1::xctlevel_t::read_committed, sm1::xctlevel_t::repeatable_read,
        sm1::xctlevel_t::serializable}) {
    CAPTURE(int(level));
    // 2. The files.
    REQUIRE(sm1::begin(s, level) == 0);
    REQUIRE(sm1::fileset_append(s, temp, rg, 0, "annex.0", "ab") == 0);
    REQUIRE(sm1::savepoint(s) == 1);
    REQUIRE(sm1::fileset_write(s, temp, rg + 1, 0, "1", "one") == 0);
    CHECK(s->xid == 0);
    const fs::path annex = f.path_of(temp, rg, 0, "annex.0");
    const fs::path one = f.path_of(temp, rg + 1, 0, "1");
    REQUIRE(fs::exists(annex));
    REQUIRE(fs::exists(one));
    // 3. The commit.
    REQUIRE(sm1::commit(s) == 0);
    CHECK_FALSE(fs::exists(annex));
    CHECK_FALSE(fs::exists(one));
    rg += 2;
  }
  // 4. The store goes too.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_append(s, temp, rg, 0, "annex.0", "ab") == 0);
  const fs::path last = f.path_of(temp, rg, 0, "annex.0");
  const fs::path dir = last.parent_path().parent_path().parent_path();
  REQUIRE(dir.filename() == std::to_string(temp));
  REQUIRE(fs::exists(last));
  REQUIRE(sm1::rmstore(s, temp) == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK_FALSE(fs::exists(dir));
}

// Verify a transaction that wrote a file of a temporary store's file set
// cannot be prepared, though it put no key (ISSUE.md 1.131).
// 1. Make a temporary store, and commit.
// 2. In a new transaction, write a file, or append to one: the prepare
//    fails with SM_ERR_INVALID, and "g" is not listed.
// 3. The caller can still abort: the file is gone.
// 4. So it is after a rollback to a savepoint set before the file.
// 5. A transaction that reads the temporary store alone is prepared.
TEST_CASE("a write of a temporary store's file bars a prepare") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The store.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t temp = 0;
  REQUIRE(sm1::mkstore(s, temp, true) == 0);
  REQUIRE(sm1::commit(s) == 0);
  std::vector<sm1::prepared_t> in_doubt;
  for (const bool append : {false, true}) {
    CAPTURE(append);
    // 2. The write, and the prepare.
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE((append ? sm1::fileset_append(s, temp, 1, 0, "1", "one")
                    : sm1::fileset_write(s, temp, 1, 0, "1", "one")) == 0);
    CHECK(sm1::prepare(s, "g") == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
    REQUIRE(sm1::list_prepared(s, in_doubt) == 0);
    CHECK(in_doubt.empty());
    // 3. The abort.
    CHECK(fs::exists(f.path_of(temp, 1, 0, "1")));
    REQUIRE(sm1::abort(s) == 0);
    CHECK_FALSE(fs::exists(f.path_of(temp, 1, 0, "1")));
  }
  // 4. After a rollback to a savepoint.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  const int depth = sm1::savepoint(s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::fileset_write(s, temp, 1, 0, "1", "one") == 0);
  REQUIRE(sm1::rollback(s, depth) == 0);
  CHECK(sm1::prepare(s, "g") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE(sm1::abort(s) == 0);
  // 5. A read alone.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(listed(s, temp).empty());
  REQUIRE(sm1::prepare(s, "g") == 0);
  REQUIRE(sm1::commit_prepared(s, "g") == 0);
}

// Verify a prepared transaction's set that it never put goes at the
// open, as it can put none from then, and its set it put stays.
// 1. W writes files of (1, 0) and puts its key, writes files of (2, 0)
//    and puts none, and prepares as "g"; reopen.
// 2. (2, 0)'s files are gone; (1, 0)'s stay, still pending.
// 3. COMMIT PREPARED "g": (1, 0) is listed, and nothing is pending.
TEST_CASE("the open unlinks a prepared transaction's set it did not put") {
  fs_fixture_t f;
  // 1. Prepared, then the restart.
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 1, 0, "a");
  REQUIRE(sm1::fileset_write(w, f.store(), 2, 0, "1", "one") == 0);
  REQUIRE(sm1::prepare(w, "g") == 0);
  REQUIRE(sm1::closedb(w) == 0);
  f.reopen();
  // 2. Settled at the open.
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(2, 0, "1")));
  REQUIRE(f.pending().size() == 1);
  CHECK(f.pending()[0] == std::make_pair<uint64_t, uint32_t>(1, 0));
  // 3. Committed.
  sm1::session_t *s = f.s();
  REQUIRE(sm1::commit_prepared(s, "g") == 0);
  CHECK(f.pending().empty());
  CHECK(fs::exists(f.path(1, 0, "1")));
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  auto sets = listed(s, f.store());
  REQUIRE(sets.size() == 1);
  CHECK(sets[0].rg_id == 1);
  REQUIRE(sm1::commit(s) == 0);
}

// Verify appends to a file set's files are read back once put, and
// across a restart.
// 1. Append "ab" then "cd" to "annex.0", and "ef" to "annex.1", of
//    (1, 0); before the put, the transaction reads "abcd" back.
// 2. Put the set's key and commit.
// 3. A new transaction reads "abcd" and "ef"; after a restart, too.
TEST_CASE("appends to a file set are read back once put") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The appends.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_append(s, f.store(), 1, 0, "annex.0", "ab") == 0);
  REQUIRE(sm1::fileset_append(s, f.store(), 1, 0, "annex.1", "ef") == 0);
  REQUIRE(sm1::fileset_append(s, f.store(), 1, 0, "annex.0", "cd") == 0);
  std::string out;
  REQUIRE(sm1::fileset_read(s, f.store(), 1, 0, "annex.0", 0, UINT64_MAX,
                            out) == 0);
  CHECK(out == "abcd");
  // 2. Put, and commit.
  REQUIRE(sm1::fileset_put(s, f.store(), 1, 0, "a") == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(f.pending().empty());
  // 3. Read back, and after a restart.
  for (int round = 0; round < 2; round++) {
    s = f.s();
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::fileset_read(s, f.store(), 1, 0, "annex.0", 0, UINT64_MAX,
                              out) == 0);
    CHECK(out == "abcd");
    REQUIRE(sm1::fileset_read(s, f.store(), 1, 0, "annex.1", 1, 1, out) == 0);
    CHECK(out == "f");
    REQUIRE(sm1::commit(s) == 0);
    f.reopen();
  }
}

// Verify an abort, a rollback to a savepoint and a crash unlink files
// appended to and not put, and a put ends the appends.
// 1. Append to (1, 0) and abort: its file and pending key are gone.
// 2. Append to (2, 0); set a savepoint; append to (2, 1); roll back:
//    (2, 1)'s file is gone, and (2, 0) takes another append.
// 3. Put (2, 0): an append to it now is SM_ERR_INVALID; commit.
// 4. Write "x" of (3, 0) with fileset_write: an append to it is
//    SM_ERR_INVALID.
// 5. W appends to (4, 0) and crashes; the open unlinks the file.
TEST_CASE("an abort, a rollback and a crash unlink files appended to") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. Abort.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_append(s, f.store(), 1, 0, "annex.0", "ab") == 0);
  CHECK(fs::exists(f.path(1, 0, "annex.0")));
  REQUIRE(sm1::abort(s) == 0);
  CHECK_FALSE(fs::exists(f.path(1, 0, "annex.0")));
  CHECK(f.pending().empty());
  // 2. A rollback.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_append(s, f.store(), 2, 0, "annex.0", "ab") == 0);
  int depth = sm1::savepoint(s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::fileset_append(s, f.store(), 2, 1, "annex.0", "cd") == 0);
  REQUIRE(sm1::rollback(s, depth) == 0);
  CHECK_FALSE(fs::exists(f.path(2, 1, "annex.0")));
  REQUIRE(sm1::fileset_append(s, f.store(), 2, 0, "annex.0", "cd") == 0);
  // 3. The put ends the appends.
  REQUIRE(sm1::fileset_put(s, f.store(), 2, 0, "b") == 0);
  CHECK(sm1::fileset_append(s, f.store(), 2, 0, "annex.0", "ef") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  // 4. Not a file fileset_append made.
  REQUIRE(sm1::fileset_write(s, f.store(), 3, 0, "x", "one") == 0);
  CHECK(sm1::fileset_append(s, f.store(), 3, 0, "x", "two") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE(sm1::fileset_put(s, f.store(), 3, 0, "c") == 0);
  REQUIRE(sm1::commit(s) == 0);
  std::string out;
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_read(s, f.store(), 2, 0, "annex.0", 0, UINT64_MAX,
                            out) == 0);
  CHECK(out == "abcd");
  REQUIRE(sm1::commit(s) == 0);
  // 5. A crash.
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_append(w, f.store(), 4, 0, "annex.0", "ab") == 0);
  crash(w);
  CHECK(fs::exists(f.path(4, 0, "annex.0")));
  f.reopen();
  CHECK_FALSE(fs::exists(f.path(4, 0, "annex.0")));
  CHECK(fs::exists(f.path(2, 0, "annex.0")));
  CHECK(f.pending().empty());
}

// Verify a file set syncs each directory once while the database is
// open, its own at the put, and a temporary store's none.
// 1. Record every directory a file set fsyncs.
// 2. Write and put set (0, 0): the four parents of its directory, from
//    the top down, then its directory, at the put.
// 3. Write and put set (64, 0), in the same directory: that directory
//    alone, at the put.
// 4. Write and put set (1, 0), in a new directory beside: the store's
//    directory, the new parent, then the new directory, at the put.
// 5. Append to and write set (128, 0), in (0, 0)'s directory, and put
//    it: that directory once.
// 6. Write and put a set of a temporary store: no sync.
// 7. Commit, reopen, and read every file back.
// 8. Write and put set (192, 0) in (0, 0)'s directory: a new open
//    syncs the four parents again, then the directory.
TEST_CASE(
    "a file set syncs each directory once, and a temporary store's none") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  std::vector<std::string> synced;
  auto record = [&](const std::string &dir) { synced.push_back(dir); };
  s->db->test_on_dir_sync = record;
  const fs::path base(s->db->rdb->GetName());
  const fs::path store = base / "colstore" / std::to_string(f.store());
  const fs::path dir0 = store / "0" / "0", dir1 = store / "1" / "0";

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 0, 0, "a");
  CHECK(synced == std::vector<std::string>{
                      base.string(), (base / "colstore").string(),
                      store.string(), (store / "0").string(), dir0.string()});

  synced.clear();
  make_set(s, f.store(), 64, 0, "b");
  CHECK(synced == std::vector<std::string>{dir0.string()});

  synced.clear();
  make_set(s, f.store(), 1, 0, "c");
  CHECK(synced == std::vector<std::string>{
                      store.string(), (store / "1").string(), dir1.string()});

  synced.clear();
  REQUIRE(sm1::fileset_append(s, f.store(), 128, 0, "annex.0", "ab") == 0);
  REQUIRE(sm1::fileset_write(s, f.store(), 128, 0, "1", "one") == 0);
  REQUIRE(sm1::fileset_put(s, f.store(), 128, 0, "d") == 0);
  CHECK(synced == std::vector<std::string>{dir0.string()});

  synced.clear();
  uint64_t temp = 0;
  REQUIRE(sm1::mkstore(s, temp, true) == 0);
  REQUIRE(sm1::fileset_append(s, temp, 0, 0, "annex.0", "ab") == 0);
  make_set(s, temp, 0, 0, "e");
  CHECK(synced.empty());
  REQUIRE(sm1::commit(s) == 0);

  f.reopen();
  s = f.s();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  std::string out;
  for (uint64_t rg : {0, 64, 1}) {
    REQUIRE(sm1::fileset_read(s, f.store(), rg, 0, "2", 0, UINT64_MAX, out) ==
            0);
    CHECK(out == "two");
  }
  REQUIRE(sm1::fileset_read(s, f.store(), 128, 0, "annex.0", 0, UINT64_MAX,
                            out) == 0);
  CHECK(out == "ab");

  synced.clear();
  s->db->test_on_dir_sync = record;
  make_set(s, f.store(), 192, 0, "f");
  CHECK(synced == std::vector<std::string>{
                      base.string(), (base / "colstore").string(),
                      store.string(), (store / "0").string(), dir0.string()});
  s->db->test_on_dir_sync = nullptr;
  REQUIRE(sm1::commit(s) == 0);
}

// Verify a statement's first read, a file set listing, pins its snapshot
// (ISSUE.md 1.6).
// 1. Commit file set (1, 0). Begin a read committed transaction and a
//    statement, and list: one file set.
// 2. Another session commits file set (2, 0) and erases (1, 0), as a
//    seal and a compaction do.
// 3. The same statement lists again: it still sees (1, 0) alone.
// 4. The next statement lists: it sees (2, 0) alone.
TEST_CASE("a file set listing pins the statement snapshot") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The first file set, and the statement's first read.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "one");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::stmt_begin(s) == 0);
  CHECK(listed(s, f.store()).size() == 1);
  // 2. A concurrent seal and compaction.
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 2, 0, "two");
  REQUIRE(sm1::fileset_erase(w, f.store(), 1, 0) == 0);
  REQUIRE(sm1::commit(w) == 0);
  // 3. The statement keeps its snapshot.
  auto same = listed(s, f.store());
  REQUIRE(same.size() == 1);
  CHECK(same[0].rg_id == 1);
  // 4. The next statement takes a new one.
  REQUIRE(sm1::stmt_begin(s) == 0);
  auto next = listed(s, f.store());
  REQUIRE(next.size() == 1);
  CHECK(next[0].rg_id == 2);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(w) == 0);
}

// Verify an erase whose key read hits a RocksDB error reports that error,
// and not a missing file set (ISSUE.md 1.11).
// 1. Commit file set (1, 0), compact the store so its key is in a file of
//    its own, and reopen so that no block is cached.
// 2. Flip a byte in the store's data file, behind sm1's back.
// 3. An erase of (1, 0) fails with SM_ERR_CORRUPT, not SM_ERR_NOTFOUND.
TEST_CASE("an erase of a file set reports a failed read of its key") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The key, in a file.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(
      s->db->rdb->Flush(rocksdb::FlushOptions(), db_store(s->db, f.store()).cf)
          .ok());
  f.compact();
  f.reopen();
  s = f.s();
  // 2. Corrupt the files of the store's column family.
  std::vector<rocksdb::LiveFileMetaData> live;
  s->db->rdb->GetLiveFilesMetaData(&live);
  const std::string cf_name = db_store(s->db, f.store()).cf->GetName();
  size_t flipped = 0;
  for (const auto &m : live) {
    if (m.column_family_name != cf_name)
      continue;
    const std::string path = m.directory + m.name;
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    REQUIRE(file.good());
    char c = 0;
    file.seekg(8);
    file.get(c);
    c = static_cast<char>(c ^ 0x5a);
    file.seekp(8);
    file.put(c);
    REQUIRE(file.good());
    ++flipped;
  }
  REQUIRE(flipped > 0);
  // 3. The erase.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(sm1::fileset_erase(s, f.store(), 1, 0) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  REQUIRE(sm1::abort(s) == 0);
}

// Verify a get of one file set sees what a listing sees, and steps
// over no other set's key (ISSUE.md 2.25).
// 1. Commit file set (500, 0).
// 2. A get finds it, and no set of another id or version.
// 3. Commit 200 sets with lower ids and 200 with higher ids.
// 4. A get of (500, 0) steps over no key; a listing steps over all.
// 5. Another session replaces version 0 with version 1: the reader
//    whose snapshot is older still gets version 0.
// 6. A new snapshot gets version 1 and not version 0.
// 7. A get of a version past 3 is refused.
TEST_CASE("a file set is read by its name") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  std::string payload;
  // 1. One set.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 500, 0, "v0");
  REQUIRE(sm1::commit(s) == 0);
  // 2. Found, and not found.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(sm1::fileset_get(s, f.store(), 500, 0, payload) == 1);
  CHECK(payload == "v0");
  CHECK(sm1::fileset_get(s, f.store(), 500, 1, payload) == 0);
  CHECK(sm1::fileset_get(s, f.store(), 499, 0, payload) == 0);
  CHECK(payload.empty());
  REQUIRE(sm1::commit(s) == 0);
  // 3. Unrelated sets on both sides.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  for (uint64_t i = 0; i < 200; i++) {
    make_set(s, f.store(), 100 + i, 0, "low");
    make_set(s, f.store(), 600 + i, 0, "high");
  }
  REQUIRE(sm1::commit(s) == 0);
  // 4. The keys each call steps over, all in the memtable.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);
  rocksdb::get_perf_context()->Reset();
  CHECK(sm1::fileset_get(s, f.store(), 500, 0, payload) == 1);
  CHECK(rocksdb::get_perf_context()->next_on_memtable_count == 0);
  rocksdb::get_perf_context()->Reset();
  CHECK(listed(s, f.store()).size() == 401);
  CHECK(rocksdb::get_perf_context()->next_on_memtable_count >= 400);
  rocksdb::SetPerfLevel(rocksdb::PerfLevel::kDisable);
  // 5. A replacement behind the reader's snapshot.
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 500, 1, "v1");
  REQUIRE(sm1::fileset_erase(w, f.store(), 500, 0) == 0);
  REQUIRE(sm1::commit(w) == 0);
  CHECK(sm1::fileset_get(s, f.store(), 500, 0, payload) == 1);
  CHECK(sm1::fileset_get(s, f.store(), 500, 1, payload) == 0);
  REQUIRE(sm1::commit(s) == 0);
  // 6. A new snapshot.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(sm1::fileset_get(s, f.store(), 500, 0, payload) == 0);
  CHECK(sm1::fileset_get(s, f.store(), 500, 1, payload) == 1);
  CHECK(payload == "v1");
  // 7. A bad version.
  CHECK(sm1::fileset_get(s, f.store(), 500, 4, payload) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(w) == 0);
}

// Verify a listing read in batches gives what a whole one gives, at the
// view it was opened at, and reads no more than a batch (ISSUE.md 2.26).
// 1. Commit 40 file sets of 100 bytes of payload.
// 2. A reader takes its snapshot. Another session then replaces version 0
//    of set 3 with version 1, erases set 7, and adds set 100.
// 3. Batches of 1 to 41 sets each give the 40 sets, in order, and then
//    nothing: a batch may end between the versions of set 3.
// 4. A bound on the bytes ends a batch at the payload that reaches it: 250
//    bytes give 3 sets, and 1 byte gives 1.
// 5. The first batch of 2 steps over 2 keys at most.
TEST_CASE("a listing is read in batches") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The sets.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  for (uint64_t i = 1; i <= 40; i++) {
    make_set(s, f.store(), i, 0, std::string(100, 'a' + i % 26));
  }
  REQUIRE(sm1::commit(s) == 0);
  // 2. The snapshot, and the writes after it.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  const std::vector<sm1::fileset_t> whole = listed(s, f.store());
  REQUIRE(whole.size() == 40);
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 3, 1, "v1");
  REQUIRE(sm1::fileset_erase(w, f.store(), 3, 0) == 0);
  REQUIRE(sm1::fileset_erase(w, f.store(), 7, 0) == 0);
  make_set(w, f.store(), 100, 0, "new");
  REQUIRE(sm1::commit(w) == 0);
  // 3. Every size of batch.
  sm1::fileset_cursor_t cur;
  std::vector<sm1::fileset_t> batch;
  for (size_t n = 1; n <= 41; n++) {
    CAPTURE(n);
    REQUIRE(sm1::fileset_open(s, f.store(), cur) == 0);
    size_t at = 0;
    bool same = true;
    do {
      REQUIRE(sm1::fileset_next(s, cur, n, SIZE_MAX, batch) == 0);
      REQUIRE(batch.size() <= n);
      REQUIRE(at + batch.size() <= whole.size());
      for (const sm1::fileset_t &b : batch) {
        same = same && b.rg_id == whole[at].rg_id && b.ver == whole[at].ver &&
               b.payload == whole[at].payload;
        at++;
      }
    } while (!batch.empty());
    CHECK(same);
    CHECK(at == whole.size());
    // Nothing more, however often it is asked.
    REQUIRE(sm1::fileset_next(s, cur, n, SIZE_MAX, batch) == 0);
    CHECK(batch.empty());
  }
  // 4. The bytes.
  REQUIRE(sm1::fileset_open(s, f.store(), cur) == 0);
  REQUIRE(sm1::fileset_next(s, cur, SIZE_MAX, 250, batch) == 0);
  CHECK(batch.size() == 3);
  REQUIRE(sm1::fileset_next(s, cur, SIZE_MAX, 1, batch) == 0);
  REQUIRE(batch.size() == 1);
  CHECK(batch[0].rg_id == 4);
  // 5. The keys stepped over.
  REQUIRE(sm1::fileset_open(s, f.store(), cur) == 0);
  rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);
  rocksdb::get_perf_context()->Reset();
  REQUIRE(sm1::fileset_next(s, cur, 2, SIZE_MAX, batch) == 0);
  CHECK(rocksdb::get_perf_context()->next_on_memtable_count <= 2);
  rocksdb::SetPerfLevel(rocksdb::PerfLevel::kDisable);
  CHECK(batch.size() == 2);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(w) == 0);
}

// Verify a listing sees what its open saw, at READ COMMITTED with no
// statement, where each read takes the newest state (ISSUE.md 2.26).
// 1. Commit sets 1 and 2. A reader opens a listing, and reads set 1.
// 2. The reader itself puts set 3, and another session commits set 4.
// 3. The listing goes on with set 2, and ends.
// 4. A new listing gives all four.
// 5. A listing of a store that does not exist fails.
TEST_CASE("a listing keeps the view of its open") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. The listing begins.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "one");
  make_set(s, f.store(), 2, 0, "two");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm1::fileset_cursor_t cur;
  std::vector<sm1::fileset_t> batch;
  REQUIRE(sm1::fileset_open(s, f.store(), cur) == 0);
  REQUIRE(sm1::fileset_next(s, cur, 1, SIZE_MAX, batch) == 0);
  REQUIRE(batch.size() == 1);
  CHECK(batch[0].rg_id == 1);
  // 2. The writes after its open.
  make_set(s, f.store(), 3, 0, "own");
  sm1::session_t *w = f.open();
  REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
  make_set(w, f.store(), 4, 0, "other");
  REQUIRE(sm1::commit(w) == 0);
  // 3. Neither is listed.
  REQUIRE(sm1::fileset_next(s, cur, SIZE_MAX, SIZE_MAX, batch) == 0);
  REQUIRE(batch.size() == 1);
  CHECK(batch[0].rg_id == 2);
  REQUIRE(sm1::fileset_next(s, cur, SIZE_MAX, SIZE_MAX, batch) == 0);
  CHECK(batch.empty());
  // 4. A new listing.
  CHECK(listed(s, f.store()).size() == 4);
  // 5. No store.
  CHECK(sm1::fileset_open(s, UINT64_MAX, cur) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(w) == 0);
}

// Verify a transaction erases its pending keys while it holds its locks,
// so a drop of the store that waits for them never comes between the
// look for the store and the erase: a write to a dropped column family
// fails every later write of the database (ISSUE.md 1.125).
// For a commit, a commit of a prepared transaction, and an abort:
// 1. W takes a table's lock, as sm3 does, and writes two file sets.
// 2. W ends. Between its look for the store and its erase, a thread of
//    its own takes the table's lock in X, drops the store, commits, and
//    drops the column family. Give that 300 ms.
// 3. The store was still there at the erase, as the drop waited for W's
//    lock. One write erased both keys. Then the store goes.
// 4. A commit to a second store works.
TEST_CASE("a drop of a store waits for the erase of its pending keys") {
  enum end_t { end_commit, end_commit_prepared, end_abort };
  for (end_t end : {end_commit, end_commit_prepared, end_abort}) {
    CAPTURE(end);
    constexpr uint64_t table = 77;
    fs_fixture_t f;
    sm1::session_t *w = f.s();
    db_t *db = w->db;
    REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
    const uint64_t other = mkstore(w);
    REQUIRE(sm1::commit(w) == 0);

    // 1. The writer's lock and file sets.
    REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::lock_oid(w, table, sm1::SM_LOCKMODE_IX) == 0);
    make_set(w, f.store(), 1, 0, "p");
    make_set(w, f.store(), 2, 0, "p");

    // 2. The drop, between the look and the erase.
    std::future<bool> dropped;
    bool there = false;
    int erases = 0;
    db->test_before_pending_erase = [&] {
      if (++erases > 1) {
        return;
      }
      dropped = std::async(std::launch::async, [&] {
        sm1::session_t *d = f.open();
        const bool ok = sm1::begin(d, sm1::xctlevel_t::read_committed) == 0 &&
                        sm1::lock_oid(d, table, sm1::SM_LOCKMODE_EX) == 0 &&
                        sm1::rmstore(d, f.store(), true) == 0 &&
                        sm1::commit(d) == 0 && sm1::finish_drops(d) == 0;
        sm1::closedb(d);
        return ok;
      });
      dropped.wait_for(std::chrono::milliseconds(300));
      there = nullptr != db_store(db, f.store()).cf;
    };
    if (end_commit == end) {
      CHECK(sm1::commit(w) == 0);
    } else if (end_commit_prepared == end) {
      REQUIRE(sm1::prepare(w, "g") == 0);
      CHECK(sm1::commit_prepared(w, "g") == 0);
    } else {
      CHECK(sm1::abort(w) == 0);
    }

    // 3. The drop waited, and then worked.
    CHECK(erases == 1);
    CHECK(there);
    REQUIRE(dropped.valid());
    CHECK(dropped.get());
    db->test_before_pending_erase = nullptr;
    CHECK(nullptr == db_store(db, f.store()).cf);

    // 4. The database still takes writes.
    REQUIRE(sm1::begin(w, sm1::xctlevel_t::read_committed) == 0);
    CHECK_MESSAGE(sm1::insert(w, other, "k", "v") == 0, sm1::errmsg());
    CHECK_MESSAGE(sm1::commit(w) == 0, sm1::errmsg());
  }
}

// Verify a disk error while a commit lists the directory of a file set
// it did not put leaves the set to the next open, and ends no process: a
// commit past its commit point cannot fail (ISSUE.md 1.96).
// For an error at the first entry read, at the second, and so on, until
// the listing ends before the error:
// 1. Write two files of a set, and put no key. Commit, with the error: the
//    commit succeeds, and the set is still pending.
// 2. With no error met, its files are gone, and nothing is pending.
// 3. Reopen: no set is pending, and no file is left.
TEST_CASE("a commit survives a disk error as it lists a file set") {
  fs_fixture_t f;
  using set_t = std::pair<uint64_t, uint32_t>;
  std::vector<set_t> left;
  uint64_t rg_id = 1;
  for (bool failed = true; failed; rg_id++) {
    CAPTURE(rg_id);
    REQUIRE(rg_id < 20);
    // 1. A set with no key, and the error.
    sm1::session_t *s = f.s();
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::fileset_write(s, f.store(), rg_id, 0, "1", "one") == 0);
    REQUIRE(sm1::fileset_write(s, f.store(), rg_id, 0, "2", "two") == 0);
    int rc = -1;
    failed = with_readdir_error(rg_id - 1, [&] { rc = sm1::commit(s); });
    CHECK(rc == 0);
    if (failed) {
      left.emplace_back(rg_id, 0);
    } else {
      // 2. The whole listing.
      CHECK_FALSE(fs::exists(f.path(rg_id, 0, "1")));
      CHECK_FALSE(fs::exists(f.path(rg_id, 0, "2")));
    }
    CHECK(f.pending() == left);
  }
  // An error at the first entry, and one past it, were met.
  REQUIRE(left.size() > 2);
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(fs::exists(f.path(1, 0, "2")));
  // 3. The open settles them.
  f.reopen();
  CHECK(f.pending().empty());
  for (const set_t &set : left) {
    CAPTURE(set.first);
    CHECK_FALSE(fs::exists(f.path(set.first, 0, "1")));
    CHECK_FALSE(fs::exists(f.path(set.first, 0, "2")));
  }
}

// Verify a disk error while GC lists an erased file set's directory keeps
// what names its files, so a later purge unlinks them.
// 1. Commit file set (1, 0); erase it, and commit.
// 2. Compact, which queues the purge, and run GC, with the error at the
//    first entry, whichever thread runs the purge: its files stay.
// 3. Compact and run GC again: they are gone.
TEST_CASE("GC unlinks a file set after a disk error as it lists it") {
  fs_fixture_t f;
  sm1::session_t *s = f.s();
  // 1. An erased set.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  make_set(s, f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::fileset_erase(s, f.store(), 1, 0) == 0);
  REQUIRE(sm1::commit(s) == 0);
  // 2. The error.
  CHECK(with_readdir_error(0, [&] {
    f.compact();
    gc_run_once(s->db);
  }));
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(fs::exists(f.path(1, 0, "2")));
  // 3. No error.
  f.compact();
  gc_run_once(s->db);
  CHECK_FALSE(fs::exists(f.path(1, 0, "1")));
  CHECK_FALSE(fs::exists(f.path(1, 0, "2")));
}

// Verify the open survives a disk error as it lists colstore/, and the
// next open does what it left.
// 1. Commit file set (1, 0), and leave the directory of a store that is
//    gone, as a crash in a drop does.
// 2. Reopen with an error at the first entry, at the second, and so on,
//    until the listing ends before the error: each open works, and
//    (1, 0)'s files are there.
// 3. The directory is there after the first, and gone after the last.
TEST_CASE("the open survives a disk error as it lists the stores") {
  fs_fixture_t f;
  REQUIRE(sm1::begin(f.s(), sm1::xctlevel_t::read_committed) == 0);
  make_set(f.s(), f.store(), 1, 0, "a");
  REQUIRE(sm1::commit(f.s()) == 0);
  // 1. A store id no store has.
  const fs::path gone =
      fs::path(f.s()->db->rdb->GetName()) / "colstore" / "987654";
  fs::create_directories(gone / "1" / "0");
  // 2.
  int n = 0;
  while (with_readdir_error(n, [&] { f.reopen(); })) {
    CAPTURE(n);
    CHECK(fs::exists(f.path(1, 0, "1")));
    // 3.
    if (0 == n) {
      CHECK(fs::exists(gone));
    }
    REQUIRE(++n < 20);
  }
  CHECK(n > 1);
  CHECK_FALSE(fs::exists(gone));
  CHECK(fs::exists(f.path(1, 0, "1")));
  CHECK(listed_now(f) == 1);
}
